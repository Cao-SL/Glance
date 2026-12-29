# Commit history (graph, a commit's files as a tree and as a list), branch comparison, stashes.
Make-Workspaces history
Start-Glance history "[layout]`nside=2`n[scm]`ntree=true"
function Commit-Row([string]$subject) {
  foreach ($l in (G 'view scm state') -split "`n") { if ($l -match '^(\d+) commit g\d+ \w+ (.*)$' -and $Matches[2] -ceq $subject) { return [int]$Matches[1] } }
  throw "no commit '$subject': $(G 'view scm state')"
}
# The rows of the opened commit only
function Files-Of([string]$subject) { $on = $false; foreach ($l in (G 'view scm state') -split "`n") { if ($l -match '^\d+ commit g') { $on = $l.EndsWith(" $subject") }; if ($on) { $l } } }

Check 'graph of the current branch' {
  $r = Wait 'view scm graph' 'busy=0 .*commits=[1-9](.|\n)* out '
  ($r -replace 'applyMs=\d+ ' -replace '(?m)^\d+ (?=commit )' -replace '(?<=commit \w{7})\w{33}').Split("`n") | ForEach-Object { [regex]::Replace($_, '(?<= p=)\S+', { ($args[0].Value -split ',' | ForEach-Object { $_.Substring(0, 7) }) -join ',' }) }
}
Check 'graph of all branches' {
  G 'view scm allbranches 1'
  $r = Wait 'view scm graph' 'mode=all loaded=1 busy=0(.|\n)* out '
  ($r -replace 'applyMs=\d+ ' -replace '(?m)^\d+ (?=commit )' -replace '(?<=commit \w{7})\w{33}').Split("`n") | ForEach-Object { [regex]::Replace($_, '(?<= p=)\S+', { ($args[0].Value -split ',' | ForEach-Object { $_.Substring(0, 7) }) -join ',' }) }
  G 'view scm allbranches 0'
  $r = Wait 'view scm graph' 'mode=current loaded=1 busy=0'; if ($r -like 'TIMEOUT*') { $r }
}
Check "a commit's files as a tree" {
  Do-It "view scm open $(Commit-Row 'Project skeleton')"
  $r = Wait 'view scm state' 'main\.c'; if ($r -like 'TIMEOUT*') { $r }
  Files-Of 'Project skeleton' | ForEach-Object { $_ -replace '^\d+ ' }
  'a folder closed:'
  $row = [int]((Files-Of 'Project skeleton' | Where-Object { $_ -match 'commitFolder .*util|commitFolder .*app' } | Select-Object -Last 1) -replace ' .*')
  Do-It "view scm open $row"
  Files-Of 'Project skeleton' | ForEach-Object { $_ -replace '^\d+ ' }
  Do-It "view scm open $row"
}
Check "a commit's files as a list" {
  Do-It 'run scm.viewAsList'
  Files-Of 'Project skeleton' | ForEach-Object { $_ -replace '^\d+ ' }
  Do-It "view scm open $(Commit-Row 'Rename the guide')"
  $r = Wait 'view scm state' 'manual\.md'; if ($r -like 'TIMEOUT*') { $r }
  Files-Of 'Rename the guide' | ForEach-Object { $_ -replace '^\d+ ' }
}
Check 'diff of a file in a commit' {
  Do-It "view scm open $(Commit-Row 'Port 8080')"
  $r = Wait 'view scm state' 'M conf\\app\.ini'; if ($r -like 'TIMEOUT*') { $r }
  $row = [int]((Files-Of 'Port 8080' | Where-Object { $_ -match 'app\.ini' }) -replace ' .*')
  Do-It "view scm open $row"
  $r = Wait 'state' '(?m)^tab=\d+\.\d+ \*.*app\.ini.*kind=diff'; if ($r -like 'TIMEOUT*') { $r }
  (Tab) -replace ' enc=.*'
  Pick (Wait 'view editor diff.info' 'rows=[1-9].* loading=0') @('rows', 'hunks', 'added', 'removed')
  Do-It 'view editor diff.selectall'; G 'view editor diff.text'
  G 'view editor diff.hunkinfo' | ForEach-Object { Pick $_ @('kind', 'can') }
  Do-It 'run editor.closeAll'
}
Check 'menu of a commit' { (G "view scm menu $(Commit-Row "Merge branch 'hotfix'")") -replace '(?m)^(\s*)\d+ ', '$1' }
Check 'compare with a branch, including the working tree' {
  Write-Bytes 'history\README.md' "# Demo`n`nA small program.`nChanged, not committed.`n"
  Write-Bytes 'history\new.txt' "not tracked`n"
  Do-It 'run git.refresh'
  $r = Wait 'state' '(?m)^git=main changes=2'; if ($r -like 'TIMEOUT*') { $r }
  G 'view scm compare wip'
  $r = Wait 'view scm compare state' 'status=ok busy=0(.|\n)*untracked'
  $r -replace '(?m)^ms=.*\n' -replace '(?m)^\d+ (?=[AMDR] )' -replace '(?<=\b(base|head)=\w{7})\w{33}'
}
Check 'compare with a branch, committed only' {
  G 'view scm compare mode committed'
  $r = Wait 'view scm compare state' 'mode=committed status=ok busy=0'
  $r -replace '(?m)^ms=.*\n' -replace '(?m)^\d+ (?=[AMDR] )' -replace '(?<=\b(base|head)=\w{7})\w{33}'
  $row = [int](($r -split "`n" | Where-Object { $_ -match 'wip\.c|README' } | Select-Object -First 1) -replace ' .*')
  G "view scm compare open $row"
  $r = Wait 'state' '(?m)^tab=\d+\.\d+ \*.*kind=diff'; if ($r -like 'TIMEOUT*') { $r }
  (Tab) -replace ' enc=.*'
  Pick (Wait 'view editor diff.info' 'rows=[1-9].* loading=0') @('hunks', 'added', 'removed')
  Do-It 'run editor.closeAll'
  G 'view scm compare off' 'view scm compare state'
}
Check 'make a stash' {
  Ask 'run git.stash' 1 "`u{4E24}`u{4E2A}`u{6587}`u{4EF6}"
  $r = Wait 'state' '(?m)^git=main changes=0'; if ($r -like 'TIMEOUT*') { $r }
  Git history stash, list, '--format=%gd %gs'
  Git history status, '--short'
}
Check 'stash list, apply' {
  Do-It 'run git.stashApply'
  $r = Wait 'pick state' 'open=1 .*items=2'; if ($r -like 'TIMEOUT*') { $r }
  G 'pick rows'
  G "pick enter port"
  $r = Wait 'state' '(?m)^git=main changes=1'; if ($r -like 'TIMEOUT*') { $r }
  Git history diff, '-U0', '--no-color'
  Git history stash, list, '--format=%gd %gs'
}
Check 'stash pop' {
  Do-It 'run git.stashPop'
  $r = Wait 'pick state' 'open=1 .*items=2'; if ($r -like 'TIMEOUT*') { $r }
  G 'pick enter '
  $r = Wait 'state' "(?m)^status=`u{5DF2}`u{6062}`u{590D}"; ($r -split "`n" | Where-Object { $_ -match '^(status=|TIMEOUT)' })
  $r = Wait 'state' '(?m)^git=main changes=3'; if ($r -like 'TIMEOUT*') { $r }
  Git history status, '--short'
  Git history stash, list, '--format=%gd %gs'
}
Check 'drop a stash (asks)' {
  Do-It 'run git.stashDrop'
  $r = Wait 'pick state' 'open=1 .*items=1'; if ($r -like 'TIMEOUT*') { $r }
  Ask 'pick enter ' 1
  $r = Wait 'state' "(?m)^status=`u{5DF2}`u{5220}`u{9664}"; ($r -split "`n" | Where-Object { $_ -match '^(status=|TIMEOUT)' })
  Git history stash, list
}
Check 'ends' { Stop-Glance }
