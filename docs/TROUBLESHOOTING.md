## In VR the headset is **black** and **F10 does nothing**

**Not the same as the flat screen above.** Here the game may well be **running fine on your
monitor** (mine was fully playable) while the headset shows one frozen, usually black,
image and the F10 overlay never appears.

That combination - game playable on the desktop, headset frozen, F10 dead - is almost
always **another program stealing the game's Present call**, not a broken mod and not a
broken engine. The meaning: the mod is no longer told that frames happen, so it cannot
copy one into the headset (black) and cannot draw its own overlay (dead F10).

The 2K/CSER overlay is the known offender in BioShock 1, and the log names it. Every run
with this symptom prints, at the exact millisecond of the first frame:

```
crash: our exception filter had been displaced by ... [CSERHelper.dll+0x12571]
```

Full write-up, including why both earlier explanations were wrong:
**`docs/PRESENT_DROUGHT.md`**.

What to do, cheapest first:

1. **Turn the in-game 2K overlay off and relaunch.** Settings > the overlay option in the
   game itself. No new mod build needed to test this.
2. **Close every other Present-hooking tool for one launch:** RTSS / MSI Afterburner,
   GeForce Experience / ShadowPlay, Discord, OBS game capture, ReShade, Special K, Xbox
   Game Bar. Then check whether the counter counts up again:
   ```powershell
   Get-Content "$env:LOCALAPPDATA\BioshockVR\pacetrace.log" -Tail 5
   ```
   `presents/s` in the tens instead of `0` means one of them was it.
3. **Exclusive fullscreen is not the cause** of this one (a windowed 2112x2304 run behaves
   identically), but windowed + near-square is still the tested lane - see the section
   below.
4. **Clear stale settings once:** close the game, delete `vrpreset.ini`, `hands.ini`,
   `weapons.ini` and `command.txt` from `%LOCALAPPDATA%\BioshockVR\`, relaunch.

From the `fix/bs1-present-drought-black-screen` branch on, the mod detects this itself: it
prints `[present] the present lane was RE-ROUTED ... [<module>.dll]` with the offending
module's name, re-asserts its hook on top of it (chaining it, not bypassing it), and logs
`present lane RECLAIMED` when presents flow again. If it cannot recover the lane, it says
so once in plain words instead of leaving you with a black headset.

## SteamVR / Steam Link: supported through the bundled shim
