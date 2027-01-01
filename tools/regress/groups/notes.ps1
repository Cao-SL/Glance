# Review notes, going on to the next file with F7, "viewed" marks in a branch comparison. The notes' text goes into a
# terminal in one check; the clipboard is not used.
[IO.File]::WriteAllText((Path 'gitconfig'), "[user]`n`tname = Tester`n`temail = tester@example.com`n[init]`n`tdefaultBranch = main`n[core]`n`tautocrlf = false`n", $utf8)
function Lines([string]$word, [hashtable]$change = @{}, [int]$n = 60) { ((1..$n | ForEach-Object { if ($change.ContainsKey($_)) { $change[$_] } else { "$word line $_" } }) -join "`n") + "`n" }
Write-Bytes 'ws\alpha.txt' (Lines alpha)
Write-Bytes 'ws\beta.txt' (Lines beta)
Write-Bytes 'ws\sub\delta.js' (Lines '// delta')
Write-Bytes 'ws\zeta.txt' (Lines zeta)
Git ws init, '-q' | Out-Null
Git ws add, '.' | Out-Null
Git ws commit, '-qm', 'Start' | Out-Null
Git ws switch, '-qc', 'work' | Out-Null
Write-Bytes 'ws\zeta.txt' (Lines zeta @{ 5 = 'zeta line five' })
Git ws commit, '-qam', 'Zeta' | Out-Null
Write-Bytes 'ws\alpha.txt' (Lines alpha @{ 3 = 'alpha line three'; 50 = 'alpha line fifty' })
Write-Bytes 'ws\beta.txt' (Lines beta @{ 10 = 'beta line ten' })
Write-Bytes 'ws\sub\delta.js' (Lines '// delta' @{ 20 = 'let twenty = 20;'; 21 = 'let one = 1;' })
Start-Glance ws "[layout]`nside=2`n[scm]`ntree=false"

function Now { ((Tab) -replace '^\S+ \*?' -replace ' kind=.*') + ' ' + (Pick (Wait 'view editor diff.info' 'rows=[1-9].* loading=0') @('hunks', 'cur')) }
function Shows([string]$name) { $r = Wait 'state' "(?m)^tab=\d+\.\d+ \*(\(preview\))?$([regex]::Escape($name)).* kind=diff"; if ($r -like 'TIMEOUT*') { $r } }
function Said { (State '^status=') -join '' }

Check 'F7 goes on to the next file of the Git changes' {
  $r = Wait 'view scm state' 'change g2 .*delta'; if ($r -like 'TIMEOUT*') { $r }
  $row = [regex]::Match($r, '(?m)^(\d+) change g2 .*alpha\.txt').Groups[1].Value
  Do-It "view scm open $row"; Shows 'alpha.txt'; Now
  Do-It 'run diff.nextChange'; Now
  Do-It 'run diff.nextChange'; Now; Said
  Do-It 'run diff.nextChange'; Shows 'beta.txt'; Now
  Do-It 'run diff.nextChange' 'run diff.nextChange'; Shows 'delta.js'; Now
  Do-It 'run diff.nextChange'; Now; Said
}
Check 'Shift+F7 goes back to the last change of the file before' {
  Do-It 'run diff.previousChange' 'run diff.previousChange'; Shows 'beta.txt'; Now
  Do-It 'run diff.previousChange' 'run diff.previousChange'; Shows 'alpha.txt'; Now
}
Check 'notes in a comparison' {
  G 'view editor diff.select R 50 50' 'note add First\nin two lines'
  G 'view editor diff.select L 3 3' 'note add About the removed line'
  G 'view editor diff.notes'
}
Check 'notes in the editor' {
  Open 'ws\sub\delta.js' '20:1'
  G 'note add Use one declaration' 'note tip 20'
  'none on 22: ' + (G 'note tip 22')
}
Check 'a note follows its lines' {
  Write-Bytes 'ws\alpha.txt' ("new`nlines`n" + (Lines alpha @{ 3 = 'alpha line three'; 50 = 'alpha line fifty' }))
  Write-Bytes 'ws\sub\delta.js' (Lines '// delta' @{ 20 = 'const twenty = 20;' })
  $r = Wait 'note state' 'delta\.js:20 gone'; $r
}
Check 'the notes as Markdown' { G 'note md' }
Check 'the list of notes' {
  G 'note list' 'note close'
}
Check 'edit and remove a note' {
  G 'note edit 0 Changed text' 'note edit 1 '
}
Check 'the notes go into the terminal once' {
  Do-It 'note send'; Said  # (no terminal: a shell just started would run them line by line)
  Ask 'note send' 7; Said  # (a shell is running)
  (G 'note state') -split "`n" | Select-Object -First 1
  Write-Bytes 'asks.txt' "$([char]27)[?2004h"  # (what an assistant prints: it wants a paste marked as one)
  Do-It "view terminal print $(Path 'asks.txt')" 'note send'
  State '^panel='
  G 'note state' 'note md' 'note clearsent'
  Do-It 'run terminal.kill' 'run terminal.toggle'
}
Check 'notes survive a restart' {
  Open 'ws\beta.txt' '10:1'
  G 'note add Kept'
  Stop-Glance
  Start-Glance ws -keep
  $r = Wait 'state' '(?m)^git=work'; if ($r -like 'TIMEOUT*') { $r }
  G 'note state'
}
Check 'a note in an open file moves with the edits, among equal lines too' {
  Write-Bytes 'ws\equal.txt' (("same`n" * 30) + "end`n")
  Open 'ws\equal.txt' '10:1'
  G 'note add On the tenth' | Out-Null
  Do-It 'goto 1:1' 'key enter' 'key enter'
  (G 'note state') -split "`n" | Where-Object { $_ -match 'equal' }
  Do-It 'goto 5:1'
  G 'note add Another' | Out-Null
  'on 12: ' + (G 'note tip 12')
  Do-It 'goto 12:1' 'type not_'
  'while its line is edited: ' + (G 'note tip 12')
  Do-It 'run file.revert'
  $r = Wait 'state' '(?m)^tab=.*\*.* dirty' -not; if ($r -like 'TIMEOUT*') { $r }
}
Check 'a file that got much shorter, a line of 40000 characters, control characters' {
  Write-Bytes 'ws\short.txt' ("one`ntwo`n" + ('x' * 40000) + "`n" + "three $([char]0x9B)201~ $([char]27)[201~ four`n" + (Lines filler) + "the last`n")
  Open 'ws\short.txt' '65:1'; G 'note add Last' | Out-Null
  Do-It 'goto 3:1'; G 'note add Long' | Out-Null
  'long: ' + (G 'note tip 3')
  Do-It 'goto 4:1'; G 'note add Controls' | Out-Null
  (G 'note md') -split "`n" | Where-Object { $_ -match 'three' } | ForEach-Object { Show $_; "control characters: $([regex]::Matches($_, '[\x00-\x1f\x7f-\x9f]').Count)" }
  Do-It 'run editor.close'
  Write-Bytes 'ws\short.txt' ("one`nthe last`n" + ('x' * 40000) + "`n")
  (G 'note state') -split "`n" | Where-Object { $_ -match 'short' }
}
$store = (Get-ChildItem (Path 'app\notes') -Filter *.txt).FullName
Check 'another window writes the notes, a list made before still works' {
  Do-It 'note list'
  $more = "n`t1`t2`t2`t0`t5`t$((Path 'ws\zeta.txt').Replace('\', '\\'))`tzeta line 2`tFrom another window`n"
  [IO.File]::WriteAllText($store, [IO.File]::ReadAllText($store, $utf8) + $more, $utf8)
  (G 'note state') -split "`n" | Where-Object { $_ -match 'zeta|count' }
  (G 'note remove 2') -split "`n" | Where-Object { $_ -match 'beta|count' }  # (the one of beta.txt)
  Do-It 'note close'
}
Check 'the notes cannot be read for a moment, damaged lines' {
  $was = [IO.File]::ReadAllText($store, $utf8)
  $f = [IO.File]::Open($store, 'Open', 'ReadWrite', 'None')
  $f.SetLength(0); $b = $utf8.GetBytes($was + "n`t1`nn`tx`ty`tz`nnothing`n$([char]0)`tn`n"); $f.Write($b, 0, $b.Length); $f.Flush()
  Open 'ws\beta.txt' '20:1'
  $r = G 'note add While it is locked'; ($r -split "`n")[0]; Said
  $f.Dispose()
  (G 'note state') -split "`n" | Where-Object { $_ -match 'count|beta|zeta' }
  G 'note add And after' | Out-Null
  $t = [IO.File]::ReadAllText($store, $utf8); "in the file: $(@('While it is locked', 'And after', 'From another window' | Where-Object { $t.Contains($_) }) -join ', ')"
}
Check 'a file renamed in Glance takes its notes along' {
  Open 'ws\equal.txt'
  $r = Wait 'view explorer rename equal.txt|moved.txt' '^ok'; if ($r -like 'TIMEOUT*') { $r }   # (the tree shows a new file a moment later)
  $r = Wait 'state' '(?m)^tab=.*moved\.txt'; if ($r -like 'TIMEOUT*') { $r }
  (G 'note state') -split "`n" | Where-Object { $_ -match 'equal|moved' }
  'tip: ' + (G 'note tip 12')
}
Remove-Item (Path 'ws\moved.txt'), (Path 'ws\short.txt')
function Compared { (Wait 'view scm compare state' 'status=ok busy=0(.|\n)*zeta') -split "`n" | Where-Object { $_ -match '^\d+ [A-Z] ' } | ForEach-Object { $_ -replace '^\d+ ' } }
function Compare-Row([string]$file) { [regex]::Match((G 'view scm compare state'), "(?m)^(\d+) [A-Z] .*$file").Groups[1].Value }
Check 'viewed marks in a branch comparison' {
  G 'view scm compare main'
  Compared
  G "view scm compare do $(Compare-Row 'beta\.txt') viewed" "view scm compare do $(Compare-Row 'zeta\.txt') viewed" | Out-Null
  $r = Wait 'view scm compare state' 'viewed beta(.|\n)*viewed zeta'; if ($r -like 'TIMEOUT*') { $r }; 'marked:'
  Compared
}
Check 'staging and committing keep a mark, a change takes it away' {
  Git ws add, 'beta.txt' | Out-Null
  Git ws commit, '-qm', 'Beta' | Out-Null
  $r = Wait 'state' '(?m)^git='; Wait 'view scm compare state' 'ahead=2' | Out-Null
  Compared
  Write-Bytes 'ws\beta.txt' (Lines beta @{ 10 = 'beta line 10!!' })
  Wait 'view scm compare state' 'changed-since-viewed' | Out-Null
  Compared
}
Check 'what a screen reader is told' {
  G 'uia side' | ForEach-Object { $_ -split "`n" | Where-Object { $_ -match 'beta\.txt|main 比较' } }
  Do-It "view scm compare open $(Compare-Row 'zeta\.txt')"; Shows 'zeta.txt'
  (Wait 'uia diff' 'zeta line five') -split "`n" | Where-Object { $_ -match 'five|line 5\b|F7|\[' }
  (G 'uia activity') -replace ' \d+\]', ']'  # (the counts come in when they are ready)
}
Check 'marking goes on to the next file not viewed' {
  Do-It "view scm compare open $(Compare-Row 'alpha\.txt')"; Shows 'alpha.txt'
  Do-It 'run diff.markViewed'; Shows 'beta.txt'; Now
  Do-It 'run diff.markViewed'; Shows 'delta.js'; Now
  Do-It 'run diff.markViewed'
  Wait 'view scm compare state' 'viewed sub.delta' | Out-Null
  Compared; Said
}
Check 'F7 passes over a file that cannot be opened' {
  Write-Bytes 'ws\big.txt' ('0123456789abcdef' * 2200000)  # (over the 32 MB a comparison takes)
  $r = Wait 'view scm compare state' '(?m)^\d+ A .*big\.txt'; if ($r -like 'TIMEOUT*') { $r }
  Do-It "view scm compare do $(Compare-Row 'delta') viewed" "view scm compare open $(Compare-Row 'beta\.txt')"; Shows 'beta.txt'; Now
  Do-It 'run diff.nextChange'; Said
  Do-It 'run diff.nextChange'
  Wait 'state' '(?m)^status=.*big\.txt.*MB' | ForEach-Object { if ($_ -like 'TIMEOUT*') { $_ } }; Now
  Do-It 'run diff.nextChange'; Said
  Do-It 'run diff.nextChange'; Shows 'delta.js'; Now
}
Check 'unsaved text comes back, the note is on its line' {
  Open 'ws\beta.txt' '1:1'
  Do-It 'key enter' 'key enter'
  'before: ' + (G 'note tip 22')
  Kill-Glance -shutdown
  Start-Glance ws -keep
  $r = Wait 'state' '(?m)^tab=.*beta\.txt.* dirty'; if ($r -like 'TIMEOUT*') { $r }
  Open 'ws\beta.txt'
  'line 22: ' + (G 'note tip 22'); 'line 1: ' + (G 'note tip 1')
  Do-It 'run file.revert'
}
Stop-Glance
