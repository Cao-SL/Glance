# A merge stopped at two conflicts: the conflict editor, the banner, blame over several commits, finishing the merge.
Make-Workspaces merge
Start-Glance merge "[layout]`nside=2"
function Info { G 'view editor conflict.info' }

Check 'merge in progress' {
  (Wait 'state' '(?m)^git=main') -split "`n" | Where-Object { $_ -match '^git=' }
  (G 'view scm op') -replace ' banner=.*'
  Wait 'view scm state' ' commit '
}
Check 'two conflicts with their actions' {
  Open 'merge\shape.py'
  Wait 'view editor conflict.info' 'count=2'
  G 'view editor conflict.next' 'view editor conflict.next' 'view editor conflict.next' 'view editor conflict.prev'
}
Check 'blame beside the conflicts' {
  Do-It 'run git.toggleBlame'
  Pick (Wait 'view editor blame.info' 'state=ready') @('on', 'state', 'lines', 'doclines', 'runs', 'commits', 'error')
  foreach ($l in 1, 6, 9, 12, 13, 14, 25, 36) { "line ${l}: " + ((G "view editor blame.line $l") -replace ' margin=.*' -replace '(?<=date=)\S+ \S+(?= summary)', '<local time>') }
  Info
}
Check 'blame opens the commit of a line' {
  (G 'view editor blame.click 9') -replace ' entry=\d+'
  (Wait 'state' '(?m)^tab=\d+\.\d+ \*.*kind=diff') -split "`n" | Where-Object { $_ -match '^tab=' }
  Pick (Wait 'view editor diff.info' 'loading=0') @('hunks', 'added', 'removed')
  Do-It 'run editor.close'
  Do-It 'run git.toggleBlame'
  Pick (Wait 'view editor blame.info' 'on=0') @('on', 'state')
}
Check 'accept, undo, redo' {
  foreach ($w in 'current', 'incoming', 'both') {
    Do-It 'goto 13'
    "${w}: " + (G "view editor conflict.accept $w") + ' ' + (Info)
    G 'view editor conflict.text'
    Do-It 'view editor conflict.undo'
    "undone: " + (Info)
  }
  Do-It 'view editor conflict.redo'
  "redone: " + (Info)
  Do-It 'view editor conflict.undo'
}
Check 'accept, undo, accept again without moving the caret' {
  Do-It 'goto 13'
  foreach ($w in 'current', 'incoming', 'both') {
    "${w}: " + (G "view editor conflict.accept $w") + ' ' + (Info)
    Do-It 'view editor conflict.undo'
    "undone: " + (Info)
    State '^cursor='
  }
  'all:'
  Do-It 'view editor conflict.accept incoming all'; Info
  Do-It 'view editor conflict.undo'; Info; State '^cursor='
}
Check 'the actions above a conflict are clickable' {
  Do-It 'goto 1'
  G 'view editor conflict.hover 1 incoming' 'view editor conflict.click 1 incoming'
  Info
}
Check 'revert the file' {
  Do-It 'run file.revert'
  (Wait 'state' '(?m)^tab=\d+\.\d+ \*.* dirty' -not) -split "`n" | Where-Object { $_ -match '^tab=' }
  Info
}
Check 'accept all, save, continue the merge' {
  G 'view editor conflict.accept incoming all'
  Info
  Do-It 'run file.save'
  Show (Read-Text 'merge\shape.py')
  Git merge status, --short
  Ask 'view scm continue' 1
  $r = Wait 'view scm op' '^none'; $r
  Git merge log, '-2', '--format=%h %p %an %s'
  Git merge status, --short
}
Check 'accept a side without lines, undo, redo' {
  Write-Bytes 'empty.txt' "one`n<<<<<<< a`n=======`ntwo`n>>>>>>> b`nthree`n"
  Open 'empty.txt' '4'
  $r = Wait 'view editor conflict.info' 'count=1'; if ($r -like 'TIMEOUT*') { $r }
  foreach ($i in 1, 2) {
    G 'view editor conflict.accept current' 'view editor conflict.text'
    Do-It 'view editor conflict.undo'
    G 'view editor conflict.text'
    State '^cursor='
  }
  Do-It 'view editor conflict.redo'
  G 'view editor conflict.text'
  Do-It 'run file.revert'
}
Check 'ends' { Stop-Glance }
