# Drives popup (context) menus of the test instance ($env:GL_EXE) by posting window messages to that instance only
# (no real mouse or keyboard input). Coordinates are client pixels of the main window, as in a `shot` screenshot.
#   menu.ps1 rclick X Y   right-click at the point (posted to the child window under it)
#   menu.ps1 lclick X Y   left-click at the point (buttons that open a menu)
#   menu.ps1 ctx X Y      WM_CONTEXTMENU for the child under the point (the Scintilla editor's menu)
#   menu.ps1 info         items of the open popup menu: "index id text [grayed] [checked] [>]"; "no menu" if none
#   menu.ps1 pick N       choose item N (index as printed by info)
#   menu.ps1 pickid ID   choose the enabled item with command id ID; closes the menu and fails if there is none
#   menu.ps1 close        dismiss the menu (Esc)
#   menu.ps1 drag X1 Y1 X2 Y2   press at the first point, move in steps, release at the second; all messages go to
#                         the child window under the first point. Works for drags a view tracks by message
#                         coordinates (the split inside Source Control); the sashes between panes follow the real
#                         cursor, so they move by an arbitrary amount.
# Hover states and tooltips: use the app's own remote ops `hover X Y`, `tip`, `hover off` (gl.ps1).
param([string]$op = "info", [int]$a = 0, [int]$b = 0, [int]$c = 0, [int]$d = 0)
Add-Type @"
using System; using System.Runtime.InteropServices; using System.Text; using System.Collections.Generic;
public static class GlMenu {
  public delegate bool EnumProc(IntPtr h, IntPtr l);
  [StructLayout(LayoutKind.Sequential)] public struct POINT { public int x, y; }
  [StructLayout(LayoutKind.Sequential, CharSet=CharSet.Unicode)] public struct MII {
    public int cbSize, fMask, fType, fState, wID; public IntPtr hSubMenu, hbmpChecked, hbmpUnchecked, dwItemData; public IntPtr dwTypeData; public int cch; public IntPtr hbmpItem; }
  [DllImport("user32.dll")] public static extern bool EnumWindows(EnumProc p, IntPtr l);
  [DllImport("user32.dll")] public static extern uint GetWindowThreadProcessId(IntPtr h, out uint pid);
  [DllImport("user32.dll")] public static extern bool IsWindowVisible(IntPtr h);
  [DllImport("user32.dll", CharSet=CharSet.Unicode)] public static extern int GetClassName(IntPtr h, StringBuilder s, int n);
  [DllImport("user32.dll")] public static extern IntPtr SendMessage(IntPtr h, uint m, IntPtr w, IntPtr l);
  [DllImport("user32.dll")] public static extern bool PostMessage(IntPtr h, uint m, IntPtr w, IntPtr l);
  [DllImport("user32.dll")] public static extern int GetMenuItemCount(IntPtr m);
  [DllImport("user32.dll", CharSet=CharSet.Unicode)] public static extern bool GetMenuItemInfo(IntPtr m, int i, bool byPos, ref MII mii);
  [DllImport("user32.dll")] public static extern bool ClientToScreen(IntPtr h, ref POINT p);
  [DllImport("user32.dll")] public static extern bool ScreenToClient(IntPtr h, ref POINT p);
  [DllImport("user32.dll")] public static extern IntPtr ChildWindowFromPointEx(IntPtr h, POINT p, uint flags);
  [DllImport("user32.dll")] public static extern IntPtr GetParent(IntPtr h);
  static string Cls(IntPtr h) { var sb = new StringBuilder(64); GetClassName(h, sb, 64); return sb.ToString(); }
  public static IntPtr Top(uint pid, string cls) {
    IntPtr found = IntPtr.Zero;
    EnumWindows((h, l) => { uint p; GetWindowThreadProcessId(h, out p); if (p == pid && IsWindowVisible(h) && Cls(h) == cls) { found = h; return false; } return true; }, IntPtr.Zero);
    return found;
  }
  // the deepest visible child under a client point of `main`; `pt` becomes that child's client point
  public static IntPtr Deepest(IntPtr main, ref POINT pt) {
    POINT scr = pt; ClientToScreen(main, ref scr);
    IntPtr cur = main;
    for (int i = 0; i < 16; i++) {
      POINT c = scr; ScreenToClient(cur, ref c);
      IntPtr next = ChildWindowFromPointEx(cur, c, 1 | 2 | 4);  // skip invisible, disabled, transparent
      if (next == IntPtr.Zero || next == cur) break;
      cur = next;
    }
    pt = scr; ScreenToClient(cur, ref pt);
    return cur;
  }
  public static string Describe(IntPtr menuWnd) {
    IntPtr m = SendMessage(menuWnd, 0x01E1, IntPtr.Zero, IntPtr.Zero);  // MN_GETHMENU
    if (m == IntPtr.Zero) return "error: no HMENU";
    var lines = new List<string>();
    int n = GetMenuItemCount(m);
    for (int i = 0; i < n; i++) {
      var mii = new MII(); mii.cbSize = Marshal.SizeOf(typeof(MII)); mii.fMask = 0x100 | 0x1 | 0x2 | 0x4 | 0x40;  // FTYPE STATE ID SUBMENU STRING
      IntPtr buf = Marshal.AllocHGlobal(1024); mii.dwTypeData = buf; mii.cch = 510;
      string text = "";
      if (GetMenuItemInfo(m, i, true, ref mii)) text = (mii.fType & 0x800) != 0 ? "--------" : Marshal.PtrToStringUni(buf, mii.cch);
      Marshal.FreeHGlobal(buf);
      lines.Add(i + " " + mii.wID + " " + text.Replace("\t", "    ") + ((mii.fState & 3) != 0 && (mii.fType & 0x800) == 0 ? " [grayed]" : "") + ((mii.fState & 8) != 0 ? " [checked]" : "") + (mii.hSubMenu != IntPtr.Zero ? " [>]" : ""));
    }
    return string.Join("\n", lines);
  }
  // number of Down presses that land on item `index` (separators are skipped by the menu); -1 for a separator
  public static int Downs(IntPtr menuWnd, int index) {
    IntPtr m = SendMessage(menuWnd, 0x01E1, IntPtr.Zero, IntPtr.Zero);
    int n = GetMenuItemCount(m), downs = 0;
    for (int i = 0; i < n && i <= index; i++) {
      var mii = new MII(); mii.cbSize = Marshal.SizeOf(typeof(MII)); mii.fMask = 0x100;
      GetMenuItemInfo(m, i, true, ref mii);
      bool sep = (mii.fType & 0x800) != 0;
      if (i == index && sep) return -1;
      if (!sep) downs++;
    }
    return index < n ? downs : -1;
  }
}
"@
$exe = if ($env:GL_EXE) { $env:GL_EXE } else { (Join-Path $PSScriptRoot "..\build\Release\glance.exe" | Resolve-Path -ErrorAction SilentlyContinue | ForEach-Object Path) }
$p = Get-Process glance -ErrorAction SilentlyContinue | Where-Object Path -eq $exe | Select-Object -First 1
if (-not $p) { "error: test instance not running"; exit 2 }
$main = [GlMenu]::Top([uint32]$p.Id, "GlanceMain")
if ($main -eq [IntPtr]::Zero) { "error: window not found"; exit 2 }
function Get-MenuWindow { foreach ($i in 1..10) { $m = [GlMenu]::Top([uint32]$p.Id, "#32768"); if ($m -ne [IntPtr]::Zero) { return $m }; Start-Sleep -Milliseconds 200 }; [IntPtr]::Zero }
function Send-Key([int]$vk) { [void][GlMenu]::PostMessage($main, 0x0100, [IntPtr]$vk, [IntPtr]1); [void][GlMenu]::PostMessage($main, 0x0101, [IntPtr]$vk, [IntPtr]0xC0000001L) }
switch ($op) {
  "rclick" {
    $pt = New-Object GlMenu+POINT; $pt.x = $a; $pt.y = $b
    $h = [GlMenu]::Deepest($main, [ref]$pt)
    $lp = [IntPtr](($pt.y -shl 16) -bor ($pt.x -band 0xFFFF))
    [void][GlMenu]::PostMessage($h, 0x0204, [IntPtr]2, $lp); [void][GlMenu]::PostMessage($h, 0x0205, [IntPtr]0, $lp)
    "ok"
  }
  "lclick" {
    $pt = New-Object GlMenu+POINT; $pt.x = $a; $pt.y = $b
    $h = [GlMenu]::Deepest($main, [ref]$pt)
    $lp = [IntPtr](($pt.y -shl 16) -bor ($pt.x -band 0xFFFF))
    [void][GlMenu]::PostMessage($h, 0x0200, [IntPtr]0, $lp); [void][GlMenu]::PostMessage($h, 0x0201, [IntPtr]1, $lp); [void][GlMenu]::PostMessage($h, 0x0202, [IntPtr]0, $lp)
    "ok"
  }
  "ctx" {
    $pt = New-Object GlMenu+POINT; $pt.x = $a; $pt.y = $b
    $h = [GlMenu]::Deepest($main, [ref]$pt)
    [void][GlMenu]::PostMessage([GlMenu]::GetParent($h), 0x007B, $h, [IntPtr](-1))
    "ok"
  }
  "drag" {
    $pt = New-Object GlMenu+POINT; $pt.x = $a; $pt.y = $b
    $h = [GlMenu]::Deepest($main, [ref]$pt)
    $dx = $c - $a; $dy = $d - $b
    [void][GlMenu]::PostMessage($h, 0x0200, [IntPtr]0, [IntPtr](($pt.y -shl 16) -bor ($pt.x -band 0xFFFF)))
    [void][GlMenu]::PostMessage($h, 0x0201, [IntPtr]1, [IntPtr](($pt.y -shl 16) -bor ($pt.x -band 0xFFFF)))
    foreach ($i in 1..8) {
      $x = $pt.x + [int]($dx * $i / 8); $y = $pt.y + [int]($dy * $i / 8)
      [void][GlMenu]::PostMessage($h, 0x0200, [IntPtr]1, [IntPtr](($y -shl 16) -bor ($x -band 0xFFFF)))
      Start-Sleep -Milliseconds 30
    }
    [void][GlMenu]::PostMessage($h, 0x0202, [IntPtr]0, [IntPtr]((($pt.y + $dy) -shl 16) -bor (($pt.x + $dx) -band 0xFFFF)))
    "ok"
  }
  "info" { $m = Get-MenuWindow; if ($m -eq [IntPtr]::Zero) { "no menu" } else { [GlMenu]::Describe($m) -split "`n" } }
  "pickid" {  # choose the item whose command id is N (safer than an index: fails when the menu has no such item)
    $m = Get-MenuWindow; if ($m -eq [IntPtr]::Zero) { "no menu"; exit 1 }
    $line = @([GlMenu]::Describe($m) -split "`n" | Where-Object { $_ -match "^\d+ $a " -and $_ -notmatch "\[grayed\]" })
    if ($line.Count -ne 1) { Send-Key 0x1B; "error: no enabled item with id $a (menu closed)"; exit 1 }
    $d = [GlMenu]::Downs($m, [int]($line[0] -replace " .*", ""))
    foreach ($i in 1..$d) { Send-Key 0x28 }
    Send-Key 0x0D
    "ok: " + $line[0]
  }
  "pick" {
    $m = Get-MenuWindow; if ($m -eq [IntPtr]::Zero) { "no menu"; exit 1 }
    $d = [GlMenu]::Downs($m, $a); if ($d -lt 0) { "error: no such item"; exit 1 }
    foreach ($i in 1..$d) { Send-Key 0x28 }
    Send-Key 0x0D
    "ok"
  }
  "close" { $m = [GlMenu]::Top([uint32]$p.Id, "#32768"); if ($m -eq [IntPtr]::Zero) { "no menu" } else { Send-Key 0x1B; "ok" } }
  default { "usage: menu.ps1 rclick X Y | lclick X Y | ctx X Y | drag X1 Y1 X2 Y2 | info | pick N | pickid ID | close" }
}
