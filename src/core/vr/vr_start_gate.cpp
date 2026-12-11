#include "core/vr/vr_start_gate.h"

#include "core/util/log.h"

#include <windows.h>

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace bvr::vr {
namespace {

// DEFAULT 0 - THE GATE IS OFF AND STAYS OUT OF THE WAY (2026-12-11, second
// correction). It shipped at 30 s, then 120 s, on the theory that the engine's
// first seconds are fragile enough to be worth keeping flat. Nothing measured
// ever supported that, and the cost was real: with the gate closed no session
// exists, so the one line that would have diagnosed every report ("a session
// exists but the game is not presenting") could never be produced. A comfort
// feature that suppresses the instrument that judges it is a bad trade.
//
// The mechanism stays, deliberately - `vrstart <seconds>` or
// BVR_VR_START_DELAY=<n> arms it per launch, which is a real thing someone may
// want on weak hardware. It just no longer decides anything by default.
//
// The REMINDER below outlives the default. It is the only place the module can
// say, on its own, that the game stopped PRESENTING - and it can only say it
// while it is being polled, because the gate is called from the Present detour
// and from nowhere else. Reminders that keep arriving with the clock climbing
// prove the detour is alive; reminders that stop prove it is not. That
// distinction is what took three field logs to establish.
constexpr int kDefaultDelaySec = 0;
constexpr int kMaxDelaySec = 3600;
constexpr uint64_t kReminderMs = 30000;

std::atomic<int> g_delaySec{kDefaultDelaySec};
std::atomic<bool> g_armed{false};   // OFF unless a delay is asked for
std::atomic<bool> g_timed{false};   // the first Present stamped g_firstMs
std::atomic<uint64_t> g_firstMs{0}; // armed baseline (first Present, or a rebase)
std::atomic<bool> g_loggedWait{false};
std::atomic<uint64_t> g_lastSayMs{0}; // last "holding" line (reminder cadence)
std::atomic<uint32_t> g_polls{0};     // times this gate was consulted

// Read BVR_VR_START_DELAY once. Diagnostic-only, like BVR_SKIP: it exists so a
// test run can arm or skip the wait without touching the game, and it changes
// nothing when unset.
void read_env_once() {
    static std::atomic<bool> done{false};
    if (done.exchange(true)) return;
    const char* raw = std::getenv("BVR_VR_START_DELAY");
    if (!raw || !*raw) return;
    char* end = nullptr;
    const long v = std::strtol(raw, &end, 10);
    if (end == raw) {
        BVR_LOG("vrstart: BVR_VR_START_DELAY='%s' is not a number - keeping %d s", raw,
                g_delaySec.load(std::memory_order_relaxed));
        return;
    }
    int sec = static_cast<int>(v);
    if (sec < 0) sec = 0;
    if (sec > kMaxDelaySec) sec = kMaxDelaySec;
    g_delaySec.store(sec, std::memory_order_relaxed);
    g_armed.store(sec > 0, std::memory_order_relaxed);
    BVR_LOG("vrstart: delay %d s from BVR_VR_START_DELAY (%s)", sec,
            sec > 0 ? "VR held back" : "VR starts immediately");
}

} // namespace

bool start_gate_should_run() {
    read_env_once();
    if (!g_armed.load(std::memory_order_relaxed)) return true;

    const int delaySec = g_delaySec.load(std::memory_order_relaxed);
    const uint64_t now = GetTickCount64();
    if (!g_timed.exchange(true, std::memory_order_relaxed))
        g_firstMs.store(now, std::memory_order_relaxed);
    ++g_polls;

    const uint64_t first = g_firstMs.load(std::memory_order_relaxed);
    const uint64_t elapsedSec = (now - first) / 1000;

    if (elapsedSec >= static_cast<uint64_t>(delaySec)) {
        if (g_armed.exchange(false, std::memory_order_relaxed))
            BVR_LOG("vrstart: %llu s after the first Present - VR start gate OPEN, "
                    "the XR session comes up now (delay was %d s, %u presents seen)",
                    static_cast<unsigned long long>(elapsedSec), delaySec,
                    g_polls.load(std::memory_order_relaxed));
        return true;
    }

    if (!g_loggedWait.exchange(true, std::memory_order_relaxed)) {
        BVR_LOG("vrstart: VR held back for %d s (armed via seam/env; the game runs "
                "flat meanwhile)", delaySec);
        g_lastSayMs.store(now, std::memory_order_relaxed);
    } else if (now - g_lastSayMs.load(std::memory_order_relaxed) >= kReminderMs) {
        // The reminder is also the occlusion probe: a Present path that is not
        // running cannot print it. Elapsed climbing = the gate is alive.
        g_lastSayMs.store(now, std::memory_order_relaxed);
        BVR_LOG("vrstart: still holding (%llu s of %d s elapsed, %u gates polled) - "
                "no reminder after this one means the game stopped presenting",
                static_cast<unsigned long long>(elapsedSec), delaySec,
                g_polls.load(std::memory_order_relaxed));
    }
    return false;
}

void set_vr_start_delay(int seconds) {
    if (seconds < 0) seconds = 0;
    if (seconds > kMaxDelaySec) seconds = kMaxDelaySec;
    const int was = g_delaySec.exchange(seconds, std::memory_order_relaxed);
    if (seconds == 0) {
        g_armed.store(false, std::memory_order_relaxed);
        BVR_LOG("vrstart: delay OFF (was %d s) - the gate is open, VR starts on the "
                "next Present", was);
    } else {
        // Arming (or rebasing) counts from NOW. A first Present from minutes ago
        // would otherwise open the gate instantly on the very next call.
        g_armed.store(true, std::memory_order_relaxed);
        g_loggedWait.store(false, std::memory_order_relaxed);
        g_lastSayMs.store(GetTickCount64(), std::memory_order_relaxed);
        g_firstMs.store(GetTickCount64(), std::memory_order_relaxed);
        g_timed.store(true, std::memory_order_relaxed);
        BVR_LOG("vrstart: delay %d s (was %d s), counted from now - the next bring-up "
                "waits; a live session is unaffected", seconds, was);
    }
}

int vr_start_delay_seconds() { return g_delaySec.load(std::memory_order_relaxed); }

bool vr_start_pending() {
    return g_armed.load(std::memory_order_relaxed) &&
           g_delaySec.load(std::memory_order_relaxed) > 0;
}

unsigned vr_start_remaining_seconds() {
    if (!vr_start_pending()) return 0;
    if (!g_timed.load(std::memory_order_relaxed)) return 0; // not started yet
    const uint64_t first = g_firstMs.load(std::memory_order_relaxed);
    const uint64_t elapsedSec = (GetTickCount64() - first) / 1000;
    const uint64_t want = static_cast<uint64_t>(g_delaySec.load(std::memory_order_relaxed));
    return elapsedSec >= want ? 0u : static_cast<unsigned>(want - elapsedSec);
}

void handle_start_command(const char* args) {
    if (args && *args && strncmp(args, "off", 3) == 0) {
        set_vr_start_delay(0);
        return;
    }
    if (args && *args && strncmp(args, "arm", 3) == 0) {
        // `arm` re-arms the CURRENT delay, and 30 s if the delay is 0 - asking to
        // arm a disabled gate must not be a no-op.
        const int sec = vr_start_delay_seconds() > 0 ? vr_start_delay_seconds() : 30;
        set_vr_start_delay(sec);
        BVR_LOG("vrstart: gate re-armed at %d s from now", sec);
        return;
    }
    int sec = 0;
    if (args && sscanf_s(args, "%d", &sec) == 1) {
        set_vr_start_delay(sec);
        return;
    }
    // Bare command: status.
    BVR_LOG("vrstart: delay %d s | gate %s | remaining %u s | armed=%d timed=%d "
            "polls=%u (usage: vrstart <seconds>|off|arm|status)",
            g_delaySec.load(std::memory_order_relaxed),
            vr_start_pending() ? "WAITING" : "open",
            vr_start_remaining_seconds(),
            g_armed.load(std::memory_order_relaxed) ? 1 : 0,
            g_timed.load(std::memory_order_relaxed) ? 1 : 0,
            g_polls.load(std::memory_order_relaxed));
}

} // namespace bvr::vr
