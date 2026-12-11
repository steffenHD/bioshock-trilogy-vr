#include "core/vr/present_guard.h"

#include "core/framework/command.h"
#include "core/hooks/d3d11_hook.h"
#include "core/util/log.h"
#include "core/vr/openxr_runtime.h"

#include <windows.h>

#include <atomic>

namespace bvr::vr::guard {
namespace {

constexpr uint64_t kLaneCheckMs = 8000;   // after the first Present: did the lane start?
constexpr uint64_t kDiagnoseMs = 15000;   // 15 s: name the state
constexpr uint64_t kUnwindMs = 25000;     // 25 s: unwind the VR arm
constexpr uint64_t kReleaseMs = 40000;    // 40 s: release VR, let the engine run flat

std::atomic<bool> g_started{false};
std::atomic<bool> g_exit{false};
std::atomic<bool> g_windowed{false};
std::atomic<void*> g_hwnd{nullptr};
std::atomic<uint64_t> g_firstPresentMs{0};
HANDLE g_thread = nullptr;

std::atomic<unsigned> g_droughts{0};
std::atomic<unsigned> g_unwinds{0};
std::atomic<unsigned> g_releases{0};
std::atomic<unsigned> g_lastDroughtMs{0};
std::atomic<bool> g_recovered{false};
std::atomic<bool> g_laneDead{true};

const char* kRemedy =
    "a game that is still visible and playable on the desktop while this counter "
    "reads zero is presenting on a path the mod is not on - the [present] lines name "
    "whatever re-routed it (the 2K/CSER overlay is the known one). If the desktop is "
    "frozen too, launch the game FLAT once (F10 > untick 'Auto-start VR at launch', or "
    "autoVr=0 in vrpreset.ini) and check whether presents stay at zero there as well";

bool foreground() {
    HWND hwnd = static_cast<HWND>(g_hwnd.load(std::memory_order_relaxed));
    if (!hwnd) return true; // unknown: do not use focus as an excuse
    HWND fg = GetForegroundWindow();
    if (!fg) return true;
    return fg == hwnd;
}

double seconds(uint64_t ms) { return static_cast<double>(ms) / 1000.0; }

DWORD WINAPI Main(void*) {
    uint64_t lastPresents = bvr::d3d11_hook::present_count();
    uint64_t lastOkMs = GetTickCount64();
    uint64_t droughtStartMs = 0;
    bool laneChecked = false;
    unsigned stage = 0; // 0 = healthy, 1 = named, 2 = unwound, 3 = released

    for (;;) {
        Sleep(250);
        if (g_exit.load(std::memory_order_relaxed)) return 0;

        const uint64_t now = GetTickCount64();
        const uint64_t presents = bvr::d3d11_hook::present_count();

        // ---- the lane check: did the present chain EVER get going? ---------
        // This is the line the field logs were missing. It is deliberately
        // before any session/arming gate: the engine decides this on its own.
        if (!laneChecked && g_firstPresentMs.load(std::memory_order_relaxed) != 0 &&
            now - g_firstPresentMs.load(std::memory_order_relaxed) >= kLaneCheckMs) {
            laneChecked = true;
            const bool dead = presents <= 1;
            g_laneDead.store(dead, std::memory_order_relaxed);
            if (dead) {
                // A game that keeps being playable on the desktop while this
                // counter reads zero is NOT a stopped engine - the presents are
                // happening on a path this detour is no longer on. The lane
                // keeper in d3d11_hook.cpp says which, with a module name.
                const unsigned reroutes = bvr::d3d11_hook::present_lane_takeovers();
                BVR_LOG("[guard] PRESENT LANE DID NOT START: the game has presented %llu "
                        "frame(s) total, %0.1f s after its first Present (foreground=%d, "
                        "windowed=%d, session=%s, lane-reroutes=%u). Everything the mod "
                        "does downstream (stereo doubling, eye capture, the headset quad, "
                        "the F10 overlay) reads from this lane. Remedy: %s",
                        static_cast<unsigned long long>(presents), seconds(kLaneCheckMs),
                        foreground() ? 1 : 0, g_windowed.load(std::memory_order_relaxed) ? 1 : 0,
                        bvr::vr::session_live() ? bvr::vr::session_state_name() : "none",
                        reroutes, kRemedy);
            } else {
                BVR_LOG("[guard] present lane healthy: %llu presents in the first %0.1f s",
                        static_cast<unsigned long long>(presents), seconds(kLaneCheckMs));
            }
        }

        // No session, no headset to starve: this guard only reacts to a live XR
        // session that is being fed nothing.
        if (!bvr::vr::session_live()) {
            lastPresents = presents;
            lastOkMs = now;
            stage = 0;
            continue;
        }

        if (presents != lastPresents) {
            lastPresents = presents;
            lastOkMs = now;
            if (stage != 0) {
                g_recovered.store(true, std::memory_order_relaxed);
                g_droughts.fetch_add(1, std::memory_order_relaxed);
                const uint64_t episode = now - droughtStartMs;
                unsigned prev = g_lastDroughtMs.load(std::memory_order_relaxed);
                while (episode > prev &&
                       !g_lastDroughtMs.compare_exchange_weak(prev,
                                                              static_cast<unsigned>(episode),
                                                              std::memory_order_relaxed)) {}
                BVR_LOG("[guard] presents RESUMED (%llu total) after %0.1f s - drought "
                        "cleared at stage %u (%s)",
                        static_cast<unsigned long long>(presents), seconds(episode), stage,
                        stage == 1 ? "VR stayed armed: the armed VR path starved the present "
                                     "lane"
                                   : stage == 2 ? "the VR arm was the culprit: 1t + the "
                                                  "doubling are off, VR kept alive"
                                                : "VR was released");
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
            BVR_LOG("[guard] PRESENT DROUGHT: a live VR session has received no game frame "
                    "for %0.1f s while the process is foreground (state '%s', windowed=%d, "
                    "lane-dead=%d, lane-reroutes=%u). The headset is holding one stale "
                    "frame - this is the 'VR starts but the picture is black' state. "
                    "Escalating: unwind the VR arm at %0.0f s, release VR at %0.0f s",
                    seconds(gap), bvr::vr::session_state_name(),
                    g_windowed.load(std::memory_order_relaxed) ? 1 : 0,
                    g_laneDead.load(std::memory_order_relaxed) ? 1 : 0,
                    bvr::d3d11_hook::present_lane_takeovers(), seconds(kUnwindMs),
                    seconds(kReleaseMs));
        } else if (stage == 1 && gap >= kUnwindMs) {
            stage = 2;
            g_unwinds.fetch_add(1, std::memory_order_relaxed);
            // Log 2 measured that dropping the CAMERA MODE alone recovers nothing
            // (23:17:54, no present for the next 30 s). What keeps the machine busy
            // instead of presenting is the armed VR arm itself: structural 1t plus the
            // stereo doubling drive ~900 builds/s into a present lane that is not
            // there. Both are plain atomic flag writes inside the adapter, so this is
            // safe off the game thread - the hook install/remove lane is not touched.
            BVR_LOG("[guard] unwinding the VR arm (vrstereo off = 1t + doubling + camera "
                    "mode) so the engine is left with its OWN render path. Dropping the "
                    "camera mode alone was measured NOT to help (field log 2)");
            bvr::vr::set_camera_mode(false);
            bvr::command::dispatch_line("vrstereo off");
        } else if (stage == 2 && gap >= kReleaseMs) {
            stage = 3;
            g_releases.fetch_add(1, std::memory_order_relaxed);
            BVR_LOG("[guard] releasing VR entirely - the game is left FLAT. If presents "
                    "still do not resume, the engine's own present lane is wedged and only "
                    "a game restart helps (docs/PRESENT_DROUGHT.md)");
            bvr::vr::set_enabled(false);
        }
    }
}

} // namespace

void on_first_present(bool windowed, void* hwnd) {
    g_windowed.store(windowed, std::memory_order_relaxed);
    g_hwnd.store(hwnd, std::memory_order_relaxed);
    g_firstPresentMs.store(GetTickCount64(), std::memory_order_relaxed);
    if (g_started.exchange(true, std::memory_order_relaxed)) return;
    g_exit.store(false, std::memory_order_relaxed);
    g_thread = CreateThread(nullptr, 0, &Main, nullptr, 0, nullptr);
    BVR_LOG("[guard] present-drought watchdog %s (windowed=%d; lane check +%.0fs, diagnose "
            "%.0fs, unwind %.0fs, release %.0fs)",
            g_thread ? "started" : "FAILED to start", windowed ? 1 : 0,
            seconds(kLaneCheckMs), seconds(kDiagnoseMs), seconds(kUnwindMs),
            seconds(kReleaseMs));
}

void stop() {
    g_exit.store(true, std::memory_order_relaxed);
}

Status status() {
    Status s;
    s.running = g_thread != nullptr;
    s.windowed = g_windowed.load(std::memory_order_relaxed);
    s.laneDead = g_laneDead.load(std::memory_order_relaxed);
    s.droughts = g_droughts.load(std::memory_order_relaxed);
    s.unwinds = g_unwinds.load(std::memory_order_relaxed);
    s.releases = g_releases.load(std::memory_order_relaxed);
    s.lastDroughtMs = g_lastDroughtMs.load(std::memory_order_relaxed);
    s.recovered = g_recovered.load(std::memory_order_relaxed);
    return s;
}

const char* remedy_text() { return kRemedy; }

} // namespace bvr::vr::guard
