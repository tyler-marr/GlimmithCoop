# Captures the game's render window (largest visible window of Geri-Win64-Shipping) to a PNG.
# Brings it to the front first. Usage: shot.ps1 <out.png>
param([Parameter(Mandatory)] [string]$Out)
Add-Type -AssemblyName System.Drawing
Add-Type @'
using System; using System.Collections.Generic; using System.Runtime.InteropServices;
public class GShot {
  public struct R { public int L, T, Rt, B; }
  delegate bool EnumProc(IntPtr h, IntPtr l);
  [DllImport("user32.dll")] static extern bool EnumWindows(EnumProc f, IntPtr l);
  [DllImport("user32.dll")] static extern uint GetWindowThreadProcessId(IntPtr h, out uint pid);
  [DllImport("user32.dll")] static extern bool IsWindowVisible(IntPtr h);
  [DllImport("user32.dll")] public static extern bool GetWindowRect(IntPtr h, out R r);
  [DllImport("user32.dll")] public static extern bool SetForegroundWindow(IntPtr h);
  public static IntPtr Largest(uint pid) {
    IntPtr best = IntPtr.Zero; long area = 0;
    EnumWindows((h, l) => { uint p; GetWindowThreadProcessId(h, out p);
      if (p == pid && IsWindowVisible(h)) { R r; GetWindowRect(h, out r); long a = (long)(r.Rt - r.L) * (r.B - r.T);
        if (a > area) { area = a; best = h; } } return true; }, IntPtr.Zero);
    return best; }
}
'@
$p = Get-Process Geri-Win64-Shipping -ErrorAction Stop | Select-Object -First 1
# The UE4SS debug window can be bigger than the game; prefer the window whose title isn't UE4SS's.
$h = [GShot]::Largest([uint32]$p.Id)
[GShot]::SetForegroundWindow($h) | Out-Null
Start-Sleep -Milliseconds 300
$r = New-Object GShot+R; [GShot]::GetWindowRect($h, [ref]$r) | Out-Null
$bmp = New-Object System.Drawing.Bitmap ($r.Rt - $r.L), ($r.B - $r.T)
$gr = [System.Drawing.Graphics]::FromImage($bmp); $gr.CopyFromScreen($r.L, $r.T, 0, 0, $bmp.Size)
$bmp.Save($Out); "saved $Out ($($bmp.Width)x$($bmp.Height))"
