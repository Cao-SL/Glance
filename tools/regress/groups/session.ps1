# A second start: unsaved text comes back, tabs and groups too. The terminal. The file tree.
Write-Bytes 'work\a.txt' "one`ntwo`nthree`n"
Write-Bytes 'work\dos.txt' "one`r`ntwo`r`n"
Write-Bytes 'work\sub\b.c' "int b;`n"
Write-Bytes 'work\sub\deeper\c.c' "int c;`n"
Start-Glance work "[layout]`nside=0"

Check 'file tree' {
  Wait 'view explorer state' 'a\.txt'
  Do-It 'view explorer select sub/deeper/c.c'
  G 'view explorer state'
}
Check 'quick open' {
  $r = Wait 'state' '(?m)^indexedFiles=4\r?$'; if ($r -like 'TIMEOUT*') { $r }
  Do-It 'quick '
  $r = Wait 'pick state' 'open=1 pending=0'; if ($r -like 'TIMEOUT*') { $r }
  Do-It 'key esc'
  Do-It 'run workbench.quickOpen'
  $r = Wait 'pick state' 'open=1 pending=0'; if ($r -like 'TIMEOUT*') { $r }  # (a busy machine: the list may still be in the making)
  G 'pick enter dc'
  $r = Wait 'state' '(?m)^tab=\d+\.\d+ \*.*c\.c'; $r -split "`n" | Where-Object { $_ -match '^(tab|TIMEOUT)' }
  Do-It 'run editor.closeAll'
}
Check 'quick open: a file that comes while it says there is none' {
  Do-It 'quick later'
  $r = Wait 'pick state' 'open=1 pending=0'; G 'pick rows'
  Write-Bytes 'work\later.c' "int later;`n"
  Wait 'pick rows' 'later\.c'
  Do-It 'key esc'; Remove-Item (Path 'work\later.c')
  $r = Wait 'state' '(?m)^indexedFiles=4\r?$'; if ($r -like 'TIMEOUT*') { $r }
}
Check 'unsaved text in two groups, then Windows shuts down' {
  Open 'work\a.txt' '2'
  Do-It "type `u{672A}`u{4FDD}`u{5B58}_"
  Do-It 'run editor.split'
  Open 'work\sub\b.c'
  Open 'work\dos.txt' '3'
  Do-It 'type last'
  State '^(tab|activeGroup)='
  Kill-Glance -shutdown
  Same-Bytes 'work\a.txt' $utf8.GetBytes("one`ntwo`nthree`n")
}
Check 'all of it is back' {
  Start-Glance work -keep
  Wait 'state' '(?m)^tab=1\.\d .*dos\.txt.*dirty' | ForEach-Object { $_ -split "`n" | Where-Object { $_ -match '^(groups|activeGroup|tab|cursor|TIMEOUT)' } }
  G 'view editor conflict.text'
  Do-It 'text undo' 'run editor.closeGroup'
  Open 'work\a.txt'
  G 'view editor conflict.text'
}
Check 'undo a restored text, save the other' {
  Do-It 'text undo'
  State '^tab=.*a\.txt'
  Do-It 'text redo' 'run file.save'
  Same-Bytes 'work\a.txt' $utf8.GetBytes("one`n`u{672A}`u{4FDD}`u{5B58}_two`nthree`n")
}
$real = Path 'work\sub-real.txt'; Write-Bytes 'work\sub-real.txt' "real`n"
try { New-Item -ItemType SymbolicLink (Path 'work\link.txt') -Target $real -ErrorAction Stop | Out-Null; $needsLink = '' } catch { $needsLink = 'the right to make symbolic links' }
Check 'a symbolic link is saved to the file it leads to' {
  Open 'work\link.txt'
  Do-It 'type linked_' 'run file.save'
  $r = Wait 'state' '(?m)^tab=.*link\.txt.* dirty' -not; if ($r -like 'TIMEOUT*') { $r }
  Same-Bytes 'work\sub-real.txt' $utf8.GetBytes("linked_real`n")
  'still a link: ' + ((Get-Item (Path 'work\link.txt')).LinkType -eq 'SymbolicLink')
  Do-It 'run editor.close'
} $needsLink
Open 'work\a.txt' | Out-Null
Check 'a crash, and the file was changed since' {
  Do-It 'goto 1' 'type unsaved_'
  $dir = Path 'app\backups'
  for ($i = 0; $i -lt 400 * $Slow; $i++) {   # (written a while after the typing)
    if (Get-ChildItem -Recurse -File $dir -Filter *.txt -ErrorAction SilentlyContinue | Where-Object { (Read-Shared $_.FullName).Contains('unsaved_') }) { break }
    Start-Sleep -Milliseconds 50
  }
  Kill-Glance
  Write-Bytes 'work\a.txt' "written by another program`n"
  Start-Glance work -keep
  Wait 'state' '(?m)^tab=.*a\.txt.*dirty' | ForEach-Object { $_ -split "`n" | Where-Object { $_ -match '^(tab=.*a\.txt|TIMEOUT)' } }
  Open 'work\a.txt'
  G 'view editor conflict.text'
  Same-Bytes 'work\a.txt' $utf8.GetBytes("written by another program`n")
}
Check 'terminal' {
  Do-It 'run terminal.toggle'
  State '^panel='
  Do-It "term echo in the terminal> $(Path 'term.txt')"
  for ($i = 0; $i -lt 400 * $Slow -and -not ((Test-Path (Path 'term.txt')) -and (Get-Item (Path 'term.txt')).Length); $i++) { Start-Sleep -Milliseconds 50 }
  if (Test-Path (Path 'term.txt')) { (Read-Text 'term.txt').Trim() } else { 'NOTHING was run' }
  Do-It 'run terminal.new'
  State '^panel='
  Do-It 'run terminal.kill' 'run terminal.toggle'
  State '^panel='
}
Check 'closing with unsaved text asks' {
  Ask 'quit' 2
  Tab
  Do-It 'quit'   # and once more while it asks (closed from the taskbar): the question stays, nothing else happens
  for ($i = 0; $i -lt 200 * $Slow -and -not $App.Dialog(); $i++) { Start-Sleep -Milliseconds 25 }
  Ask 'quit' 2
  "runs: $($App.Running)"
  Tab
  Ask 'quit' 7
  Stop-Glance
  Same-Bytes 'work\a.txt' $utf8.GetBytes("written by another program`n")
}
Check 'what was not saved on purpose does not come back' {
  Start-Glance work -keep
  Wait 'state' '(?m)^tab=.*a\.txt' | ForEach-Object { $_ -split "`n" | Where-Object { $_ -match '^(tab=.*a\.txt|TIMEOUT)' } }
  Stop-Glance
}
