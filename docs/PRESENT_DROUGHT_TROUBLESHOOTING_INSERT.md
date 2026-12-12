## In VR the headset is **black** and **F10 does nothing**

**Not the same as the flat screen above.** Here the game may keep running while the headset
shows one frozen, usually black, image and the F10 overlay never appears.

This is a failure of the game's **present** path: the mod draws the headset image and its
own overlay from inside that path, so when the path stops, both stop - and the headset holds
the last frame it got.

Full write-up, including the five hypotheses that turned out to be wrong and the one
measurement that decides the next step: **`docs/PRESENT_DROUGHT.md`**.

Three experiments, each one launch, cheapest first:

1. **Launch FLAT once** and watch whether frames are presented without VR:
   F10 > untick "Auto-start VR at launch" (or `autoVr=0` in
   `%LOCALAPPDATA%\BioshockVR\vrpreset.ini` with the game closed), then
   ```powershell
   Get-Content "$env:LOCALAPPDATA\BioshockVR\pacetrace.log" -Tail 5
   ```
   Tens of presents/s -> flat is fine and the failure is specific to the VR-armed run.
   Still `0` -> the game is not presenting even without VR, and the mod is a passenger;
   see the next two points.
2. **Turn the 2K/CSER overlay off** (in-game overlay setting) and close other
   Present-hooking tools for one launch: RTSS/Afterburner, GeForce Experience/ShadowPlay,
   Discord, OBS game capture, ReShade, Special K, Xbox Game Bar.
3. **Use windowed mode** at a near-square resolution (see the section below). Not because
   it is known to cause this, but because exclusive fullscreen is the untested lane.

From the `fix/bs1-present-drought-black-screen` branch on, the mod names the state itself:
`[guard] PRESENT LANE DID NOT START` (with per-lane counters) or `PRESENT DROUGHT` after
15 s, then unwinds the VR arm at 25 s and releases VR at 40 s, reporting which step
restored the picture. That same build logs a `[present] probe` line with DXGI's own present
count every two seconds - **that line is the one to attach to an issue**, because it
distinguishes "presents happen but the mod does not see them" from "the process is not
presenting at all".

## SteamVR / Steam Link: supported through the bundled shim
