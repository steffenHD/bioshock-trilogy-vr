#pragma once
// Present-drought guard: the headset-starvation watchdog.
//
// WHY THIS EXISTS (field log, BS1 v0.8.3, Quest 3 + VDXR, 4K exclusive
// fullscreen): the VR session came up, the first frame was submitted, VR PRESET 1
// armed - and from that moment the game reported `presents=0/s` for minutes
// while the engine kept building and force-flushing ~850 frames/s
// (`[reentry] mode=1T drain=850/s forced=850/s build=850/s ... presents=0/s`).
// Nothing in the mod noticed: the BS1 reentry watchdog only fires when builds
// AND presents are BOTH frozen, and here builds were the fastest thing in the
// process. The XR side kept its session healthy (`presents/s 0 submitted/s 0`,
// 1 Hz trace, laser quad visible), so the headset simply held the ONE stale
// (pre-load, black) frame forever. To the user that is "VR starts but the picture
// is black" - with zero log evidence naming it.
//
// This guard gives that state a name and a bounded, fail-soft way out:
//   1. it states the drought (with the numbers and the lane it armed on),
//   2. it drops the head-driven camera so the game falls back to the mono quad,
//   3. it releases VR entirely so the engine's own present lane can recover,
// and it says which of the three actually restored presents.
// Every step is a public, fail-soft core call - nothing here can be worse than
// the black screen it is reacting to.
//
// Modeled on BS2's sidestep lane (docs/bioshock2/FREEZE_HANDOFF.md): when a
// predicted wedge state is detected, drop the doubling, recover, and re-arm only
// once the pipeline is provably moving again. The difference here is that the
// detection signal is the one the field log actually shows (presents flat while
// the game thread is alive), not a stack signature.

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
    unsigned droughts = 0;        // completed drought episodes this run
    unsigned cameraDrops = 0;     // step 2 taken
    unsigned releases = 0;        // step 3 taken
    unsigned lastDroughtMs = 0;   // longest observed present gap, ms
    bool recovered = false;       // the last episode ended with presents back
};
Status status();

// The single log line this guard prints when it declares a drought - shared so
// a command/overlay can repeat it verbatim.
const char* remedy_text();

} // namespace bvr::vr::guard
