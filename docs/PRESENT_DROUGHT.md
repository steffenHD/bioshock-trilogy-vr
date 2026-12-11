# Present drought - "VR starts, the headset is black, F10 does nothing"

Diagnosis page for one specific failure, written from **three** field logs on the same
machine (BioShock 1 Remastered v0.8.3, Quest 3 over Virtual Desktop/VDXR). It is **not**
the "no OpenXR runtime" case and **not** the "flat floating screen" case - in those the
log says so plainly.

## The one line that explains everything

In **all three** runs, the frame counter moves exactly once and then freezes - and the
freeze starts at the exact millisecond of the first Present:

```
23:29:33.105  first Present: backbuffer 2112x2304 format 28, windowed=1
23:29:33.105  crash: our exception filter had been displaced by 6D682571 [CSERHelper.dll+0x12571]
23:29:34.548  TRACE ... | presents/s 1 |
23:29:35.549  TRACE ... | presents/s 0 |      <- and never again, for the whole run
```

And it happens with **the VR arm completely inert**. Run 3 was made with `autoVr=0`, so
`VR PRESET 1` never armed: no `1t`, no stereo doubling, no camera drive. Still one
present, then zero, still on the CSER line. Meanwhile the game was **playable and visible
on the desktop** the whole time.

A game you can play is a game that is presenting. So the presents are happening - they
are just not happening **through this mod's hook any more**.

## What a takeover is, mechanically

CSERHelper.dll is the 2K/CSER overlay (it also re-arms the process exception filter, which
is what the log line above is). That class of overlay hooks `IDXGISwapChain::Present` by
**patching the vtable slot** - the same slot this mod's detour owns. When it wins, every
presenter that resolves Present through the vtable jumps straight to the real Present:

```mermaid
flowchart LR
  A["engine Present call"] --> B{"vtable slot Present"}
  B -->|before takeover| C["bioshockvr detour<br/>counter, XR quad, F10 overlay"]
  C --> D["real Present"]
  B -->|after takeover| D
```

Two user-visible symptoms, one cause:

1. **Black headset.** The XR quad is fed from inside the detour. The last frame it ever
   got was captured *before* the takeover - the pre-load black screen. It is then
   re-submitted unchanged, forever.
2. **F10 does nothing.** The overlay is also drawn from inside the detour. Once the slot
   is taken, it is never drawn and never toggled.

And three log symptoms that were previously read as engine trouble:

- `presents=0/s` while `build`/`forced`/`drain` run ~900/s (the engine is fine),
- `2nd=0/s` (the stereo stall guard correctly refuses a second build when it sees no
  presents - not a bug, a consequence),
- four whole runs of `pacetrace.log` showing `presents/s 0` while the desktop renders.

## Why the curves of the last two revisions were wrong

Being explicit, because both were committed before the evidence arrived:

| hypothesis | refuted by |
|---|---|
| "4K exclusive fullscreen breaks the swapchain lane" | run 2: windowed 2112x2304, identical |
| "the armed VR path (1t + doubling) starves the lane" | run 3: `autoVr=0`, never armed, identical |
| "the engine stopped presenting" | the game is playable on the desktop |
| "a third-party tool broke it" (likely) | **not refuted** - the CSER line is on every run |

## What this branch does

1. **A lane keeper** (`src/core/hooks/d3d11_hook.cpp`). Every 50 ms it compares the
   Present slot against this mod's detour - one pointer read, nothing else, zero cost
   when nothing is wrong. On a mismatch it logs the offending **module name** and
   re-asserts the detour **on top of** the intruder, so the overlay is *chained
   underneath* rather than bypassed:

   ```
   [present] the present lane was RE-ROUTED: the swapchain Present slot now holds 6D68.... [CSERHelper.dll], not this mod's detour. ...
   [present] present lane RECLAIMED - presents flow through the mod again (...) 
   ```

   If the re-assert cannot be made to stick, it says so once, in plain words, instead of
   leaving you with a black headset and no explanation.
2. **A lane check** at first Present + 8 s (`[guard] PRESENT LANE DID NOT START`),
   reporting `lane-reroutes=N` so the two cases are distinguishable in one glance:
   presents stolen by an overlay, versus the engine genuinely not presenting.
3. **A present-drought guard** for the session case: 15 s declare, 25 s unwind the VR arm
   (`vrstereo off`), 40 s release VR, and which stage restored the picture.
4. Exclusive fullscreen is still mentioned at the first Present, but only as the untested
   lane - it is **not** the cause.

## What to do right now, without any rebuild

1. **Turn the 2K/CSER overlay off and relaunch.** In BioShock 1 it is the in-game
   "overlay" option (Settings > Graphics/Gameplay depending on build) plus whatever 2K
   launcher integration is installed. If the desktop game is playable but the headset is
   black and F10 is dead, this is the first thing to eliminate - you do not need the new
   build to test it, only the log line count afterwards.
2. **Anything else that hooks Present is the same class.** Discord, RTSS/MSI Afterburner
   (RivaTuner), GeForce Experience/ShadowPlay, OBS game capture, ReShade, Special K,
   Steam in-home overlay, Xbox Game Bar. Test by closing them all, launching, and
   checking whether `pacetrace.log` now counts up (`presents/s` in the tens).
3. Keep the 2K overlay off for VR regardless: an overlay that owns Present will always
   fight the mod for that slot, and this branch's keeper makes it a survivable fight
   rather than a silent one.

How to confirm which module it is, on the OLD build, without any tools of mine:

```powershell
# every run that had the problem prints this line at the first Present
Select-String -Path "$env:LOCALAPPDATA\BioshockVR\bioshockvr.log" -Pattern 'displaced by'

# and the frame counter frozen at 1 next to a live build loop
Select-String -Path "$env:LOCALAPPDATA\BioshockVR\bioshockvr.log" -Pattern 'presents=0/s' | Select-Object -First 3
```

If you want the exact intruder rather than the inference: with the new build the
`[present] ... RE-ROUTED ... [module.dll]` line names it outright.

## For maintainers

- The keeper's repair is a **chain**, not a replacement: `MH_CreateHook(intruder, ...)`
  with the trampoline going into `g_origPresent` means our detour calls the overlay's,
  which calls the real Present. Both run; neither is bypassed.
- The 50 ms cadence plus a single pointer comparison is deliberate: it must be safe on a
  path where somebody else is actively patching the same slot, and it must cost nothing
  when nobody is.
- `MH_DisableHook(slot)` before re-creating is what keeps MinHook from reporting
  `ALREADY_CREATED`. The keeper retries on the next tick if anything fails.
- The deeper fix - not depending on the vtable slot at all - would be a Present hook that
  survives slot squash by construction (an IAT hook on the game module, or hooking
  `IDXGIFactory::CreateSwapChain` and wrapping the returned object). Not done here: the
  keeper solves the observed case with less risk to a working install.
