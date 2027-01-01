# The change review: what other programs changed since the baseline or a checkpoint, binary and large files too; reverting
# gives back the very bytes. The size limit is 2 MB ([review] maxFileKB), so "large" files here are about 3 MB.
function Bin([int]$n, [int]$step) { $b = [byte[]]::new($n); for ($i = 0; $i -lt $n; $i++) { $b[$i] = ($i * $step + ($i -shr 8)) % 256 }; , $b }
function Text([string]$line, [int]$mb, [string]$eol = "`n") { ($line.PadRight(127) + $eol) * ($mb * 8192) }
function U([string]$s) { , $utf8.GetBytes($s) }
$script:Tick = 0
# Until everything written so far has been looked at: a file made after it is listed, and gone again after it is deleted.
function Settle([string]$ws) {
  $n = "tick$((++$script:Tick)).txt"
  Write-Bytes "$ws\$n" 'x'
  $r = Wait 'review state' "(?m)^A $n "; if ($r -like 'TIMEOUT*') { $r }
  Remove-Item -LiteralPath (Path "$ws\$n")
  $r = Wait 'review state' "(?m)^\w $n " -not; if ($r -like 'TIMEOUT*') { $r }
  $r = Wait 'review state' '^busy=0.* loading=0'; if ($r -like 'TIMEOUT*') { $r }
}
function Listed([string]$ws) { Settle $ws; (G 'review state') -split "`n" | Select-Object -Skip 1 }
function Seeded { $r = Wait 'review state' 'seeded=1'; if ($r -like 'TIMEOUT*') { $r } }
function Revert([string]$file) {
  $r = G "review revert $file"
  if ($r -eq 'ok pending') { $r = Wait 'state' '(?m)^status=(reverted|.*: )'; $r = ($r -split "`n" | Where-Object { $_ -match '^(status|TIMEOUT)' }) -replace '^status=reverted.*', 'ok' }
  if ($r -ne 'ok') { "${file}: $r" }
}
function Touch([string]$rel) { [IO.File]::SetLastWriteTime((Path $rel), [DateTime]::Now) }
function Base([string]$ws, [string]$file, [byte[]]$want) {   # what the hook for other views gives
  $r = G "review base $file"; if ($r -ne 'ok') { return "${file}: $r" }
  (Same-Bytes "$ws\$file.base" $want) -replace '\.base:', ' before:'
  Remove-Item -LiteralPath (Path "$ws\$file.base")
}

$pic = Bin 5000 7; $pic2 = Bin 6000 11; $pic3 = Bin 6000 13; $gone = Bin 3000 5
$big = Text '{"a": 1},' 3; $bigCrlf = Text '{"b": 1},' 3 "`r`n"; $big2 = Text '{"a": 2},' 4
[IO.File]::WriteAllText((Path 'gitconfig'), "[user]`n`tname = t`n`temail = t@example.com`n[init]`n`tdefaultBranch = main`n", $utf8)
[IO.Directory]::CreateDirectory((Path 'repo')) | Out-Null
Git repo @('init', '-q') | Out-Null
Git repo @('config', 'core.autocrlf', 'true') | Out-Null
Write-Bytes 'repo\.gitattributes' "keep.txt text eol=lf`n"
foreach ($f in @('pic.png', $pic), @('same.png', $pic), @('gone.bin', $gone), @('assets\in dir.bin', $gone), @('assets\deep\list.txt', "one`r`ntwo`r`n"), @('assets\lf.json', $big), @('big.json', $big), @('big-crlf.json', $bigCrlf),
  @('same.json', $bigCrlf), @('note.txt', "one`r`ntwo`r`n"), @('grows.txt', "small`r`n")) { Write-Bytes "repo\$($f[0])" $f[1] }
Git repo @('add', '-A') | Out-Null
Git repo @('commit', '-q', '-m', 'all') | Out-Null
Start-Glance repo "[layout]`nside=3"

Check 'binary and large files of a repository' {
  Seeded
  Write-Bytes 'repo\pic.png' $pic2
  Write-Bytes 'repo\big.json' $big2
  Write-Bytes 'repo\big-crlf.json' ($bigCrlf + "end`r`n")
  Write-Bytes 'repo\new.bin' $gone
  Write-Bytes 'repo\new.json' $big
  Remove-Item -LiteralPath (Path 'repo\gone.bin')
  Write-Bytes 'repo\same.png' $pic     # written again, but the same
  Touch 'repo\same.json'
  Listed repo
}
Check 'what they were before' {
  Base repo 'pic.png' $pic
  Base repo 'gone.bin' $gone
  Base repo 'big-crlf.json' (U $bigCrlf)
  Base repo 'new.bin' $gone
}
Check 'opening them' {
  Do-It 'review diff pic.png'
  $r = Wait 'state' '(?m)^tab=.*\*.*pic\.png'; ((Tab) -replace '^(\S+ \S+) .*?(kind=\S+).*', '$1 $2')
  Do-It 'review diff gone.bin'
  State '^status='
  Do-It 'review diff big.json'
  $r = Wait 'state' '(?m)^tab=.*\*.*big\.json(?!.* loading)'; ((Tab) -replace '^(\S+ \S+) .*?(kind=\S+).*', '$1 $2')
  Do-It 'run editor.closeAll'
}
Check 'reverted to the byte' {
  foreach ($f in 'pic.png', 'gone.bin', 'big.json', 'big-crlf.json', 'new.bin') { Revert $f }
  Listed repo
  Same-Bytes 'repo\pic.png' $pic
  Same-Bytes 'repo\gone.bin' $gone
  Same-Bytes 'repo\big.json' (U $big)
  Same-Bytes 'repo\big-crlf.json' (U $bigCrlf)
  "new.bin is there: $(Test-Path (Path 'repo\new.bin'))"
}
Check 'a folder of the repository deleted' {
  Remove-Item -Recurse -LiteralPath (Path 'repo\assets')
  Listed repo
  Revert 'assets\lf.json'; Revert 'assets\in dir.bin'; Revert 'assets\deep\list.txt'
  Same-Bytes 'repo\assets\in dir.bin' $gone
  Same-Bytes 'repo\assets\deep\list.txt' (U "one`r`ntwo`r`n")
  Same-Bytes 'repo\assets\lf.json' (U $big)   # a checkout would write CRLF
}
Check 'text becomes binary, small becomes large, and back' {
  Write-Bytes 'repo\note.txt' $pic3
  Write-Bytes 'repo\grows.txt' $big
  Write-Bytes 'repo\pic.png' "text now`r`n"
  Listed repo
  Revert 'note.txt'; Revert 'grows.txt'
  Same-Bytes 'repo\note.txt' (U "one`r`ntwo`r`n")
  Same-Bytes 'repo\grows.txt' (U "small`r`n")
  Listed repo
}
Check 'changed again after it was accepted: back to that, not to the commit' {
  Write-Bytes 'repo\pic.png' $pic2
  Write-Bytes 'repo\big.json' $big2
  Settle repo
  Do-It 'review checkpoint'
  Listed repo
  Write-Bytes 'repo\pic.png' $pic3
  Write-Bytes 'repo\big.json' ($big2 + 'x')
  Listed repo
  Revert 'pic.png'; Revert 'big.json'
  Same-Bytes 'repo\pic.png' $pic2
  Same-Bytes 'repo\big.json' (U $big2)
  Listed repo
}
Check 'all of it after a restart' {
  Write-Bytes 'repo\pic.png' $pic3
  Write-Bytes 'repo\note.txt' "one`r`n2`r`nthree`r`n"
  Remove-Item -LiteralPath (Path 'repo\big.json')
  Listed repo
  Stop-Glance
  Start-Glance repo -keep
  Seeded
  Listed repo
  Revert 'pic.png'; Revert 'big.json'
  Same-Bytes 'repo\pic.png' $pic2
  Same-Bytes 'repo\big.json' (U $big2)
}
Check 'the index of an older version, and what an older version reads' {
  Settle repo
  Stop-Glance
  $index = @(Get-ChildItem -Recurse -File (Path 'app\history') -Filter index.tsv)[0].FullName
  $lines = [IO.File]::ReadAllText($index, $utf8) -split "`n"
  $old = @($lines | Where-Object { $_ -match '^(checkpoint|b)\t' })
  $old -replace '^checkpoint\t\d+$', 'checkpoint <time>' -replace "`t[0-9a-f]{24}", ' <id>'
  [IO.File]::WriteAllText($index, ($old -join "`n") + "`n", $utf8)
  Start-Glance repo -keep
  Seeded
  Listed repo
  G 'review list'
  Revert 'note.txt'
  Same-Bytes 'repo\note.txt' (U "one`r`ntwo`r`n")
  Stop-Glance
}

# ---------------------------------------------------------------- without git
$t1 = "first`r`nsecond`r`n"
foreach ($f in @('a.bin', $pic), @('b.bin', $pic), @('same.bin', $pic), @('big.txt', $big), @('same.txt', $big), @('t.txt', $t1), @('sub\u.txt', "u`n")) { Write-Bytes "plain\$($f[0])" $f[1] }
Check 'a folder without git' {
  Start-Glance plain "[layout]`nside=3"
  Seeded
  Write-Bytes 'plain\a.bin' $pic2
  Remove-Item -LiteralPath (Path 'plain\b.bin')
  Write-Bytes 'plain\big.txt' $big2
  Write-Bytes 'plain\t.txt' "first`r`nother`r`n"
  Touch 'plain\same.bin'; Touch 'plain\same.txt'
  Write-Bytes 'plain\c.bin' $gone
  Listed plain
  foreach ($f in 'a.bin', 'b.bin', 'big.txt', 't.txt', 'c.bin') { Revert $f }
  Listed plain
  Same-Bytes 'plain\a.bin' $pic
  Same-Bytes 'plain\b.bin' $pic
  Same-Bytes 'plain\big.txt' (U $big)
  Same-Bytes 'plain\t.txt' (U $t1)
}
Check 'checkpoints: each round of work' {
  Do-It 'review new before round 1'
  Write-Bytes 'plain\t.txt' "round 1`r`n"
  Write-Bytes 'plain\a.bin' $pic2
  Settle plain
  Do-It 'review new before round 2'
  Write-Bytes 'plain\t.txt' "round 1`r`nround 2`r`n"
  Write-Bytes 'plain\sub\u.txt' "u2`n"
  Remove-Item -LiteralPath (Path 'plain\b.bin')
  Settle plain
  Do-It 'review new'
  Write-Bytes 'plain\a.bin' $pic3
  Settle plain
  G 'review list'
  foreach ($n in 1, 2, 3, 0) { Do-It "review use $n"; "-- $n"; Listed plain }
}
Check 'the diff is against the checkpoint' {
  Do-It 'review use 2' 'review diff t.txt'
  Pick (Wait 'view editor diff.info' 'rows=[1-9].* loading=0') @('rows', 'added', 'removed')
  Do-It 'review use 3' 'review diff t.txt'
  Pick (Wait 'view editor diff.info' 'rows=[1-9].* loading=0') @('rows', 'added', 'removed')
  @(State '^tab=.*t\.txt').Count
  Do-It 'run editor.closeAll'
}
Check 'accepting does not move a checkpoint' {
  Do-It 'review accept t.txt'
  Listed plain
  Do-It 'review use 0'
  Listed plain
}
Check 'back to a checkpoint' {
  Do-It 'review use 2'
  Settle plain
  foreach ($f in 't.txt', 'a.bin', 'b.bin', 'sub\u.txt') { Revert $f }
  Listed plain
  Same-Bytes 'plain\t.txt' (U "round 1`r`n")
  Same-Bytes 'plain\a.bin' $pic2
  Same-Bytes 'plain\b.bin' $pic
  Same-Bytes 'plain\sub\u.txt' (U "u`n")
  Do-It 'review use 0'
  Listed plain
}
Check 'checkpoints after a restart' {
  Write-Bytes 'plain\sub\u.txt' "u3`n"
  Settle plain
  Stop-Glance
  Start-Glance plain -keep
  Seeded
  G 'review list'
  Do-It 'review use 3'
  Listed plain
}
Check 'deleting one in between keeps the older ones right' {
  Do-It 'review drop 2'
  Settle plain
  G 'review list'
  Listed plain
  Revert 't.txt'; Revert 'a.bin'
  Same-Bytes 'plain\t.txt' (U $t1)
  Same-Bytes 'plain\a.bin' $pic
}
Check 'the list to choose from, and deleting with a question' {
  Settle plain
  Do-It 'run review.selectCheckpoint'
  (Wait 'review popup' '^open') -replace '\d\d:\d\d', '<time>'
  Do-It 'review popuppick 1'
  Settle plain
  G 'review list'
  (Ask 'run review.deleteCheckpoint' 2) -replace '\d\d:\d\d', '<time>'
  (Ask 'run review.deleteCheckpoint' 1) -replace '\d\d:\d\d', '<time>'
  Settle plain
  G 'review list'
  Do-It 'run review.newCheckpoint'
  Do-It "pick enter named here"
  Settle plain
  (State '^status=') -replace '\d\d:\d\d', '<time>'
  G 'review list'
}
Check 'accepting everything' {
  Write-Bytes 'plain\t.txt' "again`n"
  Settle plain
  Do-It 'review use 1' 'run review.acceptAll'
  Listed plain
  G 'review list'
}
Check 'reverting everything, with a question' {
  Write-Bytes 'plain\t.txt' "and again`n"
  Write-Bytes 'plain\a.bin' $pic2
  Write-Bytes 'plain\c.bin' $gone
  Settle plain
  Ask 'run review.revertAll' 2
  Same-Bytes 'plain\a.bin' $pic2
  Ask 'run review.revertAll' 1
  $r = Wait 'state' '(?m)^review=' -not; if ($r -like 'TIMEOUT*') { $r }
  Listed plain
  Same-Bytes 'plain\t.txt' (U "again`n")
  Same-Bytes 'plain\a.bin' $pic
  "c.bin is there: $(Test-Path (Path 'plain\c.bin'))"
}
Check 'a file and a folder in each other''s place' {
  Write-Bytes 'plain\file' "a file`n"
  Write-Bytes 'plain\dir\in.txt' "in a folder`n"
  Write-Bytes 'plain\dir\more\deep.txt' "deeper`n"
  Settle plain
  Do-It 'review checkpoint'
  Remove-Item -LiteralPath (Path 'plain\file')
  Write-Bytes 'plain\file\inner.txt' "x`n"
  Remove-Item -Recurse -LiteralPath (Path 'plain\dir')
  Write-Bytes 'plain\dir' "now a file`n"
  Listed plain
  Revert 'file'   # (not while the folder has something in it)
  Same-Bytes 'plain\file\inner.txt' (U "x`n")
  Ask 'run review.revertAll' 1
  $r = Wait 'state' '(?m)^review=' -not; if ($r -like 'TIMEOUT*') { $r }
  Listed plain
  Same-Bytes 'plain\file' (U "a file`n")
  Same-Bytes 'plain\dir\in.txt' (U "in a folder`n")
  Same-Bytes 'plain\dir\more\deep.txt' (U "deeper`n")
}
Check 'the checkpoint asked about is gone when the answer comes' {
  Do-It 'review new gone soon'
  Write-Bytes 'plain\t.txt' "since the checkpoint`n"
  Settle plain
  Do-It 'review accept t.txt'
  Write-Bytes 'plain\t.txt' "since it was accepted`n"
  Settle plain
  Do-It 'review use 1'
  Settle plain
  $App.Send('review askrevert t.txt', 500) | Out-Null   # (its question stays open)
  for ($i = 0; $i -lt 400 * $Slow -and -not $App.Dialog(); $i++) { Start-Sleep -Milliseconds 25 }
  Do-It 'review drop 1'
  Settle plain
  "answered: $($App.Press(1, ''))"
  $r = Wait 'state' '(?m)^status=.*t\.txt: '; ($r -split "`n") -match '^(status|TIMEOUT)'
  Same-Bytes 'plain\t.txt' (U "since it was accepted`n")
  Revert 't.txt'
}
Check 'the index cannot be read for a while' {
  Do-It 'review new kept'
  Write-Bytes 'plain\a.bin' $pic3
  Write-Bytes 'plain\t.txt' "after kept`n"
  Settle plain
  Stop-Glance
  $index = @(Get-ChildItem -Recurse -File (Path 'app\history') -Filter index.tsv | Where-Object { (Read-Text ([IO.Path]::GetRelativePath($Run, $_.FullName))) -match '\tkept\n' })[0].FullName
  $f = [IO.File]::Open($index, 'Open', 'Read', 'None')
  Start-Glance plain -keep
  Start-Sleep 1   # (however long: nothing may be lost)
  ((G 'review list') -split "`n")[0]
  $f.Dispose()
  Seeded
  $r = Wait 'review list' 'kept'; if ($r -like 'TIMEOUT*') { $r } else { ($r -split "`n")[0..1] }
  Do-It 'review use 1'
  Settle plain
  Revert 'a.bin'; Revert 't.txt'
  Same-Bytes 'plain\a.bin' $pic
  Same-Bytes 'plain\t.txt' (U "since the checkpoint`n")
  Do-It 'review use 0' 'review checkpoint'
}
Check 'the folder closed and opened again at once' {
  Do-It 'review new before closing'
  1..40 | ForEach-Object { Write-Bytes "plain\quick\q$_.txt" "$_`n" }
  Listed plain | Measure-Object | ForEach-Object { "listed: $($_.Count)" }
  1..5 | ForEach-Object { Do-It 'run file.closeFolder' "folder $(Path 'plain')" }
  Seeded
  $r = Wait 'review state' 'listed=40 '; if ($r -like 'TIMEOUT*') { $r }
  ((G 'review list') -split "`n")[0..1]
  Ask 'run review.revertAll' 1
  $r = Wait 'state' '(?m)^review=' -not; if ($r -like 'TIMEOUT*') { $r }
  "left: $(@(Get-ChildItem (Path 'plain\quick')).Count)"
}
Check 'the oldest checkpoint goes' {
  1..21 | ForEach-Object { Do-It "review new n$_" }
  Settle plain
  $r = (G 'review list') -split "`n"; "$($r.Count - 1) checkpoints, the oldest: $($r[-1])"
}
Check 'a program that writes all the time hides nothing' {
  $noise = Start-ThreadJob { param($f) while ($true) { [IO.File]::WriteAllText($f, [string][DateTime]::Now.Ticks); Start-Sleep -Milliseconds 15 } } -ArgumentList (Path 'plain\noise.log')
  Start-Sleep -Milliseconds 300   # (changes are coming in already when this one comes)
  Write-Bytes 'plain\quiet.txt' "once`n"
  $r = Wait 'review state' '(?m) quiet\.txt '
  "seen: $($r -notlike 'TIMEOUT*'), still writing: $($noise.State -eq 'Running')"
  $noise | Stop-Job -PassThru | Remove-Job
  Remove-Item (Path 'plain\noise.log'), (Path 'plain\quiet.txt')
  $r = Wait 'review state' '(?m) (noise\.log|quiet\.txt) ' -not; if ($r -like 'TIMEOUT*') { $r }
}
Check 'files over the limit are counted' {
  Stop-Glance
  Start-Glance plain "[layout]`nside=3`n[review]`nmaxFiles=10"
  Seeded
  1..13 | ForEach-Object { Write-Bytes "plain\many\m$_.txt" "$_`n" }
  $r = Wait 'review state' 'listed=10 pending=10 unlisted=3'; ($r -split "`n")[0] -replace 'seeded=\d '
  Do-It 'review checkpoint'
  $r = Wait 'review state' 'busy=0.* unlisted=0'; ($r -split "`n")[0] -replace 'seeded=\d '
}
Check 'no room for copies: still listed, and said so' {
  Stop-Glance
  Start-Glance plain "[layout]`nside=3`n[review]`nmaxCopyMB=0"
  Seeded
  Write-Bytes 'plain\a.bin' $pic3
  Write-Bytes 'plain\big.txt' ($big + 'more')
  Listed plain
  Revert 'a.bin'
  Same-Bytes 'plain\a.bin' $pic3
  Do-It 'review askrevert big.txt'
  State '^status='
  Do-It 'review diff big.txt'
  Ask 'run review.revertAll' 2
  Stop-Glance
}
