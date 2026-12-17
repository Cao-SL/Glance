# Sends remote commands to ONE test instance only: the glance.exe at $env:GL_EXE (default build\Release\glance.exe). Args: commands, or "sleep N".
Add-Type @"
using System; using System.Runtime.InteropServices; using System.Text;
public static class GlRemote {
  [StructLayout(LayoutKind.Sequential)] public struct CDS { public IntPtr dwData; public int cbData; public IntPtr lpData; }
  public delegate bool EnumProc(IntPtr h, IntPtr l);
  [DllImport("user32.dll")] public static extern bool EnumWindows(EnumProc p, IntPtr l);
  [DllImport("user32.dll")] public static extern uint GetWindowThreadProcessId(IntPtr h, out uint pid);
  [DllImport("user32.dll", CharSet=CharSet.Unicode)] public static extern int GetClassName(IntPtr h, StringBuilder s, int n);
  [DllImport("user32.dll")] public static extern IntPtr SendMessageTimeout(IntPtr h, uint m, IntPtr w, ref CDS l, uint f, uint t, out IntPtr r);
  public static IntPtr Find(uint pid) {
    IntPtr found = IntPtr.Zero;
    EnumWindows((h, l) => { uint p; GetWindowThreadProcessId(h, out p); if (p == pid) { var sb = new StringBuilder(64); GetClassName(h, sb, 64); if (sb.ToString() == "GlanceMain") { found = h; return false; } } return true; }, IntPtr.Zero);
    return found;
  }
  public static bool Send(IntPtr h, string payload) {
    var cds = new CDS(); cds.dwData = (IntPtr)2; cds.cbData = payload.Length * 2; cds.lpData = Marshal.StringToHGlobalUni(payload);
    IntPtr r; var ok = SendMessageTimeout(h, 0x004A, IntPtr.Zero, ref cds, 2, 60000, out r);
    Marshal.FreeHGlobal(cds.lpData); return ok != IntPtr.Zero;
  }
}
"@
$exe = if ($env:GL_EXE) { $env:GL_EXE } else { (Join-Path $PSScriptRoot "..\build\Release\glance.exe" | Resolve-Path -ErrorAction SilentlyContinue | ForEach-Object Path) }
# (--wait launchers run the same exe without a window: take the process that has the main window)
$procs = @(Get-Process glance -ErrorAction SilentlyContinue | Where-Object Path -eq $exe)
if (-not $procs) { "error: test instance not running"; exit 2 }
$h = [IntPtr]::Zero
foreach ($q in $procs) { $h = [GlRemote]::Find([uint32]$q.Id); if ($h -ne [IntPtr]::Zero) { break } }
if ($h -eq [IntPtr]::Zero) { "error: window not found"; exit 2 }
foreach ($c in $args) {
  if ($c -match '^sleep (\d+(\.\d+)?)$') { Start-Sleep -Milliseconds ([int]([double]$Matches[1] * 1000)); continue }
  $reply = Join-Path $env:TEMP ("glance-test-reply-" + $PID + ".txt")
  Remove-Item $reply -ErrorAction SilentlyContinue
  if (-not [GlRemote]::Send($h, $reply + "`n" + $c)) { "error: no response for $c"; continue }
  if (Test-Path $reply) { $t = Get-Content $reply -Raw -Encoding UTF8; if ($t) { "[$c] " + $t.TrimEnd() }; Remove-Item $reply }
}
