#include "core/vr/present_guard.h"

#include "core/hooks/d3d11_hook.h"
#include "core/util/log.h"
#include "core/vr/openxr_runtime.h"

#include <windows.h>

#include <atomic>

namespace bvr::vr::guard {
namespace {

// A loading screen or a level transition legitimately stops presents for many
// seconds (the BS1 soak notes measured a respawn that froze presents >4 s and
// recovered fully 300 ms later) - so the first stage is deliberately patient
// and every stage is additionally gated on "our window is foreground": an
// unfocused game pauses its present chain by design and is not a drought.
constexpr uint64_t kDiagnoseMs = 15000; // 15 s: name the state
constexpr uint64_t kCameraDropMs = 25000; // 25 s: mono quad, drop the head drive
constexpr uint64_t kReleaseMs = 40000; // 40 s: release VR, let the engine recover

std::atomic<bool> g_started{false};
std::atomic<bool> g_exit{false};
std::atomic<bool> g_windowed{false};
std::atomic<void*> g_hwnd{nullptr};
HANDLE g_thread = nullptr;

std::atomic<unsigned> g_droughts{0};
std::atomic<unsigned> g_cameraDrops{0};
std::atomic<unsigned> g_releases{0};
std::atomic<unsigned> g_lastDroughtMs{0};
std::atomic<bool> g_recovered{false};

const char* kRemedy =
    "run the game WINDOWED at a near-square resolution (F10 resolution picker; "
    "BioShock 1 reads the config only at startup, so restart after changing it). "
    "Exclusive fullscreen (windowed=0) is the untested lane and the known source "
    "of a dead swapchain lane on this engine";

bool foreground() {
    HWND hwnd = static_cast<HWND>(g_hwnd.load(std::memory_order_relaxed));
    if (!hwnd) return true; // unknown: do not use focus as an excuse
    HWND fg = GetForegroundWindow();
    if (!fg) return true;
    return fg == hwnd;
}

DWORD WINAPI Main(void*) {
    uint64_t lastPresents = bvr::d3d11_hook::present_count();
    uint64_t lastOkMs = GetTickCount64();
    uint64_t droughtStartMs = 0;
    unsigned stage = 0; // 0 = healthy, 1 = named, 2 = camera dropped, 3 = released

    for (;;) {
        Sleep(250);
        if (g_exit.load(std::memory_order_relaxed)) return 0;

        // No session, no headset to starve: this guard only ever reacts to a
        // live XR session that is being fed nothing.
        if (!bvr::vr::session_live()) {
            lastPresents = bvr::d3d11_hook::present_count();
            lastOkMs = GetTickCount64();
            stage = 0;
            continue;
        }

        const uint64_t now = GetTickCount64();
        const uint64_t presents = bvr::d3d11_hook::present_count();
        if (presents != lastPresents) {
            lastPresents = presents;
            lastOkMs = now;
            if (stage != 0) {
                g_recovered.store(true, std::memory_order_relaxed);
                BVR_LOG("[guard] presents RESUMED (%llu total) after %llu ms - drought "
                        "cleared at stage %u (%s)",
                        static_cast<unsigned long long>(presents),
                        static_cast<unsigned long long>(now - droughtStartMs), stage,
                        stage >= 3 ? "VR was released; re-arm with VR PRESET 1 once the "
                                     "lane is fixed"
                                   : "VR stayed armed");
                if (stage >= 1)
                    g_droughts.fetch_add(1, std::memory_order_relaxed);
                const uint64_t episode = now - droughtStartMs;
                unsigned prev = g_lastDroughtMs.load(std::memory_order_relaxed);
                while (episode > prev &&
                       !g_lastDroughtMs.compare_exchange_weak(prev, static_cast<unsigned>(episode),
                                                              std::memory_order_relaxed)) {}
            }
            stage = 0;
            continue;
        }

        const uint64_t gap = now - lastOkMs;
        if (gap < kDiagnoseMs) continue;

        // An unfocused game stops presenting by design. Never act there.
        if (!foreground()) {
            lastOkMs = now; // restart the clock once we are focused again
            continue;
        }

        if (stage == 0) {
            stage = 1;
            droughtStartMs = lastOkMs;
            g_recovered.store(false, std::memory_order_relaxed);
            BVR_LOG("[guard] PRESENT DROUGHT: a live VR session has received no game "
                    "frame for %llu ms while the process is foreground (state '%s', "
                    "first-Present windowed=%d). The headset is holding one stale "
                    "frame - this is the 'VR starts but the picture is black' state. "
                    "Base remedy: %s. Escalating: mono quad at %llus, release at %llus",
                    static_cast<unsigned long long>(gap), bvr::vr::session_state_name(),
                    g_windowed.load(std::memory_order_relaxed) ? 1 : 0, kRemedy,
                    static_cast<unsigned long long>(kCameraDropMs / 1000),
                    static_cast<unsigned long long>(kReleaseMs / 1000));
        } else if (stage == 1 && gap >= kCameraDropMs) {
            stage = 2;
            g_cameraDrops.fetch_add(1, std::memory_order_relaxed);
            BVR_LOG("[guard] dropping the head-driven camera (mono quad) so the engine's "
                    "own present lane can recover");
            bvr::vr::set_camera_mode(false);
        } else if (stage == 2 && gap >= kReleaseMs) {
            stage = 3;
            g_releases.fetch_add(1, std::memory_order_relaxed);
            BVR_LOG("[guard] releasing VR entirely - the game should fall back to flat. "
                    "If presents still do not resume, the engine's present lane is wedged "
                    "and only a game restart helps (see docs/PRESENT_DROUGHT.md)");
            bvr::vr::set_enabled(false);
        }
    }
}

} // namespace

void on_first_present(bool windowed, void* hwnd) {
    g_windowed.store(windowed, std::memory_order_relaxed);
    g_hwnd.store(hwnd, std::memory_order_relaxed);
    if (g_started.exchange(true, std::memory_order_relaxed)) return;
    g_exit.store(false, std::memory_order_relaxed);
    g_thread = CreateThread(nullptr, 0, &Main, nullptr, 0, nullptr);
    BVR_LOG("[guard] present-drought watchdog %s (windowed=%d; diagnose %llus, mono quad "
            "%llus, release %llus)",
            g_thread ? "started" : "FAILED to start", windowed ? 1 : 0,
            static_cast<unsigned long long>(kDiagnoseMs / 1000),
            static_cast<unsigned long long>(kCameraDropMs / 1000),
            static_cast<unsigned long long>(kReleaseMs / 1000));
}

void stop() {
    g_exit.store(true, std::memory_order_relaxed);
}

Status status() {
    Status s;
    s.running = g_thread != nullptr;
    s.windowed = g_windowed.load(std::memory_order_relaxed);
    s.droughts = g_droughts.load(std::memory_order_relaxed);
    s.cameraDrops = g_cameraDrops.load(std::memory_order_relaxed);
    s.releases = g_releases.load(std::memory_order_relaxed);
    s.lastDroughtMs = g_lastDroughtMs.load(std::memory_order_relaxed);
    s.recovered = g_recovered.load(std::memory_order_relaxed);
    return s;
}

const char* remedy_text() { return kRemedy; }

} // namespace bvr::vr::guard
