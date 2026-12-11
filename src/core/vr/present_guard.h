#pragma once
// Present-drought guard: the headset-starvation watchdog.
//
// WHAT THIS IS FOR (v2 - corrected by the second field log)
//
// Log 1 (v0.8.3, 4K EXCLUSIVE fullscreen) and log 2 (the first version of this
// guard, 2112x2304 WINDOWED) both show the SAME thing, and it is not what the
// first draft of this file claimed:
//
//   *pacetrace.log* per run:  `TRACE ... presents/s 1` exactly ONCE, then
//   `presents/s 0` forever - and in log 2 that zero starts at 23:17:31, two
//   seconds after the first Present and TWO SECONDS BEFORE `VR PRESET 1` arms
//   anything at 23:17:33. So the engine's present lane dies on its own, before
//   the mod touches the renderer. Windowed vs exclusive fullscreen is NOT the
//   discriminator (log 2 is windowed=1 with the recommended near-square
//   resolution and behaves identically).
//
//   *bioshockvr.log* then shows the consequence: `build`/`forced`/`drain` at
//   900/s on a single game thread, `presents=0/s`, `2nd=0/s` (the second,
//   right-eye build is correctly refused by the "no present since last build"
//   stall guard), so stereo never engages and the headset holds the one frame
//   it was given - the pre-load black screen.
//
// Log 3 (autoVr=0, VR never armed, same 2112x2304 windowed) reproduces it with
// the mod practically inert, and the game is playable on the desktop while this
// counter stays at zero. That is not "the engine stopped presenting": it is our
// detour no longer being on the game's present path at all - which
// `d3d11_hook.cpp`'s lane keeper now detects, names and repairs (see the
// "foreign overlay took the present lane" note there).
//
// The mod therefore must not claim this failure, but it MUST name it, because
// `presents=0` is a single counter that nothing in the tree was watching.
//
// Stages (all patience-gated and foreground-gated; a loading screen legitimately
// freezes presents, the BS1 soak notes measured >4 s):
//   * LANE CHECK (first Present + 8 s): if the game has presented at most once,
//     say so ONCE, naming the case ("re-routed lane" vs "engine never presented")
//     and the flat A/B that attributes it. Log-only.
//   * 15 s of zero presents with a live session: declare the drought.
//   * 25 s: unwind the VR arm (`vrstereo off` + camera mode off). Log 2 proved
//     that dropping the camera mode alone changes nothing, so the unwind now
//     also drops 1t and the doubling - the two things that keep the game thread
//     spinning at 900 builds/s into a present lane that is not there. Both are
//     plain flag writes, so this is safe off the game thread; the hook install/
//     remove lane is NOT used.
//   * 40 s: release VR entirely (flat), so the user is not left in a black
//     headset when the engine still will not present.
//   * On recovery the guard logs WHICH stage was responsible.

namespace bvr::vr::guard {

// Called once, from the first Present (the earliest point where both the
// swapchain lane and a possible session are known). Idempotent.
void on_first_present(bool windowed, void* hwnd);

// Stops the watchdog thread (process teardown). Never required.
void stop();

// "vrguard status" telemetry for the log/overlay.
struct Status {
    bool running = false;
    bool windowed = false;
    bool laneDead = true;         // <= 1 present 8 s after the first
    unsigned droughts = 0;        // completed drought episodes this run
    unsigned unwinds = 0;         // stage 2 taken (VR arm unwound)
    unsigned releases = 0;        // stage 3 taken
    unsigned lastDroughtMs = 0;   // longest observed present gap, ms
    bool recovered = false;       // the last episode ended with presents back
};
Status status();

// The single log line this guard prints when it declares a drought - shared so
// a command/overlay can repeat it verbatim.
const char* remedy_text();

} // namespace bvr::vr::guard
