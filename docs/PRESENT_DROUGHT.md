# Present drought - "VR starts, the headset is black, F10 does nothing"

Diagnosis page for one specific failure, written from **five** field logs on the same
machine (BioShock 1 Remastered v0.8.3, Quest 3 over Virtual Desktop/VDXR, RTX 5090).

It is **not** the "no OpenXR runtime" case and **not** the "flat floating screen" case -
in those the log says so plainly.

**Status: the cause is NOT established.** What is established is the shape of the failure,
a working set of instruments, and five hypotheses that are now ruled out by measurement
rather than by argument. This page exists so the next attempt starts from the evidence
instead of from the obvious-looking guess.

## The shape, which has not changed in five runs

```
00:30:54.343  first Present: backbuffer 3840x2160 format 28, windowed=0
00:30:55.003  xr: first frame submitted to the headset (3840x2160 quad)
00:31:02.866  [guard] PRESENT LANE DID NOT START: 1 frame(s) recorded in the first 8.0 s
              (Present=1 via slot 8, Present1=0 via slot 22; foreground=1, windowed=0,
               session=READY, lane-reroutes=0)
```

One frame reaches the headset, then nothing - ever. Meanwhile:

- `pacetrace.log`: `presents/s 1` once, then `presents/s 0` for the rest of the run.
- `bioshockvr.log` (with VR armed): `build`/`forced`/`drain` ~900/s, `presents=0/s`,
  `2nd=0/s`.
- The F10 overlay never appears again (it is drawn from inside the present detour).
- `lane-reroutes=0`: the vtable slots the mod hooked are exactly what it put there.

## The five hypotheses, and what killed them

| # | hypothesis | refuted by |
|---|---|---|
| 1 | 4K exclusive fullscreen breaks the lane | a **windowed** 2112x2304 run behaves identically |
| 2 | the armed VR path (1t + stereo doubling) starves the lane | a run with **`autoVr=0`**, VR never armed, behaves identically |
| 3 | an overlay squashed the swapchain `Present` slot | `lane-reroutes=0` - the slot never changed, so nothing bypassed the detour |
| 4 | the game presents through `IDXGISwapChain1::Present1` | a build that hooks **both** entry points still records exactly one frame (`Present1=0`) |
| 5 | (open) the process stops presenting; or presents on a path no vtable hook can see | **not yet measured** - see below |

Every one of those was a reasonable inference and every one died on a measurement. That is
the reason this branch now ships an instrument instead of a sixth inference.

## What the next log answers, and how

`IDXGISwapChain::GetLastPresentCount` is DXGI's own tally for this swapchain. It is
incremented inside the runtime, **below every hook**, so it is an independent witness. The
keeper now logs it every two seconds next to this mod's counters and the frame inspector's
draw census:

```
[present] probe: DXGI GetLastPresentCount=8412 (+120 since last probe) | this mod recorded
          Present=1 Present1=0 | draws so far=2841951
```

Read it in three ways:

| DXGI count | mod counters | draws | conclusion |
|---|---|---|---|
| growing | flat | growing | presents **are** happening; the mod is not on their path. Only a caller that cached `Present` before the hook (or an internal present path) can do that. |
| flat | flat | growing | the process is **not** presenting while still drawing - a renderer-side stall between draw and present. |
| flat | flat | flat | the engine stopped both: a wedge upstream of the renderer. |
| growing | growing | growing | nothing is wrong, and the problem was elsewhere all along. |

That single line replaces hypotheses 1-4 with a measurement, and its outcome selects the
next step rather than leaving it to taste.

## What this branch still ships, independent of the cause

1. **The lane check** (`[guard] PRESENT LANE DID NOT START`, at first frame + 8 s) with
   per-lane counters. Five runs of this failure had no line naming it; now one exists,
   eight seconds in, and it prints the numbers instead of asking for trust.
2. **A present-drought guard** for the case where the lane starts and then starves:
   15 s declare, 25 s unwind the VR arm (`vrstereo off` via the adapter seam - which only
   works because this branch also gave `Bioshock1RAdapter` a `handleCommand`), 40 s
   release VR, and it logs which stage restored the picture.
3. **Both present entry points hooked**, and a keeper that repairs a re-routed slot by
   chaining on top of the intruder rather than replacing it.
4. Exclusive fullscreen is still called out at the first frame - as the untested lane,
   **not** as the cause.

## What to do right now, without any rebuild

None of this needs the new build, and each step is a real experiment rather than a
workaround:

1. **Launch flat once.** F10 > untick "Auto-start VR at launch", or `autoVr=0` in
   `%LOCALAPPDATA%\BioshockVR\vrpreset.ini` with the game closed. Play for a minute, then
   check `Get-Content "$env:LOCALAPPDATA\BioshockVR\pacetrace.log" -Tail 5`.
   - `presents/s` in the tens -> flat is fine, and the failure is specific to the VR-armed
     process. That is information the guard's stage log will then localise.
   - `presents/s` still 0 -> the process does not present **even without VR**. Then the
     mod is a passenger and the remaining suspects are the game's own renderer setup and
     the 2K/CSER overlay that appears in every one of these logs at the first frame
     (`crash: our exception filter had been displaced by CSERHelper.dll`).
2. **Close every Present-hooking tool for one launch:** the 2K in-game overlay itself,
   RTSS/Afterburner, GeForce Experience/ShadowPlay, Discord, OBS game capture, ReShade,
   Special K, Xbox Game Bar.
3. **Try exclusive fullscreen OFF** (windowed, near-square resolution, restart - see the
   resolution section of TROUBLESHOOTING). Not because it is the cause, but because it is
   the less tested lane and costs one launch.

If all three come back negative, attach `bioshockvr.log`, `bioshockvr.prev.log` and
`pacetrace.log` to an issue. The `[present] probe` line from this branch is the single most
useful artifact, because it turns "presents are zero" into one of four distinct states.

## For maintainers

- The probe runs on the keeper thread and touches only the swapchain pointer, a vtable
  read and one call, all SEH-guarded. It never takes a lock the game can hold.
- `frame_inspector::draw_call_census()` already existed and is the third number in the
  line; the draw-side question had an instrument the whole time and simply was not read.
- The `lane-reroutes=0` result is worth keeping in mind: MinHook-based vtable hooks are
  only as good as the assumption that the caller resolves through the vtable. Nothing in
  this tree verifies that assumption, and a single cached function pointer in the engine's
  renderer would make every hook in this module silently inert while the game runs fine.
  If the probe shows DXGI counting up with flat mod counters, that is where to look next.
