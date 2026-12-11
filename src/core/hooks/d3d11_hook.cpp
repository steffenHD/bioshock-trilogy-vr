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
#include <dxgi.h>
#include <MinHook.h>

#include <atomic>

namespace bvr::d3d11_hook {
namespace {

using PresentFn = HRESULT(WINAPI*)(IDXGISwapChain*, UINT, UINT);
using ResizeBuffersFn = HRESULT(WINAPI*)(IDXGISwapChain*, UINT, UINT, UINT, DXGI_FORMAT, UINT);

PresentFn g_origPresent = nullptr;
ResizeBuffersFn g_origResizeBuffers = nullptr;
std::atomic<bool> g_loggedFirstPresent{false};
std::atomic<uint64_t> g_presentCount{0};
std::atomic<uint32_t> g_lastPresentTid{0};
std::atomic<bool> g_exclusiveFullscreen{false};

// ---- the lane keeper --------------------------------------------------------
//
// THE FIELD CASE THIS EXISTS FOR (three logs, one machine). Every run shows
// exactly ONE present and then nothing, forever - and in all three runs the
// zero starts at the exact millisecond of the first Present, on the line
// `crash: our exception filter had been displaced by CSERHelper.dll+0x12571`.
// CSERHelper.dll is the 2K/CSER overlay: it injects into this process and
// installs its own D3D hooks.
//
// The third log settles what that means: with the VR arm completely inert
// (autoVr=0) the same zero appears, while the game stays playable and visible on
// the desktop. A stopped engine cannot be playable. So the presents are
// happening on a path this detour is no longer on - an overlay hooked
// `IDXGISwapChain::Present` by PATCHING THE VTABLE SLOT that our hook owns, and
// every presenter that resolves Present through the vtable (the engine, and our
// own overlay + XR quad, both drawn inside this detour) jumps straight to the
// real Present. Our counter freezes at one, and:
//   * the headset keeps the single frame captured before the takeover - black;
//   * the F10 overlay never draws again, because it is drawn from inside this
//     detour. That is the second half of the user's report, same cause.
//
// The keeper re-asserts the detour ON TOP of the slot's current contents so
// whoever wins the race is chained rather than bypassed, and names the module
// that took the lane.
//
// Address bookkeeping (where the first two attempts went wrong):
//   g_presentSlot   = &vtable[8], the address OF the Present slot, so
//                     *g_presentSlot is the function the engine will call.
//                     `reinterpret_cast<void**>(swapchain)` is the address of the
//                     object's vtable POINTER instead - one dereference short.
//   g_hookTarget    = the function MinHook currently patches. It starts as the
//                     real Present and becomes the intruder after a repair;
//                     MH_DisableHook only accepts this, never the slot address.
//   g_expectedInSlot = what the slot is SUPPOSED to hold right now. After a
//                     repair the slot still holds the intruder (MinHook patches
//                     its prologue, it does not rewrite the slot), so comparing
//                     against our own detour would report a fresh takeover every
//                     50 ms and rebuild the hook forever.
void** g_presentSlot = nullptr;
void* g_hookTarget = nullptr;
std::atomic<void*> g_expectedInSlot{nullptr};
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

HRESULT WINAPI PresentDetour(IDXGISwapChain* swapchain, UINT syncInterval, UINT flags) {
    const uint64_t presents = g_presentCount.fetch_add(1, std::memory_order_relaxed);
    g_lastPresentTid.store(GetCurrentThreadId(), std::memory_order_relaxed);
    // Cheap re-arm of our unhandled-exception filter (~every 10 s at 60 fps).
    // The game, the Steam overlay and the 2K SDK all install theirs after our
    // DLL attach, and last writer wins - session 23: a tester's crash produced
    // no dump AND no log line, the exact signature of a displaced filter.
    if ((presents % 600) == 0) crash::rearm();
    if (!g_loggedFirstPresent.exchange(true)) {
        LogSwapchainInfo(swapchain); // DR-2: confirms the D3D11 path is live
        // Frame inspector hooks onto the GAME's immediate context (fail-soft;
        // one attempt). Its vtable is the one real draws dispatch through -
        // the throwaway device's context vtable is neither shared nor
        // outlives its device (see FindVTable note).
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
        // Address of the Present SLOT (one dereference into the object), which
        // is what the keeper polls: *g_presentSlot is the function the engine
        // is about to call.
        void** vtable = *reinterpret_cast<void***>(swapchain);
        g_presentSlot = vtable + 8; // IDXGISwapChain::Present
        g_expectedInSlot.store(*g_presentSlot, std::memory_order_relaxed);
        // Present-drought watchdog (core): a live session plus zero presents,
        // foreground, is the "VR runs, headset is black" state - it has no
        // other witness in the log, because the engine keeps building frames
        // and the XR side keeps its session healthy. Armed from the first
        // Present so it covers every path that can starve the headset.
        DXGI_SWAP_CHAIN_DESC firstDesc{};
        swapchain->GetDesc(&firstDesc);
        vr::guard::on_first_present(firstDesc.Windowed != FALSE, firstDesc.OutputWindow);
    }
    // Command seam, for adapters with no engine hook to poll from (session 35).
    // No-op unless an adapter armed the Present pump, so BS1 and BS2 - which
    // poll from their own camera hooks - see one atomic load and nothing else.
    // Ahead of the frame boundary so a `dumpframe` arms for the NEXT frame
    // rather than half of this one.
    command::poll_from_present(GetTickCount64());
    // Frame boundary first: finalize any armed dump, then suppress our own
    // overlay/VR draws for the rest of the detour so they never enter a dump.
    // Session 34: stamp every segment of this detour. The BS2 stereo hang wedges
    // the present thread OUTSIDE the VR module's own spans, so the pace trace
    // could see only "-" and said nothing at all. These names are what turn a
    // silent freeze into a named one.
    vr::set_present_stage("inspector");
    frame_inspector::on_present(swapchain);
    frame_inspector::ScopedSuppress suppress;
    // Letterbox sampling BEFORE any of our additions touch the backbuffer
    // (overlay draw, mirror re-blit, window HUD composite) - the frame here
    // is pure game pixels (session 22 round 3).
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
    // HUD capture rolls LAST: every consumer of the redirected HUD RT (eye
    // capture, window composite, quad copy - all inside on_present_end) has
    // run by now; this clears the RT and resets the interval classifier.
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
    vr::set_present_stage("gamePresent"); // the game's own Present - not our code
    HRESULT hr = g_origPresent(swapchain, syncInterval, flags);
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

bool FindVTable(void** outPresent, void** outResizeBuffers) {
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
// Cheap by construction: one pointer read per 50 ms, and it only pays the
// MinHook work when the slot contents changed. It never touches the engine,
// never takes a lock the game can hold, and does nothing at all on a normal run
// where no other overlay is loaded.
//
// The repair order matters and is not obvious:
//   1. disable the hook on the function we currently patch (g_hookTarget). While
//      that hook is live, the intruder's call into the real Present re-enters
//      this detour, whose tail calls the intruder trampoline - unbounded
//      recursion. Disabling first is what makes the chain a chain.
//   2. hook the INTRUDER with g_origPresent as its trampoline, so our detour
//      calls the overlay's implementation, which calls the real Present.
//   3. record both the new hook target and the new expected slot contents, so
//      the next tick does not read our own repair as another takeover.
//   4. if step 2 fails, put the previous hook back, so a failed repair leaves
//      the mod exactly as it was instead of blind.
DWORD WINAPI LaneKeeperMain(void*) {
    for (;;) {
        Sleep(50);
        void** slot = g_presentSlot;
        if (!slot) continue;
        void* current = nullptr;
        __try {
            current = *slot;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            continue; // freed chain / wrong slot layout: try again next tick
        }
        if (!current) continue;
        if (current == g_expectedInSlot.load(std::memory_order_relaxed)) continue;
        if (!g_hookTarget || !g_origPresent) continue;

        // Someone restored or replaced the slot. Name it, then put the detour
        // back on top of whatever is there now.
        void* const intruder = current;
        if (g_takeovers.fetch_add(1, std::memory_order_relaxed) < 4) {
            BVR_LOG("[present] the present lane was RE-ROUTED: the swapchain Present slot now "
                    "holds %p [%s], not the function this mod had chained. That is why the "
                    "frame counter stops and both the headset and the F10 overlay freeze. "
                    "Re-asserting the detour on top of it",
                    intruder, module_of(intruder));
        }
        void* const previousTarget = g_hookTarget;
        MH_DisableHook(previousTarget);
        if (MH_CreateHook(intruder, reinterpret_cast<void*>(&PresentDetour),
                          reinterpret_cast<void**>(&g_origPresent)) != MH_OK ||
            MH_EnableHook(intruder) != MH_OK) {
            MH_EnableHook(previousTarget); // leave the old lane in place, not nothing
            g_expectedInSlot.store(intruder, std::memory_order_relaxed); // stop retrying it
            BVR_LOG("[present] re-assert FAILED (%p [%s]) - the mod will not see presents while "
                    "that module owns the slot. Quit the 2K/CSER overlay (or the game's own "
                    "overlay setting) and relaunch",
                    intruder, module_of(intruder));
        } else {
            g_hookTarget = intruder;
            g_expectedInSlot.store(intruder, std::memory_order_relaxed);
            g_slotFixups.fetch_add(1, std::memory_order_relaxed);
            BVR_LOG("[present] present lane RECLAIMED - presents flow through the mod again "
                    "(%p [%s] is now chained under it)", intruder, module_of(intruder));
        }
    }
    return 0;
}

HANDLE g_keeperThread = nullptr;

} // namespace

bool install() {
    void* present = nullptr;
    void* resizeBuffers = nullptr;
    if (!FindVTable(&present, &resizeBuffers)) return false;

    if (MH_CreateHook(present, reinterpret_cast<void*>(&PresentDetour),
                      reinterpret_cast<void**>(&g_origPresent)) != MH_OK ||
        MH_CreateHook(resizeBuffers, reinterpret_cast<void*>(&ResizeBuffersDetour),
                      reinterpret_cast<void**>(&g_origResizeBuffers)) != MH_OK) {
        BVR_LOG("MH_CreateHook failed for swapchain hooks");
        return false;
    }
    if (MH_EnableHook(MH_ALL_HOOKS) != MH_OK) {
        BVR_LOG("MH_EnableHook failed");
        return false;
    }
    g_hookTarget = present; // what the keeper disables/re-creates
    BVR_LOG("D3D11 swapchain hooks installed (Present @ %p, ResizeBuffers @ %p)",
            present, resizeBuffers);
    if (!g_keeperThread) {
        g_keeperThread = CreateThread(nullptr, 0, &LaneKeeperMain, nullptr, 0, nullptr);
        BVR_LOG("[present] lane keeper %s (watches the Present slot against foreign overlay "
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
