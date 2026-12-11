## In VR, camera works, but the headset picture is **black**

**Not the same as the flat screen above** - there VR showed the game on a panel, just
without stereo. Here the headset shows *nothing* (or one frozen, usually black frame)
while the mod's log looks like a healthy VR startup: session running, first frame
submitted, preset armed.

Look for this line in `bioshockvr.log` - it repeats every second and is the whole
diagnosis:

```
[reentry] mode=1T drain=850/s forced=850/s build=850/s ... presents=0/s
```

`presents=0/s` while `build` keeps counting means the engine is still rendering but
never presents again, so the headset is fed nothing and keeps the last frame it got.
Full write-up and the current fix: **`docs/PRESENT_DROUGHT.md`**.

What to do (v0.8.3 and every earlier build):

1. **Leave exclusive fullscreen.** The reported runs were 4K exclusive fullscreen
   (`windowed=0` on the `first Present:` line). Run **windowed** at a **near-square**
   resolution - see the resolution section below, including the restart requirement
   for BioShock 1.
2. **Clear stale settings** - close the game, delete `vrpreset.ini`, `hands.ini`,
   `weapons.ini` and `command.txt` from `%LOCALAPPDATA%\BioshockVR\`, relaunch, then
   press **VR PRESET 1** in F10.
3. **Re-select the OpenXR runtime once** (Virtual Desktop: Streaming > OpenXR runtime,
   switch away from VDXR and back), relaunch.

From this branch on, the mod no longer leaves you staring at a black headset silently:
it prints `!!! EXCLUSIVE FULLSCREEN lane (windowed=0)` at the first Present and a
`[guard]` block that names the drought, then falls back to the mono quad and finally
to flat, reporting which step restored the picture.

## SteamVR / Steam Link: supported through the bundled shim

SteamVR's release channel