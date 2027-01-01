# Renamed files (in a commit, in the index, in the working tree), actions asked for while the file's version in the index
# is being read, and files with a CR of its own, which ends a line in the editor but not for git.
Make-Workspaces gitdetails
Start-Glance gitdetails "[layout]`nside=2"
$reading = "`u{6B63}`u{5728}`u{8BFB}`u{53D6}"
function Row([string]$path, [int]$group) {   # the row of a changed file: in the index 1, not staged 2
  foreach ($l in (G 'view scm state') -split "`n") { if ($l -match '^(\d+) change g(\d+) (.*)$' -and $Matches[3].EndsWith($path) -and $Matches[2] -eq $group) { return [int]$Matches[1] } }
  throw "no row for $path in group ${group}: $(G 'view scm state')"
}
# The comparison in front: its title, what stands above the sides, its numbers
function Shown([string]$name) {
  $r = Wait 'state' "(?m)^tab=\d+\.\d+ \*.*$([regex]::Escape($name)).* kind=diff"; if ($r -like 'TIMEOUT*') { $r }
  $i = Wait 'view editor diff.info' 'rows=[1-9].* loading=0'
  (Tab) -replace '^\S+ \*' -replace ' kind=.*'
  G 'view editor diff.labels'
  Pick $i @('hunks', 'added', 'removed')
}
function Cached([string[]]$paths) {   # what is staged, renames included
  $r = Wait 'view editor diff.hunkinfo' 'busy=0|^error'; if ($r -like 'TIMEOUT*') { $r }
  Git gitdetails (@('diff', '--cached', '-M', '-U0', '--no-color', '--') + $paths) | Where-Object { $_ -notmatch '^(diff|index|similarity|---|\+\+\+) ' }
}
function Status-Line { (State '^status=') -join '' }
# A place in a file in the editor, once its version in the index is there; then an action in the moment that is read again
function At-Line([string]$file, [string]$at) { Open "gitdetails\$file" $at; $r = Wait 'view editor git.picked' '^base=[23]'; if ($r -like 'TIMEOUT*') { $r } }
function Settled { $r = Wait 'view editor git.picked' '^base=[23] .* busy=0'; if ($r -like 'TIMEOUT*') { $r } }

Check 'a file renamed in the index' {
  $r = Wait 'view scm state' ' commit '; $r -split "`n" | Where-Object { $_ -match ' change ' }
  Do-It "view scm open $(Row 'gamma.txt' 1)"
  Shown 'gamma.txt'
  Do-It "view scm open $(Row 'c\same.txt' 1)"
  Shown 'same.txt'
}
Check 'unstage a change block and a line of a renamed file' {
  Do-It "view scm open $(Row 'gamma.txt' 1)"
  $r = Shown 'gamma.txt'
  G 'view editor diff.hunk unstage 0'
  Cached 'src/beta.txt', 'src/gamma.txt'
  $r = Wait 'view editor diff.info' 'hunks=1 .*loading=0'; if ($r -like 'TIMEOUT*') { $r }
  G 'view editor diff.select R 11 11' 'view editor diff.unstagelines'
  Cached 'src/beta.txt', 'src/gamma.txt'
  $r = Wait 'view editor diff.info' 'hunks=0 .*loading=0'; if ($r -like 'TIMEOUT*') { $r }
  Shown 'gamma.txt'
}
Check 'a file renamed in the working tree (git add -N)' {
  Do-It "view scm open $(Row 'd.txt' 2)"
  Shown 'd.txt'
  Ask 'view editor diff.hunk discard 0' 1
  $r = Wait 'view editor diff.info' 'hunks=1 .*loading=0'; if ($r -like 'TIMEOUT*') { $r }
  ((Read-Text 'gitdetails\d.txt') -split "`n")[0]
  G 'view editor diff.hunk stage 0'
  $r = Wait 'view editor diff.hunkinfo' 'busy=0'; if ($r -like 'TIMEOUT*') { $r }
  Git gitdetails show, ':d.txt' | Where-Object { $_ -match 'one|eight' }
  Git gitdetails status, '--short', '--', 'b.txt', 'd.txt'
}
Check 'the title follows the change' {
  Do-It "view scm open $(Row 'c\same.txt' 1)"
  $r = Shown 'same.txt'
  Git gitdetails reset, '-q', '--', 'a/same.txt' | Out-Null
  Do-It 'run git.refresh'
  $r = Wait 'view editor diff.labels' '^c/same\.txt'; if ($r -like 'TIMEOUT*') { $r }
  Shown 'same.txt'
  Do-It 'run editor.closeAll'
}
Check 'a file renamed in a commit' {
  $r = Wait 'view scm state' 'Alpha is beta'
  $row = [int][regex]::Match($r, '(?m)^(\d+) commit g3 \w+ Alpha is beta').Groups[1].Value
  Do-It "view scm open $row"
  $r = Wait 'view scm state' 'commitFile g3 .*beta\.txt'; if ($r -like 'TIMEOUT*') { $r }
  Do-It "view scm open $([regex]::Match($r, '(?m)^(\d+) commitFile g3 .*beta\.txt').Groups[1].Value)"
  Shown 'beta.txt'
  Do-It "view scm open $row"
  G 'view scm compare start' 'view scm compare mode committed'
  $r = Wait 'view scm compare state' 'mode=committed status=ok busy=0'
  G "view scm compare open $([regex]::Match($r, '(?m)^(\d+) .*beta\.txt').Groups[1].Value)"
  Shown 'beta.txt ('
  Do-It 'view scm compare off' 'run editor.closeAll'
}
Check 'the history of a renamed file' {
  Git gitdetails checkout, '-q', HEAD, '--', 'src/beta.txt' | Out-Null
  Do-It 'run git.refresh'
  Open 'gitdetails\src\beta.txt'
  Do-It 'run git.fileHistory'
  $r = Wait 'pick state' 'open=1 .*items=2'; if ($r -like 'TIMEOUT*') { $r }
  G 'pick enter Alpha'
  Shown 'beta.txt @'
  Open 'gitdetails\src\beta.txt'
  Do-It 'run compare.withRevision'
  $r = Wait 'pick state' 'open=1 .*items=[4-9]'; if ($r -like 'TIMEOUT*') { $r }
  G 'pick enter start'
  Shown '(start'
  Do-It 'run editor.closeAll'
}
Check 'stage while the index version is read' {
  At-Line 'plain.txt' '2'
  G 'view editor git.reload stagechange'
  $r = Wait 'state' '(?m)^status=.' ; Settled; Status-Line
  Git gitdetails diff, '--cached', '-U0', '--no-color', '--', 'plain.txt' | Where-Object { $_ -match '^[-+@]' }
}
Check 'the action is done where it was asked for' {
  At-Line 'plain.txt' '5'
  G 'view editor git.reload stagelines move'
  $r = Wait 'state' "(?m)^status=`u{5DF2}`u{6682}`u{5B58}"; Settled
  Git gitdetails diff, '--cached', '-U0', '--no-color', '--', 'plain.txt' | Where-Object { $_ -match '^[-+@]' }
  State '^cursor='
}
Check 'revert and go to a change while it is read' {
  At-Line 'plain.txt' '9'
  G 'view editor git.reload revertlines'
  $r = Wait 'view editor git.picked' '^base=2 dirty=1'; $r
  Do-It 'text undo'
  $r = Wait 'state' '(?m)^tab=.*\*plain.txt.* dirty' -not; if ($r -like 'TIMEOUT*') { $r }
  Do-It 'goto 9'
  G 'view editor git.reload revert'
  $r = Wait 'view editor git.picked' '^base=2 dirty=1'; $r
  Do-It 'text undo' 'goto 1'
  G 'view editor git.reload next'
  $r = Wait 'state' '(?m)^cursor=0: line=9'; if ($r -like 'TIMEOUT*') { $r }; Settled; Status-Line
}
Check 'not after the document changed' {
  Do-It 'goto 9'
  G 'view editor git.reload revertlines edit'
  $r = Wait 'state' "(?m)^status=`u{201C}"; Settled; Status-Line
  G 'view editor conflict.text'
  Do-It 'text undo'
}
Check 'a slow reading is announced' {
  Do-It 'goto 9'
  G 'view editor git.basedelay 1500' 'view editor git.reload stagechange'
  $r = Wait 'state' "(?m)^status=$reading"; Status-Line
  Do-It 'view editor git.basedelay 0'
  $r = Wait 'state' "(?m)^status=`u{5DF2}"; if ($r -like 'TIMEOUT*') { $r }; Status-Line; Settled
}
Check 'the reason when there is no index version' {
  Write-Bytes 'gitdetails\new.txt' "new`n"
  Do-It 'run git.refresh'
  $r = Wait 'view scm state' 'new\.txt'; if ($r -like 'TIMEOUT*') { $r }
  At-Line 'new.txt' '1'
  Do-It 'view editor git.stagechange'; Status-Line
  Write-Bytes 'outside.txt' "text`n"
  Open 'outside.txt'
  $r = Wait 'view editor git.picked' '^base=3'; Do-It 'view editor git.revertlines'; Status-Line
}
Check 'markers and blame count a lone CR as the editor does' {
  At-Line 'cr.txt' '4'
  $r = Wait 'view editor git.markers' '^\d'; $r
  Wait 'view editor git.picked' '^base=2'   # (git's version may be read again)
  Do-It 'run git.toggleBlame'
  Pick (Wait 'view editor blame.info' 'state=ready') @('lines', 'doclines')
  foreach ($l in 1..6) { "line ${l}: " + ((G "view editor blame.line $l") -replace '^hash=(\w{7}).* summary=(.*) file=.*', '$1 $2') }
  Do-It 'run git.toggleBlame'
}
Check 'stage and revert lines below a lone CR' {
  Do-It 'goto 4' 'view editor git.stagechange'
  $r = Wait 'state' "(?m)^status=`u{5DF2}`u{6682}`u{5B58}"; Settled
  Git gitdetails diff, '--cached', '-U0', '--no-color', '--', 'cr.txt' | Where-Object { $_ -match '^[-+@]' } | ForEach-Object { Show $_ }
  Do-It 'goto 6' 'run editor.revertChange'
  $r = Wait 'view editor git.picked' '^base=2 dirty=1'; if ($r -like 'TIMEOUT*') { $r }
  G 'view editor conflict.text'
  Do-It 'text undo'
  $r = Wait 'state' '(?m)^tab=.*\*cr.txt.* dirty' -not; if ($r -like 'TIMEOUT*') { $r }
  Do-It "view scm open $(Row 'cr.txt' 2)"
  Shown 'cr.txt'
  Do-It 'view editor diff.key 13'
  Open 'gitdetails\cr.txt'
  State '^cursor='
}
Check 'ends' { Stop-Glance }
Git gitdetails rm, '-q', 'src/beta.txt' | Out-Null
Git gitdetails add, 'src/gamma.txt' | Out-Null
Start-Glance gitdetails "[layout]`nside=2`n[diff]`nsideBySide=false"
Check 'a renamed file as unified text' {
  $r = Wait 'view scm state' 'change g1 .*gamma\.txt'; if ($r -like 'TIMEOUT*') { $r }
  Do-It "view scm open $(Row 'gamma.txt' 1)"
  $r = Wait 'state' '(?m)^tab=\d+\.\d+ \*.*gamma\.txt.* kind=diff'; if ($r -like 'TIMEOUT*') { $r }
  (Tab) -replace ' enc=.*'
  G 'view editor conflict.text'
}
Check 'ends again' { Stop-Glance }
