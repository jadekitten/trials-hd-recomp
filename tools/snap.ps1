# Runs Trials.exe with a window and drives it with a list of steps, then closes it.
#   powershell -File tools/snap.ps1 <log name> <step> [<step> ...]
# Steps: wait:<seconds>   snap:<png path (scaled to 960x540)>   rect   key:<virtual key, hex or decimal>[:<hold ms>]   down:<hex vk>   up:<hex vk>
# Example: tools/snap.ps1 run.log wait:15 snap:menu.png key:0x0D wait:3 snap:next.png
param([string]$Log, [Parameter(ValueFromRemainingArguments = $true)][string[]]$Steps)
Add-Type -AssemblyName System.Drawing
Add-Type @'
using System; using System.Runtime.InteropServices;
public static class SnapWin {
  [DllImport("user32.dll")] public static extern bool PostMessage(IntPtr h, uint m, IntPtr w, IntPtr l);
  [DllImport("user32.dll")] public static extern bool PrintWindow(IntPtr h, IntPtr dc, uint f);
  [DllImport("user32.dll")] public static extern bool GetClientRect(IntPtr h, out RECT r);
  [DllImport("user32.dll")] public static extern bool GetWindowRect(IntPtr h, out RECT r);
  [DllImport("user32.dll")] public static extern uint GetDpiForWindow(IntPtr h);
  [DllImport("user32.dll")] public static extern bool SetProcessDPIAware();
  public struct RECT { public int L, T, R, B; }
}
'@
[void][SnapWin]::SetProcessDPIAware()   # real pixel sizes for the rect step
$root = Split-Path -Parent $PSScriptRoot
# SNAP_EXE_DIR runs a copy of Trials.exe from another folder (with its own userdata).
$exeDir = if ($env:SNAP_EXE_DIR) { $env:SNAP_EXE_DIR } else { "$root\build" }
$p = Start-Process -FilePath "$exeDir\Trials.exe" -ArgumentList "`"$root\game`"" -WorkingDirectory $exeDir -PassThru -RedirectStandardError "$root\work\$Log"
Start-Sleep -Milliseconds 500
foreach ($step in $Steps) {
  $p.Refresh()
  if ($p.HasExited) { "exited early: $($p.ExitCode)"; break }
  $h = $p.MainWindowHandle
  $parts = $step.Split(':', 3)
  switch ($parts[0]) {
    'wait' { Start-Sleep -Milliseconds ([int]([double]$parts[1] * 1000)) }
    'snap' {
      $file = $step.Substring(5)
      $r = New-Object SnapWin+RECT; [void][SnapWin]::GetClientRect($h, [ref]$r)
      $bmp = New-Object System.Drawing.Bitmap ($r.R), ($r.B)
      $g = [System.Drawing.Graphics]::FromImage($bmp); $dc = $g.GetHdc()
      [void][SnapWin]::PrintWindow($h, $dc, 3); $g.ReleaseHdc($dc)
      (New-Object System.Drawing.Bitmap $bmp, 960, 540).Save($file)
      "saved $file"
    }
    # rect: print the window's client size and screen rectangle (physical pixels).
    'rect' {
      $c = New-Object SnapWin+RECT; [void][SnapWin]::GetClientRect($h, [ref]$c)
      $w = New-Object SnapWin+RECT; [void][SnapWin]::GetWindowRect($h, [ref]$w)
      "rect: client $($c.R)x$($c.B), window $($w.L),$($w.T) to $($w.R),$($w.B), dpi $([SnapWin]::GetDpiForWindow($h))"
    }
    # down:<vk> / up:<vk> press or release a key without waiting, to hold several at once.
    'down' { [void][SnapWin]::PostMessage($h, 0x100, [IntPtr]([Convert]::ToInt32($parts[1], 16)), [IntPtr]1) }
    'up' { [void][SnapWin]::PostMessage($h, 0x101, [IntPtr]([Convert]::ToInt32($parts[1], 16)), [IntPtr]0xC0000001) }
    'key' {
      $vk = [Convert]::ToInt32($parts[1], $(if ($parts[1].StartsWith('0x')) { 16 } else { 10 }))
      $hold = if ($parts.Count -gt 2) { [int]$parts[2] } else { 150 }
      [void][SnapWin]::PostMessage($h, 0x100, [IntPtr]$vk, [IntPtr]1)
      Start-Sleep -Milliseconds $hold
      [void][SnapWin]::PostMessage($h, 0x101, [IntPtr]$vk, [IntPtr]0xC0000001)
      Start-Sleep -Milliseconds 100
    }
  }
}
if (-not $p.HasExited) {
  [void][SnapWin]::PostMessage($p.MainWindowHandle, 0x10, [IntPtr]::Zero, [IntPtr]::Zero)
  "exited=$($p.WaitForExit(5000))"
}
