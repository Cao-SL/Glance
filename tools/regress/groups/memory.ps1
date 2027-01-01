# Work that gets no memory: `mem fail 1 all` refuses every allocation of the threads that work beside the window,
# `mem ui 1 <n>` some of the window's own. Nothing ends, nothing goes on waiting, what is written is whole or as it was
# and is not reported as done; the same command works afterwards.
Copy-Item -Recurse (Join-Path $Here 'samples\cs') (Path 'ws')
$old = "needle one`nplain`n" * 40
foreach ($i in 1..3) { Write-Bytes "ws\text\f$i.txt" $old }
[IO.File]::WriteAllText((Path 'gitconfig'), "[user]`nname=t`nemail=t@example.com`n[core]`nautocrlf=false`n[init]`ndefaultBranch=main`n")
Git 'ws' @('init', '-q') | Out-Null; Git 'ws' @('add', '-A') | Out-Null; Git 'ws' @('commit', '-q', '-m', 'one') | Out-Null
Write-Bytes 'ws\text\f3.txt' ("first`n" + $old)
$cs = @(Get-ChildItem -Recurse (Path 'ws') -Filter *.cs | Sort-Object Length -Descending)[0].FullName.Substring((Path '').Length)
$text = (Read-Text $cs) -split "`n"
$line = 0..($text.Count - 1) | Where-Object { $text[$_] -match '^\s*(public|internal).*class (\w+)' } | Select-Object -First 1
$name = [regex]::Match($text[$line], 'class (\w+)').Groups[1].Value
Start-Glance ws "[layout]`nside=1`n[files]`nautoSave=off"
$r = Wait 'state' '(?m)^indexedFiles=[1-9]'
$r = Wait 'lang index wait 300' '^idle' 60
$r = Wait 'state' '(?m)^git=main changes=1'
function Status { @(State '^status=') }
function Said([string]$re) { $r = Wait 'state' "(?m)^status=.*$re"; if ($r -like 'TIMEOUT*') { $r } else { Status } }
$none = "`u{5185}`u{5B58}`u{4E0D}`u{8DB3}"
# what it answers without memory, then with
function Twice([scriptblock]$f) { Do-It 'mem fail 1 all'; & $f; Do-It 'mem off'; 'afterwards'; & $f }

Check 'search' {
  Do-It 'side 1' 'view search opts c' 'view search query needle'
  Twice { Do-It 'view search run'; ((Wait 'view search state' 'searching=0') -split "`n")[0] }
}
Check 'replace in all files: none is touched, and it says so' {
  Do-It 'view search showReplace 1' 'view search replace nadel'
  Twice {
    Do-It 'view search replaceAll'; ((Wait 'view search state' 'replacing=0') -split "`n")[0]
    foreach ($i in 1, 2) { "f$i $(if ((Read-Text "ws\text\f$i.txt") -ceq $old) { 'as it was' } elseif ((Read-Text "ws\text\f$i.txt") -ceq $old.Replace('needle', 'nadel')) { 'replaced' } else { 'half written' })" }
  }
  Git 'ws' @('checkout', '-q', '--', 'text/f1.txt', 'text/f2.txt') | Out-Null
  Write-Bytes 'ws\text\f3.txt' ("first`n" + $old)
}
Check 'references' {
  Open $cs "$($line + 1):$($text[$line].IndexOf('class ') + 8)"
  Do-It 'mem fail 1 all' 'run editor.findReferences'; Said $none
  Do-It 'mem off' 'run editor.findReferences'; (Wait 'view refs state' 'refs=[1-9].* busy=0') -split "`n" | Select-Object -First 1 | ForEach-Object { Pick $_ @('word', 'files', 'refs', 'busy') }
}
Check 'rename: nothing is changed' {
  Do-It 'mem fail 1 all'
  $r = G 'view search rename start RenamedThing'; (Wait 'view search rename last' '^(looking|asking|writing)' -not) -replace 'ms=\d+'
  Do-It 'mem off'
  "$(@(Get-ChildItem -Recurse (Path 'ws') -Filter *.cs | Where-Object { [IO.File]::ReadAllText($_.FullName) -match 'RenamedThing' }).Count) files changed"
}
Check 'staging' {
  Do-It 'mem fail 1 all' 'run git.stageAll'; Said $none; Git 'ws' @('status', '--porcelain', 'text/f3.txt')
  Do-It 'mem off' 'run git.stageAll'
  $t = [Diagnostics.Stopwatch]::StartNew()
  do { $s = "$(Git 'ws' @('status', '--porcelain', 'text/f3.txt'))"; Start-Sleep -Milliseconds 30 } while ($s -notlike 'M *' -and $t.Elapsed.TotalSeconds -lt 20 * $Slow)
  $s
}
Check 'the history of a file' {
  Open 'ws\text\f1.txt'
  Do-It 'mem fail 1 all' 'run git.fileHistory'; Said $none
  Do-It 'mem off' 'run git.fileHistory'; $r = Wait 'pick state' 'open=1'; if ($r -like 'TIMEOUT*') { $r }; Do-It 'key esc'
}
Check 'the window itself: unsaved text is saved at once' {
  Open 'ws\text\f2.txt'
  Do-It 'type unsaved_' 'mem ui 1 all'
  $r = G 'view editor find.query'; $r = G "open $(Path 'ws\text\f1.txt')"
  Do-It 'mem off'
  "lives: $($App.Running), $(if ((G 'mem state') -match 'ui=[1-9]') { 'it met it' } else { 'nothing was refused' })"
  @(Get-ChildItem -Recurse "$Run\app" -Filter '1.txt' | Where-Object { [IO.File]::ReadAllText($_.FullName).StartsWith('unsaved_') }).Count
}
Stop-Glance
