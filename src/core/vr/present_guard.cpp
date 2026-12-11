#include "core/vr/present_guard.h"

#include "core/framework/command.h"
#include "core/hooks/d3d11_hook.h"
#include "core/util/log.h"
#include "core/vr/openxr_runtime.h"

#include <windows.h>

#include <atomic>

namespace bvr::vr::guard {
namespace {

constexpr uint64_t kLaneCheckMs = 8000;   // after the first frame: did the lane start?
constexpr uint64_t kDiagnoseMs = 15000;   // 15 s: name the state
constexpr uint64_t kUnwindMs = 25000;     // 25 s: unwind the VR arm
constexpr uint64_t kReleaseMs = 40000;    // 40 s: release VR, let the engine run flat

std::atomic<bool> g_started{false};
std::atomic<bool> g_exit{false};
std::atomic<bool> g_windowed{false};
std::atomic<void*> g_hwnd{nullptr};
std::atomic<uint64_t> g_firstFrameMs{0};
HANDLE g_thread = nullptr;

std::atomic<unsigned> g_droughts{0};
std::atomic<unsigned> g_unwinds{0};
std::atomic<unsigned> g_releases{0};
std::atomic<unsigned> g_lastDroughtMs{0};
std::atomic<bool> g_recovered{false};
std::atomic<bool> g_laneDead{true};

const char* kRemedy =
    "if the desktop game is playable while this counter reads zero, the mod is not on the "
    "present path the game uses - the install line names both entry points it hooks, and "
    "the lane counters above say which one the game actually uses. If the desktop is "
    "frozen too, launch FLAT once (F10 > untick 'Auto-start VR at launch', or autoVr=0 in "
    "vrpreset.ini) and check whether frames are recorded there";

bool foreground() {
    HWND hwnd = static_cast<HWND>(g_hwnd.load(std::memory_order_relaxed));
    if (!hwnd) return true; // unknown: do not use focus as an excuse
    HWND fg = GetForegroundWindow();
    if (!fg) return true;
    return fg == hwnd;
}

double seconds(uint64_t ms) { return static_cast<double>(ms) / 1000.0; }

// Both present entry points, summed. A game that presents through Present1 has a
// legitimate zero on Present's own counter; a drought must never be declared from
// the wrong counter.
uint64_t frames() {
    return bvr::d3d11_hook::present_count() + bvr::d3d11_hook::present1_count();
}

// Longest episode so far. Only this thread writes it, so a plain compare-and-set
// with a masked store is enough - no reinterpret_cast games on the atomic value.
void note_episode(uint64_t episodeMs) {
    if (episodeMs <= g_lastDroughtMs.load(std::memory_order_relaxed)) return;
    if (episodeMs > 0xFFFFFFFFull) episodeMs = 0xFFFFFFFFull;
    g_lastDroughtMs.store(static_cast<unsigned>(episodeMs), std::memory_order_relaxed);
}

DWORD WINAPI Main(void*) {
    uint64_t lastFrames = frames();
    uint64_t lastOkMs = GetTickCount64();
    uint64_t droughtStartMs = 0;
    bool laneChecked = false;
    unsigned stage = 0; // 0 = healthy, 1 = named, 2 = unwound, 3 = released

    for (;;) {
        Sleep(250);
        if (g_exit.load(std::memory_order_relaxed)) return 0;

        const uint64_t now = GetTickCount64();
        const uint64_t recorded = frames();

        // ---- the lane check: did the present chain EVER get going? ---------
        // Printed before any session/arming gate: the engine decides this itself.
        if (!laneChecked && g_firstFrameMs.load(std::memory_order_relaxed) != 0 &&
            now - g_firstFrameMs.load(std::memory_order_relaxed) >= kLaneCheckMs) {
            laneChecked = true;
            const bool dead = recorded <= 1;
            g_laneDead.store(dead, std::memory_order_relaxed);
            if (dead) {
                BVR_LOG("[guard] PRESENT LANE DID NOT START: %llu frame(s) recorded in the "
                        "first %0.1f s (Present=%llu via slot 8, Present1=%llu via slot 22; "
                        "foreground=%d, windowed=%d, session=%s, lane-reroutes=%u). "
                        "Everything the mod does downstream - stereo doubling, eye capture, "
                        "the headset quad, the F10 overlay - reads from these lanes. %s",
                        static_cast<unsigned long long>(recorded), seconds(kLaneCheckMs),
                        static_cast<unsigned long long>(bvr::d3d11_hook::present_count()),
                        static_cast<unsigned long long>(bvr::d3d11_hook::present1_count()),
                        foreground() ? 1 : 0, g_windowed.load(std::memory_order_relaxed) ? 1 : 0,
                        bvr::vr::session_live() ? bvr::vr::session_state_name() : "none",
                        bvr::d3d11_hook::present_lane_takeovers(), kRemedy);
            } else {
                BVR_LOG("[guard] present lane healthy: %llu frames in the first %0.1f s "
                        "(Present=%llu, Present1=%llu)",
                        static_cast<unsigned long long>(recorded), seconds(kLaneCheckMs),
                        static_cast<unsigned long long>(bvr::d3d11_hook::present_count()),
                        static_cast<unsigned long long>(bvr::d3d11_hook::present1_count()));
            }
        }

        // No session, no headset to starve: only react to a live session fed nothing.
        if (!bvr::vr::session_live()) {
            lastFrames = recorded;
            lastOkMs = now;
            stage = 0;
            continue;
        }

        if (recorded != lastFrames) {
            lastFrames = recorded;
            lastOkMs = now;
            if (stage != 0) {
                g_recovered.store(true, std::memory_order_relaxed);
                g_droughts.fetch_add(1, std::memory_order_relaxed);
                const uint64_t episode = now - droughtStartMs;
                note_episode(episode);
                BVR_LOG("[guard] frames RESUMED (%llu total) after %0.1f s - drought cleared "
                        "at stage %u (%s)",
                        static_cast<unsigned long long>(recorded), seconds(episode), stage,
                        stage == 1 ? "VR stayed armed: the armed VR path starved the lane"
                                   : stage == 2 ? "the VR arm was the culprit: 1t + doubling "
                                                  "are off, VR kept alive"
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
            BVR_LOG("[guard] PRESENT DROUGHT: no frame recorded for %0.1f s while the process "
                    "is foreground (state '%s', windowed=%d, lane-dead=%d, lane-reroutes=%u). "
                    "The headset is holding one stale frame - the 'VR starts but the picture "
                    "is black' state. Escalating: unwind the VR arm at %0.0f s, release VR at "
                    "%0.0f s",
                    seconds(gap), bvr::vr::session_state_name(),
                    g_windowed.load(std::memory_order_relaxed) ? 1 : 0,
                    g_laneDead.load(std::memory_order_relaxed) ? 1 : 0,
                    bvr::d3d11_hook::present_lane_takeovers(), seconds(kUnwindMs),
                    seconds(kReleaseMs));
        } else if (stage == 1 && gap >= kUnwindMs) {
            stage = 2;
            g_unwinds.fetch_add(1, std::memory_order_relaxed);
            // Log 2 measured that dropping the CAMERA MODE alone recovers nothing.
            // What keeps the machine busy instead of presenting is the armed VR arm
            // itself (1t + doubling drive ~900 builds/s); both are atomic flag writes
            // inside the adapter, so this is safe off the game thread.
            //
            // This line goes through command::dispatch_line, which asks the ADAPTER
            // first - and the adapter only sees it because it now implements
            // handleCommand. The first version called core directly and logged
            // "unknown command: vrstereo" while believing it had acted.
            bvr::vr::set_camera_mode(false);
            bvr::command::dispatch_line("vrstereo off");
            BVR_LOG("[guard] unwound the VR arm (vrstereo off = 1t + doubling + camera mode) "
                    "so the engine is left with its own render path");
        } else if (stage == 2 && gap >= kReleaseMs) {
            stage = 3;
            g_releases.fetch_add(1, std::memory_order_relaxed);
            BVR_LOG("[guard] releasing VR entirely - the game is left FLAT. If frames still "
                    "do not resume, the game's own present path is wedged and only a restart "
                    "helps (docs/PRESENT_DROUGHT.md)");
            bvr::vr::set_enabled(false);
        }
    }
}

} // namespace

void on_first_present(bool windowed, void* hwnd) {
    g_windowed.store(windowed, std::memory_order_relaxed);
    g_hwnd.store(hwnd, std::memory_order_relaxed);
    g_firstFrameMs.store(GetTickCount64(), std::memory_order_relaxed);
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

uint64_t frames_recorded() { return frames(); }

} // namespace bvr::vr::guard
