#pragma once

#include <cstdint>

namespace bvr::d3d11_hook {

// Discovers the game's IDXGISwapChain vtable via a throwaway device/swapchain
// (kiero technique) and hooks it with MinHook. The game's own swapchain shares
// the vtable, so the hooks fire on its frames.
//
// BOTH present entry points are hooked, on purpose. `Present` (slot 8) and
// `IDXGISwapChain1::Present1` (slot 22) are separate functions on the same
// object, and a title or an overlay that wraps the game's swapchain can present
// exclusively through Present1 - which a Present-only hook never sees.
//
// If the game is running its D3D9 renderer instead, neither detour fires — the
// log will show "installed" but no "first Present" line.
bool install();

// Lifetime frame counts, per entry point. READ THIS BEFORE TRUSTING A ZERO.
//
// A flat count has been the hardest thing to interpret on this title, so the
// module no longer asks anyone to interpret it from one number: `probe_present_lane`
// logs DXGI's OWN present tally (`IDXGISwapChain::GetLastPresentCount`, which
// counts below every hook) next to these counters and the frame inspector's draw
// census, every two seconds while anything moves. That line distinguishes:
//   * presents happening but not through this mod,
//   * the process not presenting at all,
//   * the engine no longer drawing.
// Four earlier hypotheses about a flat counter were refuted by logs; this is what
// replaced guessing.
uint64_t present_count();   // frames recorded through IDXGISwapChain::Present
uint64_t present1_count();  // frames recorded through IDXGISwapChain1::Present1

// Thread id observed on the most recent recorded frame (telemetry: single- vs
// multi-threaded render attribution - session 26, BS2 substrate work).
uint32_t last_present_tid();

// How many times a foreign module re-routed either present slot and the keeper
// noticed. Non-zero means presents were being taken away from the mod; every
// occurrence is logged with the offending module's name.
unsigned present_lane_takeovers();

// How many of those re-routes were successfully undone (detour re-asserted on
// top of the intruder). A takeover without a matching fixup is an unrecoverable
// lane loss and is logged as such.
unsigned present_lane_fixups();

// The swapchain's DXGI_SWAP_CHAIN_DESC.Windowed at the first recorded frame,
// inverted: true means an exclusive-fullscreen chain. Informational only - the
// field logs proved exclusive fullscreen is NOT the cause of the black headset
// (a windowed, near-square run behaves identically).
bool exclusive_fullscreen_at_first_present();

} // namespace bvr::d3d11_hook
