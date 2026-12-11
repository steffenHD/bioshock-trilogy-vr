#pragma once
// Delayed VR start: optionally hold the XR bring-up back for a configurable time
// after the game's first Present.
//
// DEFAULT: OFF (delay 0). This began as a shipped 120 s default on the theory
// that the engine's first seconds - shader warmup, the startup movie, the first
// level load - are fragile enough to be worth staying flat through. That theory
// was never measured, and it cost the project its main diagnostic: while the
// gate holds, NO session exists, so the module cannot report the one fact that
// answers almost every "VR does not start" report - "a session exists, but the
// game is not presenting". A feature that suppresses the instrument judging it
// is not worth its default. The mechanism remains, armable, because deferring
// VR on weak hardware is a real thing someone may want.
//
// Arm it with:  `vrstart <seconds>` / `vrstart arm` (command.txt), or the
//               BVR_VR_START_DELAY=<seconds> environment variable.
//
// WHAT IS DELAYED, precisely. Only the SESSION. init_instance() still runs at
// framework init, i.e. runtime discovery, the 32-bit ActiveRuntime probe and the
// SteamVR-shim fallback all happen exactly where session 27 put them (after the
// swapchain hooks, so a hanging runtime cannot cost us the Present detour and
// with it crash::rearm). What waits is the xrCreateSession half inside
// on_present_begin - and with no session there is no xrWaitFrame, so the game
// runs at its own present rate until the gate opens.
//
// ONCE PER PROCESS. The gate is spent after its first open. A headset standby/
// wake, a runtime reconnect, or a VR off/on in the overlay must not cost another
// delay - that would turn a startup convenience into a bug.
//
// THE DIAGNOSTIC CONTRACT, which is the reason the gate still has a body. It is
// called from the Present detour and from NOWHERE else, so it is a probe of the
// present path itself. While it holds it prints a line every 30 s carrying the
// elapsed time and its own poll count:
//   reminders keep arriving, clock climbing -> the present detour is alive
//   reminders stop                           -> the game stopped presenting
// That distinction cost three field logs to establish (2026-12-11): BioShock
// skips Present entirely while its window is OCCLUDED or minimized, DXGI reports
// the surface occluded, the engine spins at ~1900 CalcView/s, and everything VR
// hangs off the missing call - the F10 overlay, xrPollEvent (so a session sits in
// IDLE forever), the paced frame loop, and this gate's clock.
//
// NOTE FOR ANYONE REORGANISING THE PRESENT DETOUR: keep start_gate_should_run()
// on the path, even with the delay off. It is the only self-report of a dead
// present path the module has.

namespace bvr::vr {

// True when this present may run the VR half of the Present path. Records the
// game's first Present as the start of any armed delay, and latches open once it
// elapses. Present thread only; one relaxed load when disarmed (the default).
bool start_gate_should_run();

// Delay in seconds, 0 = VR starts immediately. Clamped to 0..3600. A non-zero
// value (re)arms the gate and counts from now.
void set_vr_start_delay(int seconds);
int vr_start_delay_seconds();

// True while the gate is armed and still holding VR back.
bool vr_start_pending();

// Seconds left before the gate opens; 0 when it is open or disabled.
unsigned vr_start_remaining_seconds();

// `vrstart ...` seam (game thread). Logs its own echoes.
void handle_start_command(const char* args);

} // namespace bvr::vr
