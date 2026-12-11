# Present drought - "VR starts, the headset is black"

Diagnosis page for one specific failure, written from **two** real field logs on the same
machine (BioShock 1 Remastered, v0.8.3, Quest 3 over Virtual Desktop/VDXR). It is **not**
the "no OpenXR runtime" case and **not** the "flat floating screen" case - in both of
those the log says so plainly. Here the mod's log says nothing, which is why it took two
runs to name it.

## The two runs

| | log 1 | log 2 (this branch, first build) |
|---|---|---|
| resolution | 3840x2160 | 2112x2304 (the recommended near-square value) |
| lane | **exclusive fullscreen** (`windowed=0`) | **windowed** (`windowed=1`) |
| present chain | dies after the first frame | dies after the first frame |

Same symptom, same numbers, different lane. **Exclusive fullscreen is NOT the
discriminator** - that hypothesis is dead, and the first draft of this document was wrong
to lead with it.

## The decisive evidence is in `pacetrace.log`

```
[23:17:30.364] TRACE ... | presents/s 1 |     <- the one frame that ever went out
[23:17:31.364] TRACE ... | presents/s 0 |
[23:17:32.365] TRACE ... | presents/s 0 |
[23:17:33.193] [b1r] VR PRESET 1: arming the full VR configuration   <- bioshockvr.log
[23:17:33.300] TRACE ... | presents/s 0 |
...                       | presents/s 0 |     <- and never again
```

**The present lane was already dead two seconds before `VR PRESET 1` armed anything.**
The mod is not the cause of the stop; the mod is a passenger that keeps driving at
~900 builds/s into a road that no longer exists.

The `2112x2304` line matters too: that is the resolution the docs *recommend*. So neither
of the two "configuration" explanations in `TROUBLESHOOTING.md` (windowed, near-square)
is the answer here.

## What the mod does on top of the dead lane

```
[reentry] mode=1T drain=900/s flush=0/s forced=900/s build=900/s submit=900/s
          (nested=29000) 2nd=0/s presents=0/s calcview in=905 out=914/s guardskips=0
```

| field | value | meaning |
|---|---|---|
| `build` / `forced` / `drain` | ~900/s | one game thread, building and force-flushing inline |
| `presents` | **0/s** | no `IDXGISwapChain::Present` at all |
| `2nd` | 0/s | right-eye build refused - correctly: the no-present stall guard (`presentDelta == 0`) |
| `submit` == `build` | 900/s | every frame is submitted into the ring and consumed by the inline drain; it just never reaches Present |
| `guardskips` | 0 | nothing was skipped by the empty-slot guard |

The headset gets exactly one frame, submitted at 23:17:29.494 - the pre-load, black
screen - and holds it. **That is the entire symptom.**

## Why nothing in the tree noticed

1. **The BS1 reentry watchdog** (`WatchdogMain`, `src/game/bioshock1r/scenedraw.cpp`)
   fires only when builds AND presents are frozen. Builds were the fastest thing in the
   process, so it never fired.
2. **The XR stall watchdog** reports a *stuck present thread*. Here no present thread was
   running at all.
3. **The 1 Hz trace** printed `presents/s 0` accurately - into a file read only after
   the fact.

The missing instrument was the cheap one: *does the present counter ever leave zero?*

## What this branch changes

All fail-soft, all additive; nothing gates a working path.

1. **A lane check** at first Present + 8 s (`[guard] PRESENT LANE DID NOT START`): if the
   game has presented at most once, one line states it, with foreground/windowed/session
   state and the flat A/B that attributes it (below). If the lane is healthy it says so
   once and gets out of the way.
2. **A present-drought guard** for the case where the lane starts and then starves:
   - **15 s** - declare it, with the numbers and the session state.
   - **25 s** - unwind the VR arm (`vrstereo off` = 1t + doubling + camera mode). Log 2
     measured that dropping the **camera mode alone** recovers nothing: at 23:17:54 the
     guard dropped it and presents stayed at zero for the next 30 s. `vrstereo off` in
     BS1 is two atomic stores plus logging, so it is safe off the game thread; the hook
     install/remove lane is never touched.
   - **40 s** - release VR; the game is left flat rather than in a black headset.
   - On recovery, **which stage** was responsible is logged.
3. **`windowed=0` is still called out** at the first Present - not because it causes this
   failure (log 2 disproves that), but because it is the untested lane and the cost of
   saying so is one line.

## The measurement that actually attributes this

Run the game **flat** once and watch the same counter:

- F10 > untick **"Auto-start VR at launch"** and save, **or** set `autoVr=0` in
  `%LOCALAPPDATA%\BioshockVR\vrpreset.ini` (game closed).
- Launch, sit in the main menu ~15 s, then check the log.

```
# if the lane is dead flat too -> the game/install does not present at all.
#   The mod is not involved. Suspects, in order:
#     - the 2K overlay: this log shows CSERHelper.dll displacing the mod's
#       exception filter ('crash: our exception filter had been displaced by
#       CSERHelper.dll'), i.e. it injects into the process and hooks rendering
#     - the game's own renderer settings (vsync / refresh / fullscreen state)
#     - a broken/partial install of the game itself (verify files in Steam)
# if the lane is alive flat and only dies once VR arms -> the armed VR path
#   (1t + doubling) starves it, and the guard's stage log is the evidence.
```

That single A/B splits the remaining search space in one launch, which is why the guard
prints the remedy referencing it rather than guessing.

## Two more facts from log 2 worth keeping

- **`pacetrace` was attached to the WRONG process for the first 80 s** (22:21:57 → 22:22:59,
  then 23:13:00 → 23:13:46, then the real run from 23:17:30). The first two blocks are a
  previous process; only the third belongs to this run. Same for the run in log 1. When
  reading a trace, match its start time against `bioshockvr.log`'s `starting` line.
- **The mode line says `MT`-free `1T`, yet `submit/s` equals `build/s` and `nested`
  reaches ~29 000.** So the inline drain consumes every submitted frame; nothing queues
  up. The pipeline is healthy up to the last step before Present - which is exactly why
  this needs a *lane* check and not another pipeline check.

## For maintainers: the open question

Why does this engine stop calling `Present` on this machine in both lanes, minutes into a
session, while the game thread happily runs 900 builds/s? Pointers already in the tree:

- `docs/bioshock1/ENGINE_NOTES.md` - "the render flush point" and the seven inlined
  consumers of the flush decision; the forced-inline branch writes the render manager
  directly (`kMgrThreadedFlagOffset`, `kMgrFlushSeenOffset`).
- The watchdog thread dump in log 1 shows the **present/first thread parked in
  `ntdll`** (`ntdll.dll+0x7937C`) with the game thread alive; log 1's second dump shows a
  thread inside **`bink2w32.dll`** (the Bink video path). Worth reading the full stacks -
  a `WaitForSingleObject(INFINITE)` on the present side with the game thread running is
  the same shape as the BS2 wedge documented in `docs/bioshock2/FREEZE_HANDOFF.md`, only
  at a different site.
- `2nd=0/s` is *correct* behaviour once presents stop. Do not "fix" the stall guard.

The next useful artifact is the guard's stage outcome plus the flat A/B result: that pair
tells us whether to look at the engine's present path or at our own armed path.
