# Present drought - "VR starts, the headset is black"

This is the diagnosis page for one specific failure, written from a real field log
(BioShock 1 Remastered, v0.8.3, Quest 3 over Virtual Desktop/VDXR). It is **not** the
"no OpenXR runtime" case and **not** the "flat floating screen" case - in both of
those the log says so plainly. In this one the log says nothing at all, which is why
it took a full read of two log files to name it.

## What the log looks like

The run reaches VR normally:

```
xr: instance created on runtime 'VirtualDesktopXR' 1.1.0
xr: session running - game is now paced by the headset
xr: first frame submitted to the headset (3840x2160 quad)
[b1r] VR PRESET 1: arming the full VR configuration
[reentry] VRSTEREO READY (1t=1 stereo=1; sticky across loads; 'vrstereo off' reverses)
```

...and then the game **stops presenting, permanently, while the engine keeps
rendering faster than ever**:

```
[reentry] mode=1T drain=850/s flush=0/s forced=850/s build=850/s submit=850/s
          (nested=2246) 2nd=0/s presents=0/s calcview in=835 out=844/s
          call1=775us ... guardskips=0
```

Read that line carefully - it is the whole diagnosis:

| field | value | meaning |
|---|---|---|
| `build` / `forced` / `drain` | 830-890/s | the game thread is alive and building frames furiously |
| `presents` | **0/s** | not one `IDXGISwapChain::Present` in that second |
| `2nd` | 0/s | the second (right-eye) build never runs |
| `nested` | climbing (2246, 3080, 3962 ...) | submits are nested inside builds, so frames ARE being submitted into the ring |
| `submit` | 850/s | ...and each one is being consumed inline by the forced 1t drain |

At the same time the XR side keeps its own house in order:

```
pacetrace.log: TRACE READY/never detached=0 fg=1 | presents/s 0 submitted/s 0
```

and the swapchain never resizes again after the one that happens during boot
(`ResizeBuffers: 3840x2160 format 28 -> hr=0x00000000`). The headset therefore holds
the **single frame submitted at 22:23:09** - which was the pre-load, black screen -
forever. That is the entire user-visible symptom: **VR is running, the picture is
black.**

Note what is *not* in the log: no crash, no exception, no `POISONED`, no
`guardskips`, no watchdog line from the reentry module. The BS1 reentry watchdog
requires builds **and** presents to be frozen, and here builds were the fastest
thing in the process - so the one instrument that exists to catch a stall could
not see this one.

## Why the mod did not notice

Three instruments, three blind spots:

1. **The reentry watchdog** (`src/game/bioshock1r/scenedraw.cpp`, `WatchdogMain`) fires
   on `builds != lastBuilds || presents != lastPresents` staying unchanged with the
   game thread inside a hooked call. Builds never stopped, so it never fired.
2. **The XR stall watchdog** reports when the *present thread* is stuck. There was no
   present thread doing anything - it had stopped being called at all.
3. **The 1 Hz pace trace** correctly printed `presents/s 0` - to a file nobody reads
   until after the fact.

## What this branch changes

All fail-soft, all additive, nothing that gates a working path
(`src/core/vr/present_guard.*`, `src/core/hooks/d3d11_hook.cpp`):

1. **The first-Present line tells the truth about the lane.** A `windowed=0` swapchain
   now prints an explicit `!!! EXCLUSIVE FULLSCREEN lane (windowed=0)` warning. In the
   field log that run was 3840x2160 **exclusive fullscreen** - the lane the docs have
   called untested all along (`docs/TROUBLESHOOTING.md`, "Resolution and windowed
   mode").
2. **A present-drought guard** (`[guard]` lines) arms from the first Present. It
   reacts to exactly one measurable fact: *a live XR session, foreground, zero
   presents*. Stages, modelled on BS2's sidestep lane:
   - **15 s** - name the state, with the numbers, the armed lane and the remedy.
   - **25 s** - drop the head-driven camera (mono quad) so the engine's own present
     lane can recover.
   - **40 s** - release VR entirely; the game falls back to flat and keeps running.
   - When presents resume it logs **which stage** was responsible - that is the answer
     to "what is actually broken on this machine".
3. Nothing about the working path changes: no session, no drought, no `[guard]` lines
   beyond the single "watchdog started" line.

Log signatures of the fix in action:

```
[guard] present-drought watchdog started (windowed=0; diagnose 15s, mono quad 25s, release 40s)
[guard] PRESENT DROUGHT: a live VR session has received no game frame for 15003 ms ...
[guard] presents RESUMED (1987 total) after 15003 ms - drought cleared at stage 1
```

If the episode instead reads `cleared at stage 3 (VR was released ...)`, the mod has
saved the session from a hang it could not fix, and the underlying cause is still on
the machine - collect both logs and open an issue.

## What to do if you are looking at this NOW (v0.8.3 or earlier)

You do not need this branch to play. The lane is the problem, not the code:

1. **Leave exclusive fullscreen.** Run the game **windowed** at a **near-square**
   resolution (e.g. 2112x2304 / 2704x2704 - not 16:9, not 4K). BioShock 1 reads its
   resolution only at startup: change it with the F10 picker or `Bioshock.ini`
   (`[WinDrv.WindowsClient]`, `StartupFullscreen=False`), then restart the game.
   Answer **No** to the "revert options" prompt at boot.
2. **Clear stale mod settings** if the above does not stick: close the game, delete
   `vrpreset.ini`, `hands.ini`, `weapons.ini` and `command.txt` from
   `%LOCALAPPDATA%\BioshockVR\`, relaunch, then press **VR PRESET 1** in F10.
3. **Re-select the runtime once** if VDXR is involved: Virtual Desktop > Streaming >
   OpenXR runtime, set it to something else, apply, set it back to **VDXR** (this
   rewrites the 32-bit key too), relaunch.

If it still goes black after all three, the drought guard's stage log is exactly what
the issue needs - attach `bioshockvr.log`, `bioshockvr.prev.log` and `pacetrace.log`.

## For maintainers: what is still unknown

The guard *contains* the failure; it does not yet explain why this engine stops
calling Present under a 4K exclusive-fullscreen swapchain once the renderer is forced
in line (`1t`) with stereo doubling armed. Pointers that are already in the tree:

- `docs/bioshock1/ENGINE_NOTES.md` - the flush-point decision chain and its seven
  inlined consumers; the `1t` hook forces the inline branch by writing the render
  manager directly (`kMgrThreadedFlagOffset`, `kMgrFlushSeenOffset`), while the
  engine's own mode stamp never runs.
- The last two `[reentry]` beats before the drought begins are identical to the ones
  after it (same tid, same caller RVAs) - so the game thread is not switched lanes
  mid-run; it simply never reaches a Present again.
- `submit=850/s` with `2nd=0/s` is the un-doubled shape: the second build is being
  skipped by a stall guard (`presentDelta == 0`), which is correct behaviour and also
  the reason stereo never engages once presents stop.

The next useful measurement is the guard's own stage outcome per lane (windowed vs
exclusive) - that is what the `[guard]` lines are for.
