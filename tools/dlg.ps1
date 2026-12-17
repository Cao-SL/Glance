# Answers a modal dialog of the test instance ($env:GL_EXE) by posting messages to that window only.
# Usage: dlg.ps1 <buttonId> [text for the prompt's edit box]     ids: 1 OK, 2 Cancel, 6 Yes, 7 No. 0 = just print the dialog.
param([int]$button = 0, [string]$text = $null)
Add-Type @"
using System; using System.Runtime.InteropServices; using System.Text; using System.Collections.Generic;
public static class GlDlg {
  public delegate bool EnumProc(IntPtr h, IntPtr l);
  [DllImport("user32.dll")] public static extern bool EnumWindows(EnumProc p, IntPtr l);
  [DllImport("user32.dll")] public static extern bool EnumChildWindows(IntPtr h, EnumProc p, IntPtr l);
  [DllImport("user32.dll")] public static extern uint GetWindowThreadProcessId(IntPtr h, out uint pid);
  [DllImport("user32.dll")] public static extern bool IsWindowVisible(IntPtr h);
  [DllImport("user32.dll", CharSet=CharSet.Unicode)] public static extern int GetClassName(IntPtr h, StringBuilder s, int n);
  [DllImport("user32.dll", CharSet=CharSet.Unicode)] public static extern int GetWindowText(IntPtr h, StringBuilder s, int n);
  [DllImport("user32.dll", CharSet=CharSet.Unicode)] public static extern IntPtr SendMessage(IntPtr h, uint m, IntPtr w, string l);
  [DllImport("user32.dll")] public static extern bool PostMessage(IntPtr h, uint m, IntPtr w, IntPtr l);
  [DllImport("user32.dll")] public static extern IntPtr GetDlgItem(IntPtr h, int id);
  static string Cls(IntPtr h) { var sb = new StringBuilder(64); GetClassName(h, sb, 64); return sb.ToString(); }
  static string Txt(IntPtr h) { var sb = new StringBuilder(2048); GetWindowText(h, sb, 2048); return sb.ToString(); }
  public static IntPtr Find(uint pid) {
    IntPtr found = IntPtr.Zero;
    EnumWindows((h, l) => { uint p; GetWindowThreadProcessId(h, out p); if (p == pid && IsWindowVisible(h)) { var c = Cls(h); if (c == "#32770" || c.StartsWith("GlancePrompt")) { found = h; return false; } } return true; }, IntPtr.Zero);
    return found;
  }
  public static string Describe(IntPtr d) {
    var parts = new List<string>(); parts.Add("[" + Cls(d) + "] " + Txt(d));
    EnumChildWindows(d, (h, l) => { var t = Txt(h); if (t.Length > 0) parts.Add(Cls(h) + ": " + t); return true; }, IntPtr.Zero);
    return string.Join("\n  ", parts);
  }
  public static void SetEdit(IntPtr d, string text) { var e = GetDlgItem(d, 100); if (e != IntPtr.Zero) SendMessage(e, 0x000C, IntPtr.Zero, text); }
  public static void Click(IntPtr d, int id) { PostMessage(d, 0x0111, (IntPtr)id, IntPtr.Zero); }
}
"@
$exe = if ($env:GL_EXE) { $env:GL_EXE } else { (Join-Path $PSScriptRoot "..\build\Release\glance.exe" | Resolve-Path -ErrorAction SilentlyContinue | ForEach-Object Path) }
$procs = @(Get-Process glance -ErrorAction SilentlyContinue | Where-Object Path -eq $exe)  # (launchers of --wait have no window)
if (-not $procs) { "error: test instance not running"; exit 2 }
$d = [IntPtr]::Zero
for ($i = 0; $i -lt 40 -and $d -eq [IntPtr]::Zero; $i++) { foreach ($q in $procs) { if ($d -eq [IntPtr]::Zero) { $d = [GlDlg]::Find([uint32]$q.Id) } }; if ($d -eq [IntPtr]::Zero) { Start-Sleep -Milliseconds 150 } }
if ($d -eq [IntPtr]::Zero) { "no dialog"; exit 1 }
[GlDlg]::Describe($d)
if ($text -ne $null -and $text -ne "") { [GlDlg]::SetEdit($d, $text) }
if ($button -gt 0) { [GlDlg]::Click($d, $button); Start-Sleep -Milliseconds 300 }
