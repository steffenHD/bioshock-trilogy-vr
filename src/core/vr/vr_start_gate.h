#pragma once
// Delayed VR start: hold the XR bring-up back for a configurable time after the
// game's first Present.
//
// WHY. The engine's first seconds are its most fragile stretch - shader warmup,
// the startup movie, the first level load - and a VR session that comes up
// inside them owns the window's Present cadence for the whole of it. Deferring
// keeps that stretch flat and brings VR up on an already-running game.
//
// WHAT IS DELAYED, precisely. Only the SESSION. init_instance() still runs at
// framework init, i.e. runtime discovery, the 32-bit ActiveRuntime probe and the
// SteamVR-shim fallback all happen exactly where session 27 put them (after the
// swapchain hooks, so a hanging runtime cannot cost us the Present detour and
// with it crash::rearm). What waits is the xrCreateSession half inside
// on_present_begin - and with no session there is no xrWaitFrame, so the game
// runs at its own present rate until the gate opens.
//
// ONCE PER PROCESS. The gate is spent for good after its first open. A headset
// reconnect, a HMD standby/wake, or a VR off/on in the overlay must not cost
// another delay - that would turn a startup convenience into a bug.
//
// DIAGNOSTIC CONTRACT (2026-12-11 field log). While the gate holds it prints a
// line every 30 s carrying the elapsed time and its own poll count. The reason
// is that a Present path can stop being called - an OCCLUDED window makes DXGI
// return DXGI_STATUS_OCCLUDED and the game stops presenting, which stops every
// VR entry point with it - and silence from this gate then means "the detour is
// not running", not "still waiting". Reminders that keep coming with a climbing
// elapsed time prove the opposite, so the log answers the question instead of
// posing it.
//
// Controls:
//   env    BVR_VR_START_DELAY=<seconds>   (0 = off; read once, at the game's
//          first Present)
//   seam   `vrstart <seconds>` / `vrstart off` / `vrstart arm` / `vrstart`
//
// DEFAULT 30 s. The flat harnesses (tools/xrsim-*.ps1, the game-cmd/shot/click
// scripts) want VR immediately, so they set BVR_VR_START_DELAY=0 - see
// docs/VERIFICATION.md.

namespace bvr::vr {

// True when this present may run the VR half of the Present path. Records the
// game's first Present as the start of the delay, and latches open once the
// delay has elapsed. Present thread only; cheap (one relaxed load after the
// latch).
bool start_gate_should_run();

// Delay in seconds, 0 = VR starts immediately. Clamped to 0..3600.
void set_vr_start_delay(int seconds);
int vr_start_delay_seconds();

// True while the gate is still holding VR back (and would hold it again).
bool vr_start_pending();

// Seconds left before the gate opens; 0 when it is open or disabled.
unsigned vr_start_remaining_seconds();

// `vrstart ...` seam (game thread). Logs its own echoes.
void handle_start_command(const char* args);

} // namespace bvr::vr
