#pragma once
// Present-drought guard: the headset-starvation watchdog.
//
// A NOTE ON HOW MANY TIMES THIS DIAGNOSIS WAS WRONG. Four field logs, four
// successive explanations, three refuted by the next log. Recording them in order
// is the cheapest way to stop the next reader re-deriving them:
//
//   1. "4K exclusive fullscreen breaks the present lane" - refuted: a windowed
//      2112x2304 run behaves identically.
//   2. "the armed VR path (1t + doubling) starves the lane" - refuted: a run with
//      autoVr=0, VR never armed, behaves identically.
//   3. "an overlay squashed the swapchain Present slot" - refuted by the keeper
//      itself: `lane-reroutes=0`. The slot never changed, so nothing bypassed the
//      detour; the engine simply stopped calling Present.
//   4. "the game presents through IDXGISwapChain1::Present1" - the surviving
//      explanation, and the one `d3d11_hook.cpp` now covers by hooking both
//      entry points.
//
// What the guard is for, regardless of which of those is true: `presents` is one
// counter, and nothing else in the tree was watching it. Every symptom the user
// reported - black headset, dead F10 overlay, wrong counters - reduces to "the
// mod is not being told that frames happen", and the guard says that out loud
// within eight seconds instead of leaving a silent log.
//
// Stages (patience-gated and foreground-gated; a loading screen legitimately
// freezes presents - the BS1 soak notes measured >4 s):
//   * LANE CHECK (first frame + 8 s): if at most one frame has been recorded,
//     say so ONCE, with the lane counters and the flat A/B that attributes it.
//   * 15 s of zero frames with a live session: declare the drought.
//   * 25 s: unwind the VR arm (1t + doubling + camera mode) so the engine is
//     left with its own render path. This needs the ADAPTER's command seam, not
//     the core vocabulary - the first attempt called into core and logged
//     "unknown command: vrstereo" while believing it had acted.
//   * 40 s: release VR entirely (flat), so the user is not left in a black
//     headset when the lane still will not come back.
//   * On recovery the guard logs WHICH stage was responsible.

#include <cstdint>

namespace bvr::vr::guard {

// Called once, from the first recorded frame (the earliest point where both the
// swapchain lane and a possible session are known). Idempotent.
void on_first_present(bool windowed, void* hwnd);

// Stops the watchdog thread (process teardown). Never required.
void stop();

// "vrguard status" telemetry for the log/overlay.
struct Status {
    bool running = false;
    bool windowed = false;
    bool laneDead = true;         // <= 1 frame 8 s after the first
    unsigned droughts = 0;        // completed drought episodes this run
    unsigned unwinds = 0;         // stage 2 taken (VR arm unwound)
    unsigned releases = 0;        // stage 3 taken
    unsigned lastDroughtMs = 0;   // longest observed frame gap, ms
    bool recovered = false;       // the last episode ended with frames back
};
Status status();

// The single log line this guard prints when it declares a drought - shared so
// a command/overlay can repeat it verbatim.
const char* remedy_text();

// Total frames recorded through EITHER present entry point. The guard uses this
// rather than one lane's counter, so a game that switches from Present to
// Present1 mid-run does not read as a drought.
uint64_t frames_recorded();

} // namespace bvr::vr::guard
