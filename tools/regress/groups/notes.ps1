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
  Do-It 'note send'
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
Stop-Glance
