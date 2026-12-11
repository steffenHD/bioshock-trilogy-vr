## In VR, the camera works, but the headset picture is **black**

**Not the same as the flat screen above** - there VR showed the game on a panel, just
without stereo. Here the headset shows *nothing* (or one frozen, usually black frame)
while the mod's log looks like a healthy VR startup: session running, first frame
submitted, preset armed.

Look for this in `bioshockvr.log` - it repeats every second and is the whole diagnosis:

```
[reentry] mode=1T drain=900/s forced=900/s build=900/s ... presents=0/s
```

`presents=0/s` while `build` keeps counting means the engine is still rendering but never
presents again, so the headset is fed nothing and keeps the last frame it got. Full
write-up: **`docs/PRESENT_DROUGHT.md`**.

**This is not necessarily the mod's fault, and it is not specific to exclusive
fullscreen** - two field runs, one 4K exclusive and one windowed at 2112x2304, behave
identically, and in the windowed run the `pacetrace.log` shows the present chain dying
*two seconds before* the VR preset armed. Do the attribution test first; it costs one
launch:

1. **Launch flat once.** F10 > untick **"Auto-start VR at launch"** (or set `autoVr=0` in
   `%LOCALAPPDATA%\BioshockVR\vrpreset.ini` with the game closed), then start the game and
   sit in the menu ~15 s.
   - Lane dead flat too -> the game/install is not presenting; the mod is a passenger.
     Suspects: the 2K overlay (`CSERHelper.dll` - it shows up in the log displacing the
     mod's exception filter), renderer settings, or a partial install (verify files).
   - Lane alive flat, dies only once VR arms -> the armed VR path starves it; the
     `[guard]` stage log then says which step restores it.
2. **Leave exclusive fullscreen anyway** (windowed, near-square resolution - see the
   section below, including the restart requirement for BioShock 1). It is the untested
   lane, even though it is not this bug.
3. **Clear stale settings** - close the game, delete `vrpreset.ini`, `hands.ini`,
   `weapons.ini` and `command.txt` from `%LOCALAPPDATA%\BioshockVR\`, relaunch, then press
   **VR PRESET 1** in F10.

From the `fix/bs1-present-drought-black-screen` branch on, the mod names this state itself:
it prints `[guard] PRESENT LANE DID NOT START` (or declares the drought after 15 s), then
unwinds the VR arm at 25 s and releases VR at 40 s, reporting which step restored the
picture.

