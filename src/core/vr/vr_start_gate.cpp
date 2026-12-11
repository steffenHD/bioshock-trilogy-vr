#include "core/vr/vr_start_gate.h"

#include "core/util/log.h"

#include <windows.h>

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace bvr::vr {
namespace {

// 120 s by default: the reported target is "VR comes up after two minutes".
// Overridable per launch with BVR_VR_START_DELAY (the flat harnesses use 0 so a
// simulator run does not sit through the wait).
constexpr int kDefaultDelaySec = 120;
constexpr int kMaxDelaySec = 3600;

std::atomic<int> g_delaySec{kDefaultDelaySec};
std::atomic<bool> g_armed{true};    // false once the gate has opened for good
std::atomic<bool> g_timed{false};   // the first Present stamped g_firstMs
std::atomic<uint64_t> g_firstMs{0}; // the game's first Present (armed baseline)
std::atomic<bool> g_loggedWait{false};

// Read BVR_VR_START_DELAY once. Diagnostic-only, like BVR_SKIP: it exists so a
// test run is not a two-minute wait, and it changes nothing when unset.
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
    if (sec == 0) g_armed.store(false, std::memory_order_relaxed);
    BVR_LOG("vrstart: delay %d s from BVR_VR_START_DELAY", sec);
}

} // namespace

bool start_gate_should_run() {
    read_env_once();
    if (!g_armed.load(std::memory_order_relaxed)) return true;

    const int delaySec = g_delaySec.load(std::memory_order_relaxed);
    if (!g_timed.exchange(true, std::memory_order_relaxed))
        g_firstMs.store(GetTickCount64(), std::memory_order_relaxed);

    const uint64_t first = g_firstMs.load(std::memory_order_relaxed);
    const uint64_t elapsedSec = (GetTickCount64() - first) / 1000;

    if (elapsedSec >= static_cast<uint64_t>(delaySec)) {
        if (g_armed.exchange(false, std::memory_order_relaxed))
            BVR_LOG("vrstart: %llu s after the first Present - VR start gate OPEN, "
                    "the XR session comes up now (delay was %d s)",
                    static_cast<unsigned long long>(elapsedSec), delaySec);
        return true;
    }

    if (!g_loggedWait.exchange(true, std::memory_order_relaxed))
        BVR_LOG("vrstart: VR held back for %d s (game runs flat meanwhile; "
                "`vrstart <seconds>` or BVR_VR_START_DELAY=0 overrides)",
                delaySec);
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
    } else if (g_armed.load(std::memory_order_relaxed)) {
        // Rebase: the new delay counts from NOW, not from a first Present that may
        // be minutes old, or `vrstart 600` on a running game would open instantly.
        g_firstMs.store(GetTickCount64(), std::memory_order_relaxed);
        g_timed.store(true, std::memory_order_relaxed);
        BVR_LOG("vrstart: delay %d s (was %d s), counted from now", seconds, was);
    } else {
        BVR_LOG("vrstart: delay %d s stored, but the gate already opened this session - "
                "`vrstart arm` re-arms it", seconds);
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
        g_armed.store(true, std::memory_order_relaxed);
        g_loggedWait.store(false, std::memory_order_relaxed);
        g_firstMs.store(GetTickCount64(), std::memory_order_relaxed);
        g_timed.store(true, std::memory_order_relaxed);
        BVR_LOG("vrstart: gate re-armed (%d s from now) - the NEXT bring-up waits; a "
                "live session is unaffected",
                g_delaySec.load(std::memory_order_relaxed));
        return;
    }
    int sec = 0;
    if (args && sscanf_s(args, "%d", &sec) == 1) {
        set_vr_start_delay(sec);
        return;
    }
    // Bare command: status.
    BVR_LOG("vrstart: delay %d s | gate %s | remaining %u s | armed=%d timed=%d "
            "(usage: vrstart <seconds>|off|arm)",
            g_delaySec.load(std::memory_order_relaxed),
            vr_start_pending() ? "WAITING" : "open",
            vr_start_remaining_seconds(),
            g_armed.load(std::memory_order_relaxed) ? 1 : 0,
            g_timed.load(std::memory_order_relaxed) ? 1 : 0);
}

} // namespace bvr::vr
