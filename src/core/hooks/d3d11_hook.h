#pragma once

#include <cstdint>

namespace bvr::d3d11_hook {

// Discovers the game's IDXGISwapChain vtable via a throwaway device/swapchain
// (kiero technique) and hooks Present + ResizeBuffers with MinHook. The game's
// own swapchain shares the vtable, so the hooks fire on its frames.
//
// If the game is running its D3D9 renderer instead, Present simply never
// fires — the log will show "installed" but no "first Present" line.
bool install();

// Lifetime Present count (telemetry: presents-per-frame-root ratios etc.).
//
// READ THIS BEFORE TRUSTING A ZERO: a third-party overlay that installs its own
// swapchain hook can route presents around this detour, and then this counter
// stays flat while the game keeps rendering perfectly on the desktop. That is
// exactly the field case the lane keeper exists for - it detects the re-route,
// re-asserts this detour on top of the intruder (chaining it, not bypassing it)
// and logs the module that did it. `present_lane_takeovers()` is the count.
uint64_t present_count();

// Thread id observed on the most recent Present (telemetry: single- vs
// multi-threaded render attribution - session 26, BS2 substrate work).
uint32_t last_present_tid();

// How many times a foreign overlay re-routed the present lane and the keeper
// noticed. Non-zero means presents were being taken away from the mod; every
// occurrence is logged with the offending module's name.
unsigned present_lane_takeovers();

// How many of those re-routes were successfully undone (detour re-asserted on
// top of the intruder). A takeover without a matching fixup is an unrecoverable
// lane loss and is logged as such.
unsigned present_lane_fixups();

// The swapchain's DXGI_SWAP_CHAIN_DESC.Windowed at the FIRST Present, inverted:
// true means the game presented an exclusive-fullscreen chain. Informational
// only - the third field log proved exclusive fullscreen is NOT the cause of the
// black headset (a windowed, near-square run behaves identically).
bool exclusive_fullscreen_at_first_present();

} // namespace bvr::d3d11_hook
