# What the diff view makes of hard texts (many separate edits in a big file), ignoring white space, and word wrap: what
# is shown, that staging and discarding take exactly the lines shown, and that places in the text stay true.
Write-Bytes 'gitconfig' "[user]`n`tname = Tess Tester`n`temail = tess@example.com`n[init]`n`tdefaultBranch = main`n[core]`n`tautocrlf = false`n"
$long = "The quick brown fox jumps over the lazy dog while `u{4E2D}`u{6587}`u{5B57}`u{7B26}`u{4E5F}`u{4F1A}`u{6298}`u{884C} and more words follow, enough to take several lines in a column of a side by side comparison. "
function Lines([string[]]$l, [string]$eol = "`n") { ($l -join $eol) + $eol }
$many = 0..5999 | ForEach-Object { "  call_$_(old);" }
$code = @('def total(items):', '    n = 0', '    for i in items:', '        if i.price > 0:', '            n += i.price', '    return n', '', 'def name(x):', '    return x.name', '', 'def last(x):', '    return x[-1]')
$text = 0..2999 | ForEach-Object { if ($_ % 7) { "line $_ short" } else { "`t line $_ " + $long * ($_ % 4 + 1) } }
Write-Bytes 'opts\many.txt' (Lines $many)
Write-Bytes 'opts\code.py' (Lines $code "`r`n")
Write-Bytes 'opts\only.txt' "a`n b`nc  d`n`nend"
Write-Bytes 'opts\text.txt' (Lines $text)
foreach ($a in @('init', '-q'), @('add', '-A'), @('commit', '-qm', 'base')) { Git opts $a | Where-Object { $_ } }
for ($i = 0; $i -lt 6000; $i += 4) { $many[$i] = "  call_$i(new);" }
Write-Bytes 'opts\many.txt' (Lines $many)
# reindented below a new line, white space inside and at the end of lines, and two changes of what is in them
$code = @('def total(items):', "`tn = 0", '    if items:', '        for i in items:', '            if i.price > 0:', '                n  +=  i.price', '    return n  ', '', 'def name(x):', '    return x.label', '', 'def last(x):', "`treturn x[-1]")
Write-Bytes 'opts\code.py' (Lines $code "`r`n")
Write-Bytes 'opts\only.txt' "a`n`tb`nc d `n   `nend"
foreach ($i in 1400, 1401, 2999) { $text[$i] = $text[$i].Replace('line', 'row') }
Write-Bytes 'opts\text.txt' (Lines $text)
Start-Glance opts "[layout]`nside=2"

function Row([string]$path, [int]$group) {   # the row of a changed file: in the index 1, not staged 2
  $s = Wait 'view scm state' "change g$group .*$([regex]::Escape($path))"
  foreach ($l in $s -split "`n") { if ($l -match "^(\d+) change g$group (.*)$" -and $Matches[2].EndsWith($path)) { return [int]$Matches[1] } }
  throw "no row for $path in group ${group}: $s"
}
$numbers = @('rows', 'hunks', 'added', 'removed', 'identical', 'space', 'spaceRows')
function Diff-Of([string]$path, [int]$group = 2) {
  Do-It "view scm open $(Row $path $group)"
  $r = Wait 'state' "(?m)^tab=\d+\.\d+ \*(\(preview\))?$([regex]::Escape($path)).* kind=diff"; if ($r -like 'TIMEOUT*') { $r }
  Pick (Wait 'view editor diff.info' 'rows=[1-9].* loading=0') $numbers
}
function Numbers { Pick (G 'view editor diff.info') $numbers }
function Hunks { ([regex]::Matches((G 'view editor diff.hunkinfo'), '\[[^\]]*\]') | ForEach-Object Value) -join ' ' }
function Rows([int]$a, [int]$b) { ((G "view editor diff.rows $a $b") -split "`n" | Where-Object { $_ }) -replace ' lines=\S+ y=\S+' }   # (how tall depends on the font)
function Settle-Index { $r = Wait 'view editor diff.hunkinfo' 'busy=0'; if ($r -like 'TIMEOUT*') { $r } }

Check 'the line diff (built-in test)' { Diff-Of 'code.py'; G 'view editor diff.selftest' }
Check '1500 separate edits in 6000 lines' {
  Diff-Of 'many.txt'
  G 'view editor diff.hunk stage 700'
  Settle-Index
  Git opts diff, '--cached', '-U0', '--no-color', '--', 'many.txt' | Where-Object { $_ -match '^[-+@]' }
  Pick (Wait 'view editor diff.info' 'hunks=1499 .*loading=0') $numbers
  'git: ' + (Git opts diff, '--numstat', '--', 'many.txt')
}
Check 'ignoring white space' {
  Diff-Of 'code.py'
  Do-It 'run diff.toggleIgnoreWhitespace'
  State '^status='
  Numbers; Hunks; Rows 0 20
  Do-It 'run diff.toggleInline'
  Numbers; Rows 0 20
  'the caret in an old line that is shown as the new version has it: ' + ((G 'view editor diff.caret L 5 18') -replace ' row=.*')
  Do-It 'run diff.toggleInline'
  'an old line keeps its own text: ' + ((G 'view editor diff.caret L 5 18') -replace ' row=.*')
}
Check 'find, white space ignored' {
  Pick (G 'view editor diff.find price') @('total', 'old', 'new')
  Pick (G 'view editor diff.findnext') @('cur', 'side', 'line', 'col', 'text')
  Do-It 'run diff.toggleInline'
  'inline: ' + (Pick (G 'view editor diff.findinfo') @('cur', 'total', 'side', 'line', 'col', 'text'))
  Do-It 'run diff.toggleInline' 'view editor diff.findclose'
}
Check 'staging takes the lines shown as changed only' {
  G 'view editor diff.hunk stage 1'
  Settle-Index
  Git opts diff, '--cached', '-U0', '--no-color', '--', 'code.py' | Where-Object { $_ -match '^[-+@]' } | ForEach-Object { Show $_ }
  Pick (Wait 'view editor diff.info' 'hunks=1 .*loading=0') $numbers
  G 'view editor diff.select R 3 5' 'view editor diff.picked' 'view editor diff.stagelines'
  Settle-Index
  Git opts diff, '--cached', '-U0', '--no-color', '--', 'code.py' | Where-Object { $_ -match '^[-+@]' } | ForEach-Object { Show $_ }
  Pick (Wait 'view editor diff.info' 'hunks=0 .*loading=0') $numbers
  Pick (G 'view editor diff.hunkinfo') @('can')
}
Check 'unstaging, white space ignored' {
  Diff-Of 'code.py' 1
  G 'view editor diff.hunk unstage 0'
  Settle-Index
  Git opts diff, '--cached', '-U0', '--no-color', '--', 'code.py' | Where-Object { $_ -match '^[-+@]' } | ForEach-Object { Show $_ }
}
Check 'discarding leaves differences in white space alone' {
  Diff-Of 'code.py'
  Ask 'view editor diff.hunk discard 0' 1
  Pick (Wait 'view editor diff.info' 'hunks=0 .*loading=0') $numbers
  Same-Bytes 'opts\code.py' $utf8.GetBytes((Lines ($code | Where-Object { $_ -ne '    if items:' }) "`r`n"))
}
Check 'only white space differs' {
  Diff-Of 'only.txt'
  Rows 0 9
  $r = Do-It 'view editor diff.click 200 40'   # (the bar that says so)
  $r; Numbers; Hunks
  State '^status='
}
Check 'word wrap: one row per line, no scrolling sideways' {
  Diff-Of 'text.txt'
  $w = G 'view editor diff.info'
  Do-It 'run editor.toggleWordWrap'   # (Alt+Z)
  $i = G 'view editor diff.info'
  Pick $i @('rows', 'hunks', 'wrap', 'maxX')
  'the same row at the top: ' + ((Pick $w 'top') -eq (Pick $i 'top'))
  $l = (G 'view editor diff.rows 0 20') -split "`n" | Where-Object { $_ } | ForEach-Object { [int]([regex]::Match($_, 'lines=(\d+)').Groups[1].Value) }
  'taller than one line: ' + ((0..20 | Where-Object { $l[$_] -gt 1 }) -join ' ')
  'the longer the taller: ' + ($l[0] -lt $l[14] -and $l[14] -lt $l[7])
  $y = (G 'view editor diff.rows 0 20') -split "`n" | Where-Object { $_ } | ForEach-Object { [int]([regex]::Match($_, 'y=(\d+)').Groups[1].Value) }
  'each row below the one before: ' + -not (1..20 | Where-Object { $y[$_] -ne $y[$_ - 1] + $l[$_ - 1] })
}
function Round-Trip([string]$side, [int]$line, [int[]]$cols) {   # a click on a character puts the caret there
  foreach ($c in $cols) {
    $p = (G "view editor diff.point $side $line $c") -split ' '
    $x = [double]$p[0] - 2; Do-It "view editor diff.click $x $($p[1])"
    $w = G 'view editor diff.where'
    if ($w -notlike "$side ${line}:$c *") { "$side ${line}:$c -> $w" }
  }
  "$side $line at $($cols -join ' '): done"
}
Check 'word wrap: a click finds the character' {
  Round-Trip R 8 1, 2, 3, 40, 120, 200, 300, 400
  Round-Trip L 1408 1, 3, 90, 250, 500
  Do-It 'run diff.toggleInline'
  Round-Trip R 8 1, 2, 3, 40, 120, 200, 300, 400
  Do-It 'run diff.toggleInline'
}
Check 'word wrap: selecting across lines' {
  $a = (G 'view editor diff.point R 8 100') -split ' '
  $b = (G 'view editor diff.point R 9 5') -split ' '
  $a = (G 'view editor diff.point R 8 100') -split ' '
  $r = Do-It "view editor diff.drag $([double]$a[0] - 2) $($a[1]) $([double]$b[0] - 2) $($b[1])"; $r
  $s = G 'view editor diff.text'
  "$($s.Length) characters: $($s.Substring(0, 12)) ... $($s.Substring($s.Length - 12))"
}
Check 'word wrap: find and go to far places' {
  Pick (G 'view editor diff.find row 2999') @('total', 'cur', 'line', 'col', 'visible')
  Pick (G 'view editor diff.find row 1400') @('total', 'cur', 'line', 'col', 'visible')
  Do-It 'view editor diff.findclose'
  foreach ($n in 2500, 7, 1500) { (G "view editor diff.caret R $n 1") -replace ' row=\d+ top=\d+' }
}
Check 'word wrap: scrolling there and back' {
  Do-It 'view editor diff.key 36 ctrl'   # Ctrl+Home, Ctrl+End, Ctrl+Home
  Pick (G 'view editor diff.info') @('top', 'scrollY')
  $e = G 'view editor diff.key 35 ctrl' 'view editor diff.paint'
  $m = [regex]::Match($e[-1], 'scrollY=(\d+).* maxY=(\d+)'); 'at the end: ' + ($m.Groups[1].Value -eq $m.Groups[2].Value)
  Do-It 'view editor diff.goto 1500' 'view editor diff.paint'
  $t = (Pick (G 'view editor diff.info') 'scrollY', 'top')
  # wheel steps up through rows not seen yet and down again end where they began
  1..30 | ForEach-Object { Do-It 'view editor diff.wheel 1' }
  1..30 | ForEach-Object { Do-It 'view editor diff.wheel -1' }
  'back at the same row: ' + (($t -replace '.* ') -eq ((Pick (G 'view editor diff.info') 'scrollY', 'top') -replace '.* '))
  $top = Pick (G 'view editor diff.info') 'top'
  Do-It 'size 1100 700' 'view editor diff.paint'; $n = Pick (G 'view editor diff.info') 'top'   # (still wide enough for two columns)
  Do-It 'size 1280 820' 'run view.zoomIn' 'view editor diff.paint'; $z = Pick (G 'view editor diff.info') 'top'
  Do-It 'run view.zoomReset' 'dpi 144' 'view editor diff.paint'; $d = Pick (G 'view editor diff.info') 'top'
  Do-It 'dpi 96'
  "the same row at the top when narrower $($n -eq $top), larger $($z -eq $top), at another DPI $($d -eq $top)"
}
Check 'both are remembered' {
  Stop-Glance
  Start-Glance opts -keep
  Diff-Of 'text.txt'
  Pick (G 'view editor diff.info') @('wrap', 'space')
  Do-It 'run diff.toggleWordWrap' 'run diff.toggleIgnoreWhitespace'
  Pick (G 'view editor diff.info') @('wrap', 'space')
  (Read-Text 'app\glance.ini') -split "`r?`n" | Where-Object { $_ -match '^(ignoreWhitespace|wordWrap)=' }
}
Check 'ends' { Stop-Glance }
