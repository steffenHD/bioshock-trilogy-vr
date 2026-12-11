#include "d3d11_hook.h"

#include "core/framework/command.h"
#include "core/gfx/frame_inspector.h"
#include "core/gfx/gfx_hud.h"
#include "core/gfx/hud_capture.h"
#include "core/ui/overlay.h"
#include "core/util/crash.h"
#include "core/util/diag.h"
#include "core/util/log.h"
#include "core/vr/openxr_runtime.h"
#include "core/vr/present_guard.h"

#include <windows.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <MinHook.h>

#include <atomic>

namespace bvr::d3d11_hook {
namespace {

using PresentFn = HRESULT(WINAPI*)(IDXGISwapChain*, UINT, UINT);
using Present1Fn = HRESULT(WINAPI*)(IDXGISwapChain1*, UINT, UINT, const DXGI_PRESENT_PARAMETERS*);
using ResizeBuffersFn = HRESULT(WINAPI*)(IDXGISwapChain*, UINT, UINT, UINT, DXGI_FORMAT, UINT);

PresentFn g_origPresent = nullptr;
Present1Fn g_origPresent1 = nullptr;
ResizeBuffersFn g_origResizeBuffers = nullptr;
std::atomic<bool> g_loggedFirstPresent{false};
std::atomic<uint64_t> g_presentCount{0};
std::atomic<uint64_t> g_present1Count{0};
std::atomic<uint32_t> g_lastPresentTid{0};
std::atomic<bool> g_exclusiveFullscreen{false};

// ---- TWO present entry points, and why that matters here --------------------
//
// The field logs left exactly one surviving explanation for "one present, then
// never again, while the game is fine on the desktop":
//
//   `lane-reroutes=0` - the keeper compared the swapchain's Present slot against
//   what it put there and never saw it change. So nothing squashed that slot,
//   and nobody bypassed this detour. The engine simply stopped CALLING it.
//
// The other entry point on the same object is `IDXGISwapChain1::Present1`. A
// title, or an overlay that wraps the game's swapchain, can present through
// Present1 without ever touching Present's slot - and then a Present-only hook
// sees the first frame (whichever path was used once during boot) and nothing
// afterwards, which is precisely the observed shape.
//
// So we hook both. Both feed one recorded-frame path, so the mod's own overlay,
// HUD capture and XR quad run identically no matter which one the game uses.
void** g_presentSlot = nullptr;    // &vtable[8]  - IDXGISwapChain::Present
void** g_present1Slot = nullptr;   // &vtable[22] - IDXGISwapChain1::Present1
void* g_hookTarget = nullptr;      // what MinHook currently patches (Present)
void* g_hookTarget1 = nullptr;     // ... and Present1, if it was hookable
std::atomic<void*> g_expectedInSlot{nullptr};
std::atomic<void*> g_expectedInSlot1{nullptr};
std::atomic<unsigned> g_takeovers{0};
std::atomic<unsigned> g_slotFixups{0};

const char* module_of(void* address) {
    HMODULE module = nullptr;
    if (!address || !GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                            GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                        static_cast<LPCWSTR>(address), &module) ||
        !module)
        return "?";
    static char name[MAX_PATH];
    name[0] = '\0';
    GetModuleFileNameA(module, name, sizeof name);
    const char* slash = name;
    for (const char* p = name; *p; ++p)
        if (*p == '\\' || *p == '/') slash = p + 1;
    return slash;
}

void LogSwapchainInfo(IDXGISwapChain* swapchain) {
    DXGI_SWAP_CHAIN_DESC desc{};
    swapchain->GetDesc(&desc);
    BVR_LOG("first Present: backbuffer %ux%u format %u, windowed=%d, hwnd=%p",
            desc.BufferDesc.Width, desc.BufferDesc.Height,
            desc.BufferDesc.Format, desc.Windowed, desc.OutputWindow);

    // Informational only: exclusive fullscreen is the untested lane, and the
    // third field log proved it is NOT the cause of the black headset (a
    // windowed, near-square run behaves identically). Kept because the line
    // costs nothing and the lane is still the less tested one.
    if (!desc.Windowed) {
        g_exclusiveFullscreen.store(true, std::memory_order_relaxed);
        BVR_LOG("!!! EXCLUSIVE FULLSCREEN lane (windowed=0): the mod's stereo path is "
                "tested WINDOWED only. Switch to windowed (F10 resolution picker; "
                "BioShock 1 reads the config only at startup, so restart after "
                "changing it)");
    }

    ID3D11Device* device = nullptr;
    if (SUCCEEDED(swapchain->GetDevice(IID_PPV_ARGS(&device)))) {
        BVR_LOG("device feature level: 0x%X", device->GetFeatureLevel());

        IDXGIDevice* dxgiDevice = nullptr;
        if (SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&dxgiDevice)))) {
            IDXGIAdapter* adapter = nullptr;
            if (SUCCEEDED(dxgiDevice->GetAdapter(&adapter))) {
                DXGI_ADAPTER_DESC adapterDesc{};
                adapter->GetDesc(&adapterDesc);
                BVR_LOG("adapter: %ls (%zu MB dedicated)",
                        adapterDesc.Description,
                        adapterDesc.DedicatedVideoMemory / (1024 * 1024));
                adapter->Release();
            }
            dxgiDevice->Release();
        }
        device->Release();
    }
}

// Everything the mod adds to a finished game frame. Called from BOTH present
// entry points at the same place in the frame, so the two lanes behave
// identically: frame-inspector boundary, letterbox sample, XR pacing, our
// overlay, the quad copy, then the HUD lanes, then the game's own present.
void on_recorded_frame(IDXGISwapChain* swapchain, UINT* syncInterval, UINT* flags,
                       const char* lane) {
    (void)lane;
    if (!g_loggedFirstPresent.exchange(true)) {
        LogSwapchainInfo(swapchain); // DR-2: confirms the D3D11 path is live
        ID3D11Device* device = nullptr;
        if (SUCCEEDED(swapchain->GetDevice(IID_PPV_ARGS(&device))) && device) {
            ID3D11DeviceContext* context = nullptr;
            device->GetImmediateContext(&context);
            if (context) {
                if (diag::skip("inspector"))
                    BVR_LOG("BVR_SKIP: frame inspector NOT installed");
                else
                    frame_inspector::install(*reinterpret_cast<void***>(context));
                context->Release();
            }
            device->Release();
        }
        // Slot bookkeeping for the keeper. g_presentSlot is the ADDRESS of the
        // Present slot (one dereference into the object); the expected values
        // are what those slots hold right now, so a later difference means
        // somebody else changed them.
        void** vtable = *reinterpret_cast<void***>(swapchain);
        g_presentSlot = vtable + 8;   // IDXGISwapChain::Present
        g_present1Slot = vtable + 22; // IDXGISwapChain1::Present1
        g_expectedInSlot.store(*g_presentSlot, std::memory_order_relaxed);
        g_expectedInSlot1.store(*g_present1Slot, std::memory_order_relaxed);
        // Present-drought watchdog (core). Armed here so it covers every path
        // that can starve the headset.
        DXGI_SWAP_CHAIN_DESC firstDesc{};
        swapchain->GetDesc(&firstDesc);
        vr::guard::on_first_present(firstDesc.Windowed != FALSE, firstDesc.OutputWindow);
    }
    command::poll_from_present(GetTickCount64());
    vr::set_present_stage("inspector");
    frame_inspector::on_present(swapchain);
    frame_inspector::ScopedSuppress suppress;
    vr::set_present_stage("letterbox");
    {
        ID3D11Device* device = nullptr;
        if (SUCCEEDED(swapchain->GetDevice(IID_PPV_ARGS(&device))) && device) {
            ID3D11DeviceContext* context = nullptr;
            device->GetImmediateContext(&context);
            if (context) {
                if (!diag::skip("letterbox")) hud::letterbox_sample(context, swapchain);
                context->Release();
            }
            device->Release();
        }
    }
    vr::set_present_stage("vrBegin");
    vr::on_present_begin(swapchain); // xrWaitFrame paces the game while a session runs
    vr::set_present_stage("overlay");
    if (!diag::skip("overlay")) overlay::on_present(swapchain);
    vr::set_present_stage("vrEnd");
    vr::on_present_end(swapchain);   // copies the finished frame (incl. overlay) to the quad
    vr::set_present_stage("hudPresent");
    {
        ID3D11Device* device = nullptr;
        if (SUCCEEDED(swapchain->GetDevice(IID_PPV_ARGS(&device))) && device) {
            ID3D11DeviceContext* context = nullptr;
            device->GetImmediateContext(&context);
            if (context) {
                hud::on_present(context, swapchain);
                gfx_hud::on_present(context, swapchain); // s52: the GFx HUD lane
                context->Release();
            }
            device->Release();
        }
    }
    (void)syncInterval;
    (void)flags;
}

HRESULT WINAPI PresentDetour(IDXGISwapChain* swapchain, UINT syncInterval, UINT flags) {
    const uint64_t presents = g_presentCount.fetch_add(1, std::memory_order_relaxed);
    g_lastPresentTid.store(GetCurrentThreadId(), std::memory_order_relaxed);
    // Cheap re-arm of our unhandled-exception filter (~every 10 s at 60 fps).
    // The game, the Steam overlay and the 2K SDK all install theirs after our
    // DLL attach, and last writer wins - session 23: a tester's crash produced
    // no dump AND no log line, the exact signature of a displaced filter.
    if ((presents % 600) == 0) crash::rearm();
    on_recorded_frame(swapchain, &syncInterval, &flags, "Present");
    vr::set_present_stage("gamePresent"); // the game's own Present - not our code
    HRESULT hr = g_origPresent(swapchain, syncInterval, flags);
    vr::set_present_stage(nullptr);
    return hr;
}

HRESULT WINAPI Present1Detour(IDXGISwapChain1* swapchain, UINT syncInterval, UINT flags,
                              const DXGI_PRESENT_PARAMETERS* params) {
    const uint64_t presents = g_present1Count.fetch_add(1, std::memory_order_relaxed);
    g_lastPresentTid.store(GetCurrentThreadId(), std::memory_order_relaxed);
    if ((presents % 600) == 0) crash::rearm();
    // The record path only reads the swapchain and its device; the Present1-only
    // arguments travel through this detour untouched.
    on_recorded_frame(reinterpret_cast<IDXGISwapChain*>(swapchain), &syncInterval, &flags,
                      "Present1");
    vr::set_present_stage("gamePresent");
    HRESULT hr = g_origPresent1(swapchain, syncInterval, flags, params);
    vr::set_present_stage(nullptr);
    return hr;
}

HRESULT WINAPI ResizeBuffersDetour(IDXGISwapChain* swapchain, UINT bufferCount,
                                   UINT width, UINT height, DXGI_FORMAT format,
                                   UINT swapchainFlags) {
    vr::on_resize(width, height, static_cast<unsigned>(format));
    overlay::on_resize();
    hud::release_resources(); // recreated lazily at the new size
    HRESULT hr = g_origResizeBuffers(swapchain, bufferCount, width, height, format, swapchainFlags);
    BVR_LOG("ResizeBuffers: %ux%u format %u -> hr=0x%08X", width, height, format, hr);
    return hr;
}

// kiero technique: make a throwaway device + swapchain purely to read the
// shared vtable, then hook its Present/ResizeBuffers slots.
// NOTE: the frame inspector does NOT take the throwaway context's vtable -
// context vtables are not shared across devices the way the swapchain's is
// (releasing the dummy freed the vtable we captured -> install-time AV at
// bioshockvr.dll+0x30BE5, and its Draw slots never matched the game's
// context, which is why dumps had SetRT events but zero draws). The game's
// REAL immediate context is grabbed at first Present instead.

bool FindVTable(void** outPresent, void** outPresent1, void** outResizeBuffers) {
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"BvrDummyWindow";
    RegisterClassExW(&wc);
    HWND window = CreateWindowExW(0, wc.lpszClassName, L"", WS_OVERLAPPED,
                                  0, 0, 2, 2, nullptr, nullptr, wc.hInstance, nullptr);
    if (!window) return false;

    DXGI_SWAP_CHAIN_DESC desc{};
    desc.BufferCount = 1;
    desc.BufferDesc.Width = 2;
    desc.BufferDesc.Height = 2;
    desc.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    desc.OutputWindow = window;
    desc.SampleDesc.Count = 1;
    desc.Windowed = TRUE;
    desc.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;

    const D3D_FEATURE_LEVEL levels[] = {
        D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0,
    };

    IDXGISwapChain* swapchain = nullptr;
    ID3D11Device* device = nullptr;
    ID3D11DeviceContext* context = nullptr;
    HRESULT hr = D3D11CreateDeviceAndSwapChain(
        nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, levels, ARRAYSIZE(levels),
        D3D11_SDK_VERSION, &desc, &swapchain, &device, nullptr, &context);

    bool ok = false;
    if (SUCCEEDED(hr) && swapchain) {
        void** vtable = *reinterpret_cast<void***>(swapchain);
        *outPresent = vtable[8];         // IDXGISwapChain::Present
        *outPresent1 = vtable[22];       // IDXGISwapChain1::Present1
        *outResizeBuffers = vtable[13];  // IDXGISwapChain::ResizeBuffers
        ok = true;
    } else {
        BVR_LOG("dummy swapchain creation failed: hr=0x%08X", hr);
    }

    if (context) context->Release();
    if (device) device->Release();
    if (swapchain) swapchain->Release();
    DestroyWindow(window);
    UnregisterClassW(wc.lpszClassName, wc.hInstance);
    return ok;
}

// ---- lane keeper thread ----------------------------------------------------
//
// One pointer read per slot per 50 ms; it only pays the MinHook work when a slot
// differs from what this mod last put there. On a healthy run it does nothing.
//
// The repair order is not obvious:
//   1. disable the hook on the function currently patched. While that hook is
//      live, the intruder's call into the same function re-enters this detour,
//      whose tail calls the intruder trampoline - unbounded recursion.
//   2. hook the intruder, with the trampoline slot so our detour chains into it.
//   3. record the new hook target AND the new expected slot contents, so the
//      next tick does not read our own repair as a fresh takeover (MinHook
//      patches a prologue; it does not rewrite the vtable slot).
//   4. on failure put the previous hook back, so a failed repair does not leave
//      the mod blind.
DWORD WINAPI LaneKeeperMain(void*) {
    for (;;) {
        Sleep(50);

        // --- Present -------------------------------------------------------
        if (g_presentSlot && g_hookTarget && g_origPresent) {
            void* current = nullptr;
            __try {
                current = *g_presentSlot;
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                current = nullptr;
            }
            if (current && current != g_expectedInSlot.load(std::memory_order_relaxed)) {
                void* const intruder = current;
                if (g_takeovers.fetch_add(1, std::memory_order_relaxed) < 4)
                    BVR_LOG("[present] Present slot RE-ROUTED -> %p [%s]; chaining the detour "
                            "on top of it",
                            intruder, module_of(intruder));
                void* const previous = g_hookTarget;
                MH_DisableHook(previous);
                if (MH_CreateHook(intruder, reinterpret_cast<void*>(&PresentDetour),
                                  reinterpret_cast<void**>(&g_origPresent)) != MH_OK ||
                    MH_EnableHook(intruder) != MH_OK) {
                    MH_EnableHook(previous);
                    g_expectedInSlot.store(intruder, std::memory_order_relaxed);
                    BVR_LOG("[present] re-assert FAILED on Present (%p [%s])", intruder,
                            module_of(intruder));
                } else {
                    g_hookTarget = intruder;
                    g_expectedInSlot.store(intruder, std::memory_order_relaxed);
                    g_slotFixups.fetch_add(1, std::memory_order_relaxed);
                    BVR_LOG("[present] Present lane RECLAIMED (%p [%s] chained under it)",
                            intruder, module_of(intruder));
                }
            }
        }

        // --- Present1 ------------------------------------------------------
        if (g_present1Slot && g_hookTarget1 && g_origPresent1) {
            void* current = nullptr;
            __try {
                current = *g_present1Slot;
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                current = nullptr;
            }
            if (current && current != g_expectedInSlot1.load(std::memory_order_relaxed)) {
                void* const intruder = current;
                if (g_takeovers.fetch_add(1, std::memory_order_relaxed) < 4)
                    BVR_LOG("[present] Present1 slot RE-ROUTED -> %p [%s]; chaining the detour "
                            "on top of it",
                            intruder, module_of(intruder));
                void* const previous = g_hookTarget1;
                MH_DisableHook(previous);
                if (MH_CreateHook(intruder, reinterpret_cast<void*>(&Present1Detour),
                                  reinterpret_cast<void**>(&g_origPresent1)) != MH_OK ||
                    MH_EnableHook(intruder) != MH_OK) {
                    MH_EnableHook(previous);
                    g_expectedInSlot1.store(intruder, std::memory_order_relaxed);
                    BVR_LOG("[present] re-assert FAILED on Present1 (%p [%s])", intruder,
                            module_of(intruder));
                } else {
                    g_hookTarget1 = intruder;
                    g_expectedInSlot1.store(intruder, std::memory_order_relaxed);
                    g_slotFixups.fetch_add(1, std::memory_order_relaxed);
                    BVR_LOG("[present] Present1 lane RECLAIMED (%p [%s] chained under it)",
                            intruder, module_of(intruder));
                }
            }
        }
    }
    return 0;
}

HANDLE g_keeperThread = nullptr;

} // namespace

bool install() {
    void* present = nullptr;
    void* present1 = nullptr;
    void* resizeBuffers = nullptr;
    if (!FindVTable(&present, &present1, &resizeBuffers)) return false;

    if (MH_CreateHook(present, reinterpret_cast<void*>(&PresentDetour),
                      reinterpret_cast<void**>(&g_origPresent)) != MH_OK ||
        MH_CreateHook(resizeBuffers, reinterpret_cast<void*>(&ResizeBuffersDetour),
                      reinterpret_cast<void**>(&g_origResizeBuffers)) != MH_OK) {
        BVR_LOG("MH_CreateHook failed for swapchain hooks");
        return false;
    }
    g_hookTarget = present;

    // Present1 is the SECOND entry point on the same object, and the reason the
    // mod saw one frame and then nothing: a title (or an overlay that wraps the
    // swapchain) that presents through Present1 never touches Present's slot, so
    // a Present-only hook is simply not on the path. Fail-soft: if it cannot be
    // hooked, say so and keep running on Present alone.
    if (MH_CreateHook(present1, reinterpret_cast<void*>(&Present1Detour),
                      reinterpret_cast<void**>(&g_origPresent1)) == MH_OK) {
        g_hookTarget1 = present1;
    } else {
        BVR_LOG("[present] Present1 could NOT be hooked - only Present is watched. If the "
                "frame counter still stops after the first frame, the game is presenting "
                "through Present1 exclusively");
    }

    if (MH_EnableHook(MH_ALL_HOOKS) != MH_OK) {
        BVR_LOG("MH_EnableHook failed");
        return false;
    }
    BVR_LOG("D3D11 swapchain hooks installed (Present @ %p, Present1 @ %p, ResizeBuffers @ %p)",
            present, present1, resizeBuffers);
    if (!g_keeperThread) {
        g_keeperThread = CreateThread(nullptr, 0, &LaneKeeperMain, nullptr, 0, nullptr);
        BVR_LOG("[present] lane keeper %s (watches BOTH present slots against foreign "
                "takeovers - the CSER/2K overlay is the known offender)",
                g_keeperThread ? "started" : "FAILED to start");
    }
    return true;
}

uint32_t last_present_tid() {
    return g_lastPresentTid.load(std::memory_order_relaxed);
}

uint64_t present_count() {
    return g_presentCount.load(std::memory_order_relaxed);
}

uint64_t present1_count() {
    return g_present1Count.load(std::memory_order_relaxed);
}

unsigned present_lane_takeovers() {
    return g_takeovers.load(std::memory_order_relaxed);
}

unsigned present_lane_fixups() {
    return g_slotFixups.load(std::memory_order_relaxed);
}

bool exclusive_fullscreen_at_first_present() {
    return g_exclusiveFullscreen.load(std::memory_order_relaxed);
}

} // namespace bvr::d3d11_hook
