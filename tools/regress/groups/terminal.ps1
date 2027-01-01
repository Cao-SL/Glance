# The terminal beside its shell: bells and notifications, find, the mouse for programs, links that programs mark.
# Most sequences are given to the screen directly (view terminal print), so that no pseudo console has a say in the
# result; one check of each kind goes the whole way through one.
$e = "`e"; $bel = "`a"; $st = "`e\"
Write-Bytes 'work\src\a.c' ((1..40 | ForEach-Object { "int line$_;" }) -join "`n")
Write-Bytes "work\src\with space `u{4E2D}.txt" "one`ntwo`nthree`n"
Write-Bytes 'work\.vscode\tasks.json' '{ "version": "2.0.0", "tasks": [
  { "label": "good", "type": "shell", "command": "echo fine" },
  { "label": "bad", "type": "shell", "command": "exit 3" },
  { "label": "long", "type": "shell", "command": "ping -n 60 127.0.0.1 >nul" } ] }'
Start-Glance work

function T([string]$cmd) { G "view terminal $cmd" }
function Print([string]$text) { Write-Bytes 'seq.txt' $text; Do-It "view terminal print $(Path 'seq.txt')" }
$wipe = "$e[0m$e[2J$e[3J$e[H"
function Prompt-Ready { $r = Wait 'view terminal text' '>\s*$'; if ($r -like 'TIMEOUT*') { $r } }
function Tabs { (T 'tabs') -replace ' beeps=\d+' }   # (how many beeps depends on the time between them)
function Status { (State '^status=') -replace '^status=.*cmd\.[^:]*: ', 'status=<title>: ' }   # (as an administrator it is longer, and cut short)
function Found { $r = Wait 'view terminal find state' 'busy=0'; Pick $r query, bad, total, cur, capped, rows, col, shown; if ($r -match 'row=\[.*\]$') { "  $($Matches[0])" } }
function Search-For([string]$text, [string]$opts = '-') { Do-It "view terminal find opts $opts"; Do-It "view terminal find text $text"; Found }

Check 'the first terminal starts with the width it keeps' {
  "new: resized $(Do-It 'run terminal.new'; T 'resized')"; Prompt-Ready
  Do-It 'run terminal.kill'   # (the last one: the panel goes too)
  "the panel: resized $(Do-It 'run terminal.toggle'; T 'resized')"; Prompt-Ready
  Do-It 'run terminal.kill'
}
Check 'a program asks for the user: nothing to do while it is looked at' {
  Do-It 'view terminal front 1' 'run terminal.new'; Prompt-Ready
  Print "$bel$e]9;looking at it$bel"
  Tabs; Status
}
Check 'the window is behind another: the taskbar button flashes once, the tab is marked, the message comes again' {
  Do-It 'view terminal front 0'
  Print ($bel * 50); Tabs
  Print "$e]9;Build finished$bel"; Tabs; Status
  Do-It 'view terminal front 1'; Tabs; Status
}
Check 'another tab, and the panel hidden' {
  Do-It 'run terminal.new'; Prompt-Ready
  Do-It 'view terminal tab 0'
  Do-It "term ping -n 3 127.0.0.1 >nul & type $(Path 'late.txt')"
  Write-Bytes 'late.txt' "$e]777;notify;Agent;waits for an answer$bel"
  Do-It 'view terminal tab 1'
  $r = Wait 'view terminal tabs' 'mark=1'; if ($r -like 'TIMEOUT*') { $r }
  Tabs
  Do-It 'view terminal tab 0'; Tabs
  Do-It 'run terminal.toggle'; State '^panel='
  Print "$e]99;;hidden$st"; Tabs
  Status
  Do-It 'run terminal.toggle'; State '^panel='; Tabs
}
Check 'what is a message and what is not' {
  Do-It 'view terminal front 0'
  foreach ($s in "9;4;1;50", "9;9;C:\work", "9;12", "9;4", "9;123 tests passed", "9;$('x' * 300)", "9;$('y' * 9000)", "9;two`tlines$([char]0x202E)turned", '9;',
      '777;notify;Title;Body', '777;notify;only a title', '777;precmd', '99;;plain', '99;i=1:d=0;Head', '99;i=1:p=body;and body', '99;p=?;', '99;e=1;aGVsbG8=', '99;broken') {
    Do-It 'view terminal front 1' 'view terminal front 0'
    Print "$e]$s$st"
    $r = (T 'tabs') -split "`n"
    $s = $s.Replace("`u{202E}", '<right to left>')
    "$(if ($s.Length -gt 60) { "$($s.Substring(0, 12))... ($($s.Length))" } else { Show $s }) -> $($r[1])"
  }
  Do-It 'view terminal front 1'
}
Check 'tasks that end' {
  Do-It 'view terminal front 0'
  foreach ($n in 'good', 'bad') {
    Do-It "task run $n"
    $r = Wait 'view terminal tabs' "mark=1 .*$n"; if ($r -like 'TIMEOUT*') { $r }
    (Tabs) -replace '\([\d.]+ \S+\)', '(<time>)'
    Do-It 'view terminal front 1' 'view terminal front 0'
  }
  Do-It 'task run long'
  Do-It 'task kill long'
  $r = Wait 'state' "(?m)^status=.*long.*"; if ($r -like 'TIMEOUT*') { $r }
  Tabs
  Do-It 'view terminal front 1' 'run terminal.kill' 'run terminal.kill' 'run terminal.kill'
}
Check 'turned off' {
  Do-It 'view terminal attention 0' 'view terminal front 0'
  Print "$bel$e]9;not shown$bel"; Tabs
  Do-It 'view terminal attention 1' 'view terminal front 1'
}
Check 'many tabs in a narrow window' {
  for ($i = 0; $i -lt 5; $i++) { Do-It 'run terminal.new' }
  T 'tabfit'
  Do-It 'size 620 700'; T 'tabfit'
  Do-It 'view terminal tab 0'; T 'tabfit'
  Do-It 'size 1280 820'; T 'tabfit'
  for ($i = 0; $i -lt 5; $i++) { Do-It 'view terminal tab 1' 'run terminal.kill' }
  ((Tabs) -split "`n").Count - 1
}

Check 'find: next, previous, around the end, options' {
  Print ("$wipe" + ((1..120 | ForEach-Object { "row $_ alpha$(if ($_ % 40 -eq 0) { ' Alpha beta' })" }) -join "`r`n"))
  Do-It 'run terminal.find'
  Search-For 'beta'
  T 'find next' | Out-Null; Found
  T 'find prev' | Out-Null; Found
  Search-For 'alpha' 'c'
  Search-For 'Alpha' 'c'
  Search-For 'alph' 'w'
  Search-For 'row (4|8)0\b' 'r'
  Search-For 'row \d+ alpha A' 'cr'
  Search-For '(' 'r'
  Search-For 'not there'
  Search-For 'x*' 'r'
}
Check 'find: the keyboard' {
  Search-For 'beta'
  Do-It 'key enter'; Found
  State '^focus='
  Do-It 'key esc'
  T 'find state' | ForEach-Object { Pick $_ open }
}
Check 'find: text that was wrapped, wide characters, an emoji' {
  $cols = [int][regex]::Match((T 'state'), 'cols=(\d+)').Groups[1].Value
  $wide = "`u{4E2D}`u{6587}"
  Print "$wipe$('a' * ($cols - 3))needle$('b' * $cols)needle`r`n$wide needle $wide`r`n`u{1F600}needle`r`n$('c' * ($cols - 1))$wide`r`nend"
  Do-It 'run terminal.find'
  (Search-For 'needle')[0] -replace 'col=\d+', 'col=.'
  T 'find prev' | Out-Null; (Found)[0]
  T 'find prev' | Out-Null; (Found)[0] -replace 'col=\d+', 'col=.'
  T 'find prev' | Out-Null; (Found)[0] -replace 'col=\d+', "col=$(if ((Found)[0] -match "col=$($cols - 3)\b") { 'three before the end' } else { 'WRONG' })"
  (Search-For "c$wide")[0] -replace 'col=\d+', 'col=.'
  (Search-For "$wide needle")[0]
  # the same after all of it went to the scrollback
  Do-It 'view terminal feed 200 line'
  (Search-For 'needleb')[0] -replace 'col=\d+', 'col=.'
  (Search-For "c$wide")[0] -replace 'col=\d+', 'col=.'
}
Check 'find: the output goes on, and more of it than is kept' {
  Do-It 'view terminal find close' "view terminal print $(Path 'seq.txt')" 'view terminal feed 100 first' 'run terminal.find'
  (Search-For '100 first')[0]
  Do-It 'view terminal feed 100 second'
  Found
  Search-For 'second'
  Do-It 'view terminal feed 30 second'
  Found   # (the same one is chosen)
  Do-It 'view terminal feed 6000 many'
  Search-For '100 first'
  Search-For '50 many'
  Do-It 'size 900 820'   # (the shell paints its own screen again then: only what is above it is asked for)
  Search-For '50 many'
  Do-It 'size 1280 820'
  Do-It 'run terminal.clear'
  $r = Wait 'view terminal find state' 'busy=0.*total=0|total=0.*busy=0'; if ($r -like 'TIMEOUT*') { $r }
  Do-It 'view terminal find close'
}
Check 'find: a pattern that takes for ever does not' {
  Print ("$wipe" + ((1..300 | ForEach-Object { 'aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa!' }) -join "`r`n") + "`r`nlast ab")
  Do-It 'run terminal.find'
  (Search-For '(a+)+b' 'r') -replace ' capped=\d'   # (how far it gets depends on the machine)
  Search-For '!'
  Do-It 'view terminal find close'
}
Check 'find: a pattern that is slow without an error' {
  Print "$wipe$('y' * 200000)`r`nlast"
  Do-It 'run terminal.find'
  Pick ((Search-For '.*z|.*w|.*q|.*x|y' 'r')[0]) capped   # (how many it got to depends on the time)
  (Search-For 'LAST')[0]
  Do-It 'view terminal find opts -' 'view terminal find close'
}

Check 'find: without memory it says so, and works afterwards' {
  Print "$($wipe)one needle`r`ntwo needles"
  Do-It 'run terminal.find' 'view terminal find opts -' 'mem fail 1 all'
  Search-For 'needle'
  Status
  Do-It 'mem off'
  Search-For 'needle'
  Do-It 'view terminal find close'
}
Check 'marked links: where they are, colours in between, over the end of a row' {
  $cols = [int][regex]::Match((T 'state'), 'cols=(\d+)').Groups[1].Value
  Print "$wipe$e]8;;https://example.com/a$st$e[31mred$e[0m plain$e]8;;$st none`r`nsee https://example.org`r`n$(' ' * ($cols - 4))$e]8;id=1;https://example.com/long$($bel)wrapped link$e]8;;$bel`r`n$e]8;;https://example.com/w$st`u{4E2D}`u{6587}$e]8;;$st"
  T 'link 1 1'; T 'link 9 1'; T 'link 10 1'; T 'link 6 2'
  (T "link $cols 3") -replace "cells=$($cols - 3)-", 'cells=<4 before the end>-'
  (T 'link 2 4') -replace 'cells=\d+-', 'cells=<4 before the end>-'; T 'link 9 4'
  T 'link 2 5' ; T 'link 4 5'; T 'link 5 5'
}
Check 'marked links: the tip shows the address, output takes it away' {
  Do-It 'view terminal mouse move 2 1'
  T 'hover'; (G 'tip') -split "`n"
  Do-It 'view terminal mouse move 14 1'
  T 'hover'; "tip=[$(G 'tip')]"
  Do-It 'view terminal mouse move 2 1'
  Print "$e[H"; T 'hover'
  Print 'x'; T 'hover'
  Do-It 'view terminal mouse move 6 2'; T 'hover'
  Do-It 'view terminal mouse move 6 2 0 c'; T 'hover'
}
Check 'marked links: what is not one' {
  Print "$wipe$e]8;;$('https://example.com/' + 'x' * 3000)$($st)toolong$e]8;;$st"; T 'link 1 1'
  Print "$wipe$e]8;;$('https://example.com/' + 'x' * 9000)$($st)huge$e]8;;$st"; T 'link 1 1'
  Print "$wipe$e]8;no second part$($st)bad$e]8;;$st"; T 'link 1 1'
  Print "$wipe$e]8;;https://example.com$($st)open$e[!p$e`cafter reset"; T 'link 1 1'
  Print "$wipe$e]8;;https://example.com$st$e[2J$e[H"; T 'link 1 1'
  Print "$e]8;;$st"
}
Check 'marked links: in the scrollback, after a resize, thousands of them' {
  Print "$wipe$e]8;;https://example.com/kept$($st)kept-one$e]8;;$st"
  Do-It 'view terminal feed 300 line'
  T 'linkof kept-one'
  Do-It 'size 900 500'; T 'linkof kept-one'
  Do-It 'size 1280 820'; T 'linkof kept-one'
  Do-It 'theme dark'; T 'linkof kept-one'; Do-It 'theme light'
  Print ((1..12000 | ForEach-Object { "$e]8;;https://example.com/$_$($st)n$_-$e]8;;$st$(if ($_ % 3 -eq 0) { "`r`n" })" }) -join '')
  T 'linkof n12000-'; T 'linkof n11990-'
  $n = [int][regex]::Match((T 'state'), 'links=(\d+)').Groups[1].Value
  "within the bound: $($n -le 8192 -and $n -gt 1000)"
  T 'linkof kept-one'
  Do-It 'view terminal feed 5200 line'
  Print ((1..9000 | ForEach-Object { "$e]8;;https://example.net/$_$($st)m$_-$e]8;;$st$(if ($_ % 10 -eq 0) { "`r`n" })" }) -join '')
  T 'linkof m1-'; T 'linkof m9000-'
}
Check 'addresses: what is opened, and as what' {
  foreach ($u in 'https://example.com/a?b=1#c', 'HTTP://example.com', 'mailto:someone@example.com', 'https://example.com/a"b c', 'https:', 'ftp://example.com/x', 'javascript:alert(1)',
      'ms-settings:display', 'cmd.exe', 'file:///C:/dir/a.c', 'file:///C:/dir/a.c#L12', 'file:///C:/dir/a.c#L12,5', 'file:///C:/dir/a.c#L12C5-L20C1', 'file:///C:/dir/a.c#12:5', 'file:///C:/dir/a.c:12:5',
      'file:///C:/dir/a.c:12', 'file://localhost/C:/a%20b.c', "file://$($env:COMPUTERNAME)/C:/a.c", 'file:///c/dir/a.c', 'file:/C:/a.c', 'file:///C:/C%23/x.cs', 'file:///C:/C#/x.cs', 'file:///C:/%E4%B8%AD.txt',
      'file:///C:/a.c:stream', 'file:///C:/a.c%00.txt', 'file://server/share/a.c', 'file:////server/share/a.c', 'file:///usr/bin/x', 'file://./C:/a', 'file:///', '') {
    "$($u.Replace($env:COMPUTERNAME, '<this computer>')) -> $(T "uri $u")"
  }
}
Check 'marked links: opening a file at its line, and what is not opened' {
  $base = 'file:///' + (Path 'work').Replace('\', '/')
  Print "$wipe$e]8;;$base/src/a.c#L12$($st)code$e]8;;$st`r`n$e]8;;$base/src/with%20space%20%E4%B8%AD.txt:2:3$($st)text$e]8;;$st`r`n$e]8;;$base/none.c$($st)gone$e]8;;$st`r`n$e]8;;$base/src$($st)folder$e]8;;$st`r`n$e]8;;file://server/share/x.c$($st)remote$e]8;;$st`r`n$e]8;;calc:$($st)scheme$e]8;;$st"
  Do-It 'view terminal mouse down 2 1 0 c'
  $r = Wait 'state' '(?m)^tab=.*\*.*a\.c'; ($r -split "`n") -match '^(tab|cursor|TIMEOUT)'
  Do-It 'view terminal mouse down 2 2 0 c'
  $r = Wait 'state' '(?m)^tab=.*\*.*with space'; ($r -split "`n") -match '^(tab=.*\*|cursor|TIMEOUT)'
  foreach ($row in 3..6) {
    $was = "$(Status)"
    Do-It "view terminal mouse down 2 $row 0 c"
    Wait 'state' ('(?m)^' + [regex]::Escape($was) + '\r?$') -not | ForEach-Object { ($_ -split "`n") -match '^(status|TIMEOUT)' }
  }
  Do-It 'view terminal mouse move 2 6'; (G 'tip') -split "`n"
  Do-It 'run editor.closeAll'
}

Check 'the mouse without a program that asks for it: selection' {
  Print "$($wipe)select this text"
  Do-It 'view terminal mouse down 1 1'
  T 'mouse move 7 1'; T 'mouse up 7 1'
}
Check 'the modes a program sets' {
  foreach ($m in '?1000h', '?1002h', '?1003h', '?1003l', '?1000h', '?1000l') { Print "$e[$m"; "$m -> $(Pick (T 'state') mouse)" }
}
# What a program prints is not to be trusted: each of these once ended the program, stopped it or was read wrongly. (In
# the terminal of a task that is over: no pseudo console paints over what is printed here.)
function Shown([int]$rows = 1) { "  " + (((T "text $rows") -split "`n" | Where-Object { $_ }) -join ' / ') }
Check 'damaged output: control sequences' {
  Do-It 'task run good'
  $r = Wait 'task state' '(?m)^done good'; if ($r -like 'TIMEOUT*') { $r }
  $r = Wait 'view terminal text' "`u{2713}"; if ($r -like 'TIMEOUT*') { $r }
  foreach ($sep in ';', ':') { Print "$wipe$e[$("1$sep" * 400)mmany parameters$e[0m"; Shown }
  Print "$wipe$e[?$('4;' * 15)1000h"; "the 16th counts: $(Pick (T 'state') mouse)"
  Print "$e[?$('4;' * 15)1000;1002;1003l"; "the ones behind it do not change it: $(Pick (T 'state') mouse)"
  Print "$e[?$('4;' * 15)1000:3h$e[?1000l"; Pick (T 'state') mouse
  Print "$wipe$e[99999999999999999999999Cx"; (Shown) -replace ' {9,}x', ' <far right>x'
  Print "$wipe$e[4294967297;1Hlast row"; Shown
  Print "$wipe$e[38mcolour without a number$e[0m"; Shown
  Print "$wipe$e]8589934600;;https://example.com$($st)not a link"; T 'link 1 1'
}
Check 'damaged output: repeating the last character' {
  Print "${wipe}a$e[3b|"; Shown
  Print "$wipe`u{0301}$e[5b|no width"; Shown
  foreach ($first in '', 'a') {   # (in one of the two a half is left at the end of the row)
    Print "$wipe$first`u{4E2D}$e[99999b`r`nwide"; (Shown 2) -replace "`u{4E2D}+", '<a row of them>'
  }
}
Check 'damaged output: characters' {
  Print "$wipe$("`u{80}" * 30)$e[K$e`H$e[@C1 controls"; Shown
  $b = $utf8.GetBytes($wipe)
  Write-Bytes 'seq.txt' ($b + (, [byte]0x61 * 1022) + 0xC3 + 0x62 + $utf8.GetBytes("`r`ncut off"))
  Do-It "view terminal print $(Path 'seq.txt')"; Shown
  Write-Bytes 'seq.txt' ($b + 0xF4, 0x90, 0x80, 0x80 + 0xF7, 0xBF, 0xBF, 0xBF + $utf8.GetBytes(' not characters'))
  Do-It "view terminal print $(Path 'seq.txt')"; Shown
  Print "${wipe}a$("`u{0301}" * 300000)|marks"; Shown
}
Check 'damaged output: strings that are cut off' {
  Print "$wipe$e]8;;https://example.com/cut$e`0"; Print "$($st)x"; Shown
  Print "$e]0;title$e`0"; Print "$e\y"; Shown
  Print "$e]0;title$e`n"; Print "$e\z"; (Shown 2)
  Print "$wipe${e}P`$q$e`0"; Print "$e\string"; Shown
  Print "$wipe$e]8;;https://example.com/never-ended"; foreach ($i in 1..20) { Print ('x' * 50000) }; Print "$($bel)after"; Shown
}
Check 'damaged output: the terminal becomes smaller' {
  $s = T 'state'; $cols = [int][regex]::Match($s, 'cols=(\d+)').Groups[1].Value; $rows = [int][regex]::Match($s, 'rows=(\d+)').Groups[1].Value
  Print "$wipe$('<' * ($cols * $rows - 1))"   # one line, as high as the terminal, the cursor at its end
  Do-It 'size 800 820'; Print "$e[2J$e[Hnarrower"; Shown
  Do-It 'size 1280 820'
  Print "$wipe$('<' * ($cols * 3))$("`r`n" * ($rows - 1))bottom"   # the top row goes on with a line that has left
  Do-It 'size 1000 820'; $r = T 'text'; "only what was printed: $(($r -replace '[<\s]') -ceq 'bottom')"
  Do-It 'size 1280 820'
  Print "$wipe$e[$($rows - 1);${rows}r$e[$rows;1H${e}7"
  Do-It 'size 1280 600'
  Print "${e}8$("line`r`n" * 50)lower"; Shown
  Do-It 'size 1280 820'
}
Check 'a reset ends what a program left behind' {
  Print "$wipe$e[?1049h$e[?1003hx"; Pick (T 'state') mouse, alt
  Print "${e}c"; Pick (T 'state') mouse, alt
  Do-It 'view terminal feed 100 line'; "scrollback: $([int][regex]::Match((T 'state'), 'scrollback=(\d+)').Groups[1].Value -gt 0)"
  Print "$e[?1000h$e[!p"; Pick (T 'state') mouse
}
Check 'scrolled back while a full-screen program runs: the wheel scrolls' {
  Do-It 'view terminal scroll 20'; Print "$e[?1049h"
  Do-It 'view terminal mouse wheel 4 4 2'; $s = T 'state'; "$(Pick $s alt), further back: $([int][regex]::Match($s, '(?<!\w)off=(\d+)').Groups[1].Value -gt 20)"
  Do-It 'view terminal mouse wheel 4 4 -60'; Pick (T 'state') alt, off
  Print "$e[?1049l"
}
Check 'paths of other computers in the text are not looked for' {
  $share = '//localhost/' + (Path 'work\src\a.c').Replace(':', '$').Replace('\', '/')
  # (the last one is a path that is looked for; relative, as a full one does not fit into the row in a deep folder)
  foreach ($p in $share, $share.Replace('/', '\'), 'src\a.c') {
    Print "$wipe$p"; Do-It 'view terminal mouse move 5 1 0 c'; (T 'hover') -replace 'cells=\d+-\d+', 'a link'
  }
  Do-It 'run terminal.kill'
}
Check 'closing another tab leaves the one in front' {
  Do-It 'run terminal.new'; Prompt-Ready; Do-It 'run terminal.new'; Prompt-Ready
  Print "${wipe}the last one"; Shown; (Tabs) -split "`n" -match ' mark='
  Do-It 'view terminal tabclose 0'; Shown; (Tabs) -split "`n" -match ' mark='
  Do-It 'run terminal.kill'
}
# (the pseudo console of earlier Windows drops the marks)
$needsMarks = if ([Environment]::OSVersion.Version.Build -ge 22000) { '' } else { 'Windows 11' }
Check 'marked links through a pseudo console' {
  Do-It 'run terminal.new'; Prompt-Ready
  Write-Bytes 'link.txt' "$e]8;;https://example.com/through$st$e[32mgreen$e[0mrest$e]8;;$st end-of-it`r`n"
  Do-It "term type $(Path 'link.txt')"
  $r = Wait 'view terminal linkof greenrest' 'https'; $r
  T 'linkof end-of-it'
} $needsMarks
$needsNode = if (Get-Command node -ErrorAction SilentlyContinue) { '' } else { 'node' }
Check 'the mouse of a program (node)' {
  Write-Bytes 'mouse.js' @'
const set = (s) => process.stdout.write(s);
process.stdin.setRawMode(true);
set('\x1b[2J\x1b[H\x1b[?1000h\x1b[?1002h\x1b[?1006hready\r\n');
process.stdin.on('data', (d) => {
  for (const m of d.toString('latin1').matchAll(/\x1b\[<(\d+;\d+;\d+[Mm])|([a-z])/g)) {
    if (m[1]) set(m[1] + '\r\n');
    if (m[2] === 'a') set('\x1b[?1003hall\r\n');
    if (m[2] === 'q') { set('\x1b[?1006l\x1b[?1003l\x1b[?1002l\x1b[?1000lbye\r\n'); process.exit(0); }
  }
});
'@
  Do-It "term node $(Path 'mouse.js')"
  $r = Wait 'view terminal text' '(?m)^ready'; if ($r -like 'TIMEOUT*') { return $r }
  $r = Wait 'view terminal state' 'mouse=2'; if ($r -like 'TIMEOUT*') { $r }
  Do-It 'view terminal mouse down 5 3' 'view terminal mouse move 6 3' 'view terminal mouse move 6 3' 'view terminal mouse move 7 4' 'view terminal mouse up 7 4'
  Do-It 'view terminal mouse move 9 9'                                                # no button: not asked for
  Do-It 'view terminal mouse down 2 2 1' 'view terminal mouse up 2 2 1' 'view terminal mouse down 2 2 2' 'view terminal mouse up 2 2 2'
  Do-It 'view terminal mouse down 3 3 0 c' 'view terminal mouse up 3 3 0 c'
  Do-It 'view terminal mouse wheel 4 4 1' 'view terminal mouse wheel 4 4 -2' 'view terminal mouse wheel 4 4 0.5' 'view terminal mouse wheel 4 4 0.5'
  Do-It 'view terminal mouse down 6 6'; T 'mouse lose'                               # let go when another window takes the mouse
  $r = Wait 'view terminal text' '(?m)^0;6;6m\s*\z'; if ($r -like 'TIMEOUT*') { $r }
  Do-It 'view terminal mouse down 1 1 0 s'; T 'mouse move 6 1 0 s' | Out-Null; (T 'mouse up 6 1 0 s') -replace '(?s)sel=\[.+\]', 'sel=[<text>]'   # Shift: selected here
  Do-It 'view terminal mouse down 500 500'; T 'mouse up 500 500' | Out-Null
  $r = Wait 'view terminal text' '(?m)^0;\d+;\d+m\s*\z'
  (($r -split "`n") -match '^(\d|TIMEOUT)') -replace '^0;\d{2,};\d{2,}', '0;<last>;<last>'
  Do-It 'term a'
  $r = Wait 'view terminal state' 'mouse=3'; if ($r -like 'TIMEOUT*') { $r }
  Do-It 'view terminal mouse move 8 8'
  (Wait 'view terminal text' '(?m)^35;8;8M') -split "`n" -match '^(35|TIMEOUT)'
  Do-It 'term q'
  $r = Wait 'view terminal state' 'mouse=0'; if ($r -like 'TIMEOUT*') { $r }
  T 'mouse down 1 1'; Do-It 'view terminal mouse up 1 1'
} $needsNode
Check 'a selection sent to a program cannot end its paste (node)' {
  Write-Bytes 'paste.js' @'
process.stdin.setRawMode(true);
process.stdout.write('\x1b[2J\x1b[H\x1b[?2004hready\r\n');
let all = '';
process.stdin.on('data', (d) => {
  all += d.toString('latin1');
  if (all.includes('two')) { process.stdout.write('\x1b[?2004l' + JSON.stringify(all) + '\r\n'); process.exit(0); }
});
'@
  Write-Bytes 'work\paste.txt' "one$e[201~`r`ntwo"
  Open 'work\paste.txt'
  Do-It "term node $(Path 'paste.js')"
  $r = Wait 'view terminal text' '(?m)^ready'; if ($r -like 'TIMEOUT*') { return $r }
  Do-It 'text select 0 14' 'run terminal.sendSelection'
  # (the marks around it are there when the terminal has heard by then that the program wants them)
  (Wait 'view terminal text' '(?m)^".*two') -split "`n" -match '^("|TIMEOUT)' -replace '^"\\u001b\[200~', '"' -replace '\\u001b\[201~"', '"'
  Do-It 'run editor.closeAll'
} $needsNode
Check 'the end' { Do-It 'run terminal.kill'; Stop-Glance }
