# xrsim-launch.ps1 - launch the game against the SIMULATED OpenXR runtime.
#
# A separate launcher rather than a -Sim switch on launch-game.ps1, because it
# must start the exe DIRECTLY: XR_RUNTIME_JSON is inherited from the parent
# process, and Steam launches the game itself, so going through Steam would mean
# setting the variable machine-wide - exactly what this design avoids. The
# guards are shared by CALLING launch-game.ps1 -PreflightOnly, so the two
# launchers cannot drift apart.
#
# The single most valuable check here is the runtime-name assertion. If
# XR_RUNTIME_JSON silently fails to take (an elevated shell, a bad manifest
# path, a 64-bit dll), the loader falls through to VDXR, nothing renders, and
# every later result is measured against the wrong runtime while the transcript
# claims otherwise. This throws instead.
#
# BVR_VR_START_DELAY=0: the mod holds the XR session back for 30 s by default
# (core/vr/vr_start_gate.h - a shipped feature for real play). A harness must not
# sit through it, so this launcher disables the delay explicitly. That keeps the
# shipped default testable AS a default: nothing here changes the mod, it just
# says what it wants.
#
# FOREGROUNDING IS LOAD-BEARING, not politeness (2026-12-11, twice). A game
# window that is not visible stops calling Present - DXGI reports the surface
# occluded and the engine skips the call - and with Present everything hangs off
# it: the mod's FRAME LOOP, xrPollEvent, the F10 overlay, and the delayed-VR
# start gate. Two runs were lost to this and both looked like mod bugs:
#   run A: the log stopped one line AFTER 'session created'; the session then
#          sat in IDLE forever because nothing ever called xrPollEvent.
#   run B: no F10 menu and no VR at all, because the present detour never ran -
#          F10 lives in that detour, three lines below the VR call.
#
# SetForegroundWindow alone is NOT enough: Windows refuses it for a window whose
# process does not own the foreground (the foreground lock), and the refusal is
# SILENT - which is how a launcher reports success and delivers an occluded
# window. So: attach to the foreground thread's input queue first, then raise,
# then VERIFY with GetForegroundWindow and say so out loud if it did not take.
# A launcher that cannot report its own failure is the bug this file keeps
# re-learning.
#
# THE WIN32 HELPER'S TYPE NAME IS VERSIONED ON PURPOSE (BvrSimWinX2, not
# BvrXrSimWin). Add-Type cannot redefine an existing type, and with
# $ErrorActionPreference='Stop' its TYPE_ALREADY_EXISTS error ends the script
# outright - which is how the first version of this fix failed: a second run in
# the same PowerShell session died before launching anything. Guarding with a
# PSTypeName test alone would be WORSE than the crash, because the session would
# silently keep using the OLD class (no ForceForeground) and the script would
# then report a raise it never performed. A new suffix per revision keeps a
# stale cached definition from ever shadowing the current one.
#
# Usage:
#   $g = .\tools\xrsim-launch.ps1 -Game bs1
#   .\tools\xrsim-launch.ps1 -Game bs1 -AllowStale -WaitSeconds 120
[CmdletBinding()]
param(
    [ValidateSet("bs1", "bs2", "bsi")][string]$Game = "bs1",
    [string]$GamePath = "",
    [switch]$Release,
    [switch]$Force,
    [switch]$AllowStale,
    [switch]$NoInstall,
    [switch]$NoWaitSession,
    [int]$WaitSeconds = 90,
    [string]$Dir = "$env:LOCALAPPDATA\BioshockVR\xrsim",
    [string[]]$ExtraArgs = @()
)

$ErrorActionPreference = 'Stop'

$repo   = Split-Path -Parent $PSScriptRoot
$config = if ($Release) { "RelWithDebInfo" } else { "Debug" }
$proc   = switch ($Game) { "bs2" { "Bioshock2HD" } "bsi" { "BioShockInfinite" }
                           default { "BioshockHD" } }
$exeName = "$proc.exe"
$modLog = switch ($Game) { "bs2" { "$env:LOCALAPPDATA\BioshockVR\bs2\bioshockvr.log" }
                           "bsi" { "$env:LOCALAPPDATA\BioshockVR\bsi\bioshockvr.log" }
                           default { "$env:LOCALAPPDATA\BioshockVR\bioshockvr.log" } }

if (-not $GamePath) {
    $GamePath = switch ($Game) {
        "bs2" { "D:\SteamLibrary\steamapps\common\BioShock 2 Remastered\Build\Final" }
        "bsi" { "D:\SteamLibrary\steamapps\common\BioShock Infinite\Binaries\Win32" }
        default { "K:\SteamLibrary\steamapps\common\BioShock Remastered\Build\Final" }
    }
}
$exe = Join-Path $GamePath $exeName
if (-not (Test-Path $exe)) { throw "game exe not found: $exe" }

# --- guard 0: elevation ------------------------------------------------------
# The loader reads XR_RUNTIME_JSON through a SECURE env path that returns
# nothing for a high-integrity process. From an elevated shell the sim is
# silently ignored and the game runs on the real runtime.
$id = [Security.Principal.WindowsIdentity]::GetCurrent()
if ((New-Object Security.Principal.WindowsPrincipal($id)).IsInRole(
        [Security.Principal.WindowsBuiltInRole]::Administrator)) {
    throw "REFUSING: this shell is elevated. The OpenXR loader ignores " +
          "XR_RUNTIME_JSON in a high-integrity process, so the game would " +
          "silently run on the real runtime. Use a normal PowerShell window."
}

# --- guards 1 and 2: shared with the normal launcher -------------------------
& (Join-Path $PSScriptRoot "launch-game.ps1") -Game $Game -PreflightOnly -Force:$Force | Out-Null

# --- guard 3: the installed mod is older than what you just built -------------
$builtDll = Join-Path $repo "build\src\$config\bioshockvr.dll"
$instDll  = Join-Path $GamePath "bioshockvr.dll"
if (-not $AllowStale -and (Test-Path $builtDll) -and (Test-Path $instDll)) {
    if ((Get-Item $instDll).LastWriteTimeUtc -lt (Get-Item $builtDll).LastWriteTimeUtc) {
        throw "the INSTALLED bioshockvr.dll is older than your build - run " +
              ".\tools\install.ps1 -Release -Game $Game -GamePath '$GamePath' " +
              "(or pass -AllowStale)."
    }
}

if (-not $NoInstall) {
    & (Join-Path $PSScriptRoot "xrsim-install.ps1") -Release:$Release -Dir $Dir | Out-Null
}
$manifest = Join-Path $Dir "bvr_xrsim32.json"
if (-not (Test-Path $manifest)) { throw "no manifest at $manifest - run xrsim-install.ps1." }

# --- the Win32 helper (see the header on why the name is versioned) ----------
if (-not ([System.Management.Automation.PSTypeName]'BvrSimWinX2').Type) {
    Add-Type -ErrorAction Stop @'
using System;
using System.Runtime.InteropServices;
public static class BvrSimWinX2 {
  [DllImport("user32.dll")] public static extern IntPtr FindWindow(string cls, string title);
  [DllImport("user32.dll")] public static extern IntPtr FindWindowEx(IntPtr parent, IntPtr after, string cls, string title);
  [DllImport("user32.dll")] public static extern IntPtr SendMessage(IntPtr h, uint m, IntPtr w, IntPtr l);
  [DllImport("user32.dll")] public static extern bool SetForegroundWindow(IntPtr h);
  [DllImport("user32.dll")] public static extern bool ShowWindow(IntPtr h, int cmd);
  [DllImport("user32.dll")] public static extern bool BringWindowToTop(IntPtr h);
  [DllImport("user32.dll")] public static extern IntPtr GetForegroundWindow();
  [DllImport("user32.dll")] public static extern uint GetWindowThreadProcessId(IntPtr h, out uint pid);
  [DllImport("user32.dll")] public static extern bool AttachThreadInput(uint a, uint b, bool attach);
  [DllImport("user32.dll")] public static extern bool IsIconic(IntPtr h);
  [DllImport("kernel32.dll")] public static extern uint GetCurrentThreadId();

  // Windows refuses a plain SetForegroundWindow when the caller does not own the
  // foreground, and refuses it SILENTLY. Joining the foreground thread's input
  // queue makes this process a legitimate owner for the duration of the call.
  public static bool ForceForeground(IntPtr hwnd) {
    if (hwnd == IntPtr.Zero) return false;
    ShowWindow(hwnd, 9);                       // SW_RESTORE (also un-minimizes)
    if (IsIconic(hwnd)) ShowWindow(hwnd, 3);   // SW_MAXIMIZE fallback
    IntPtr fg = GetForegroundWindow();
    if (fg == hwnd) return true;
    uint fgPid, self = GetCurrentThreadId(), fgThread = 0;
    bool attached = false;
    if (fg != IntPtr.Zero) {
      fgThread = GetWindowThreadProcessId(fg, out fgPid);
      if (fgThread != 0 && fgThread != self) attached = AttachThreadInput(self, fgThread, true);
    }
    BringWindowToTop(hwnd);
    bool ok = SetForegroundWindow(hwnd);
    if (attached) AttachThreadInput(self, fgThread, false);
    return ok && GetForegroundWindow() == hwnd;
  }
  public static bool IsForeground(IntPtr hwnd) { return hwnd != IntPtr.Zero && GetForegroundWindow() == hwnd; }
}
'@
}

# --- launch ------------------------------------------------------------------
$logBefore = if (Test-Path $modLog) { (Get-Item $modLog).LastWriteTimeUtc } else { [datetime]::MinValue }

$savedRuntime = $env:XR_RUNTIME_JSON
$savedDir     = $env:BVR_XRSIM_DIR
$savedDelay   = $env:BVR_VR_START_DELAY
try {
    $env:XR_RUNTIME_JSON = $manifest
    $env:BVR_XRSIM_DIR   = $Dir
    # Sim runs want VR up front - never the shipped start delay.
    $env:BVR_VR_START_DELAY = "0"
    Write-Host "launching $exeName directly with XR_RUNTIME_JSON -> the simulator (VR start delay 0)"
    # -ArgumentList rejects an empty collection, so only pass it when there is
    # something to pass.
    $p = if ($ExtraArgs -and $ExtraArgs.Count -gt 0) {
        Start-Process -FilePath $exe -WorkingDirectory $GamePath -ArgumentList $ExtraArgs -PassThru
    } else {
        Start-Process -FilePath $exe -WorkingDirectory $GamePath -PassThru
    }
} finally {
    # Restore immediately, so nothing else this shell runs inherits the sim.
    $env:XR_RUNTIME_JSON = $savedRuntime
    $env:BVR_XRSIM_DIR   = $savedDir
    $env:BVR_VR_START_DELAY = $savedDelay
}

# --- raise the game window, and CHECK that it took ---------------------------
# Without this the window sits behind this console, the engine stops Presenting,
# and then NOTHING in the mod runs - no VR, no F10, no xrPollEvent. See the
# header note; this is not cosmetic.
$gameHwnd = [IntPtr]::Zero
for ($i = 0; $i -lt 40; $i++) {
    Start-Sleep -Milliseconds 250
    $gp = Get-Process -Id $p.Id -ErrorAction SilentlyContinue
    if (-not $gp) { break }
    if ($gp.MainWindowHandle -ne [IntPtr]::Zero) { $gameHwnd = $gp.MainWindowHandle; break }
}
if ($gameHwnd -eq [IntPtr]::Zero) {
    throw "the game never created a window - it may have failed to start. Check the log: $modLog"
}
$ok = [BvrSimWinX2]::ForceForeground($gameHwnd)
if ($ok) {
    Write-Host "game window is FOREGROUND - it will keep presenting (this is what makes VR run)"
} else {
    Write-Warning ("could not raise the game window (another window owns the foreground). " +
                   "The game will STOP PRESENTING while it is hidden, and then no VR and no " +
                   "F10 can happen - it is the engine's Present call that drives all of it. " +
                   "CLICK ONCE INTO THE GAME WINDOW and carry on.")
}

Start-Sleep -Seconds 2
if ($p.HasExited) {
    throw "the game exited within 5 s of a direct launch (exit $($p.ExitCode)). " +
          "Is the Steam client running? Start Steam, but do NOT launch the game from it."
}

if ($NoWaitSession) {
    return [pscustomobject]@{ Pid = $p.Id; Game = $Game; Exe = $exe; Log = $modLog; Dir = $Dir }
}

# --- wait for the mod to report a live session -------------------------------
# The revert-Options 'Message' dialog blocks the game before it ever presents, so
# a launcher that only waits will time out with a misleading "no session came up".
# Dismiss it here, the same way boot.ps1 does, rather than making every caller
# remember to. The dialog is a Remastered (BS1/BS2) prompt only - Infinite has no
# such dialog, so the probe is skipped there (its real launch hazard is the
# UNATTENDED attract-mode hang, which no dialog probe can fix - keep a driver at
# the menu).
$runtimeName = $null
$sessionUp   = $false
$lostForeground = $false
for ($i = 0; $i -lt $WaitSeconds; $i++) {
    $dlg = if ($Game -ne "bsi") { [BvrSimWinX2]::FindWindow("#32770", "Message") }
           else { [IntPtr]::Zero }
    if ($dlg -ne [IntPtr]::Zero) {
        $no = [BvrSimWinX2]::FindWindowEx($dlg, [IntPtr]::Zero, "Button", "&No")
        if ($no -ne [IntPtr]::Zero) {
            [BvrSimWinX2]::SendMessage($no, 0x00F5, [IntPtr]::Zero, [IntPtr]::Zero) | Out-Null
            Write-Host "dismissed the revert-Options dialog with No"
        }
    }
    # Keep the window on top for the whole wait: losing it is how this loop's
    # own premise ("the mod will present") quietly becomes false.
    if (-not [BvrSimWinX2]::IsForeground($gameHwnd)) {
        if (-not $lostForeground) {
            $lostForeground = $true
            Write-Host "the game window lost the foreground - re-raising it (a hidden window stops presenting)"
        }
        [BvrSimWinX2]::ForceForeground($gameHwnd) | Out-Null
    }
    if (Test-Path $modLog) {
        $lines = Get-Content $modLog -ErrorAction SilentlyContinue
        foreach ($l in $lines) {
            if ($l -match "xr: instance created on runtime '([^']+)'") { $runtimeName = $Matches[1] }
            if ($l -match "xr: session running") { $sessionUp = $true }
        }
        if ($runtimeName -and $runtimeName -ne "bvr-xrsim") {
            throw "the simulator was NOT picked up - the mod is on runtime " +
                  "'$runtimeName'. XR_RUNTIME_JSON did not take: elevated shell, " +
                  "a bad manifest path, or a 64-bit dll. Every measurement from " +
                  "here would be against the wrong runtime."
        }
        if ($sessionUp) { break }
    }
    Start-Sleep -Seconds 1
}

if (-not $runtimeName) { throw "the mod never logged an XR instance within $WaitSeconds s (log: $modLog)." }
if (-not $sessionUp) {
    # The two causes are distinguishable from the LOG, so say which one it is
    # instead of handing back a generic timeout.
    $tail = @()
    if (Test-Path $modLog) { $tail = Get-Content $modLog -Tail 12 -ErrorAction SilentlyContinue }
    $lastState = ($tail | Where-Object { $_ -match 'xr: session state (\w+)' } |
                  Select-Object -Last 1)
    $presenting = ($tail | Where-Object { $_ -match 'camera: .*calls/s' }).Count -gt 0
    if ($lastState -match 'IDLE') {
        throw ("runtime '$runtimeName' loaded and a session exists, but it never left IDLE. " +
               "IDLE -> READY is advanced ONLY inside xrPollEvent, so the present detour is not " +
               "running - which means the game stopped presenting. Raise the game window (click " +
               "into it) and re-run. This is not a VR-mod fault: the engine's Present call is what " +
               "drives every VR entry point. Log: $modLog")
    }
    if (-not $presenting) {
        throw ("no session and NO camera lines in the log tail - the engine is not presenting at " +
               "all. Either the game is occluded (raise the window) or it is stuck in a load. " +
               "Log: $modLog")
    }
    throw "runtime '$runtimeName' loaded, the game is presenting, but no session came up within $WaitSeconds s. Log: $modLog"
}

# --- confirm frames are actually advancing -----------------------------------
$statePath = Join-Path $Dir "state.json"
function Read-State {
    for ($k = 0; $k -lt 5; $k++) {
        try { return Get-Content $statePath -Raw -ErrorAction Stop | ConvertFrom-Json } catch { Start-Sleep -Milliseconds 120 }
    }
    throw "could not read $statePath"
}
$s1 = Read-State
Start-Sleep -Seconds 1
$s2 = Read-State
if ($s2.frame -le $s1.frame) {
    throw "the simulator is loaded but produced no frames in 1 s (frame stuck at $($s1.frame))."
}

Write-Host "runtime '$runtimeName', session $($s2.sessionState), frame $($s2.frame) (+$($s2.frame - $s1.frame)/s)"

[pscustomobject]@{
    Pid          = $p.Id
    Game         = $Game
    Exe          = $exe
    Log          = $modLog
    Dir          = $Dir
    Runtime      = $runtimeName
    SessionState = $s2.sessionState
    Frame        = $s2.frame
}
