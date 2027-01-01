# Search of the commits: by message, author, path, code, hash and date; words and regular expressions; refused input;
# results opened as in the history; the commit that brought in the selected code.
Make-Workspaces history
Write-Bytes 'history\docs\[id] odd.md' "one`n"
Git history @('add', '-A') | Out-Null
Git history @('commit', '-q', '-m', "--all is an option's name: 100% `"quoted`" a.b") | Out-Null
Start-Glance history "[layout]`nside=2`n[scm]`ntree=false`ngraphAllBranches=false"
$r = Wait 'view scm graph' 'busy=0 .*commits=[1-9]'; if ($r -like 'TIMEOUT*') { $r }
$who = "`u{4F5C}`u{8005}"; $file = "`u{6587}`u{4EF6}"; $code = "`u{4EE3}`u{7801}"; $hash = "`u{54C8}`u{5E0C}"; $from = "`u{4ECE}"; $to = "`u{5230}"
function Found { $r = Wait 'view scm searchstate' '^(done|failed|stopped|idle)'; $r }
function Find([string]$what) { Do-It "view scm search $what"; Found }

Check 'what is there' { Git history @('log', '--all', '--date=short', '--format=%h %ad %an %s') }
Check 'in the message' {
  Find 'port'
  'all of the words, in any order:'; Find 'guide the'
  'in quotes:'; Find '"the guide"'
  'nothing:'; Find 'no such words'
  'not options, not patterns:'; Find '--all'; Find '100%'; Find 'a.b'; Find 'a?b'; Find "o`"b"
}
Check 'upper and lower case, regular expressions' {
  Do-It 'view scm search PORT'; Found
  Do-It 'view scm searchopt case on'; Found
  Do-It 'view scm searchopt case off' 'view scm searchopt regex on'
  Find '^(port|rename) '
  'not a regular expression:'; Find '(port'
  Do-It 'view scm searchopt regex off'
  Find '(port'
}
Check 'author, file, code' {
  Find "${who}:bob"
  Find "author:`u{738B}`u{4E94}"
  Find "${file}:docs/"
  Find "${file}:DOCS\guide"
  Find "file:src/*.c ${who}`u{FF1A}ann"
  Find "file:[id]"
  Find "${code}:8080"
  Do-It 'view scm searchopt regex on'
  Find "${code}:port ?= ?[0-9]+"
  Do-It 'view scm searchopt regex off'
}
Check 'dates' {   # (days are those of this machine: the one commit of June was made at 10:00 UTC)
  Find "${from}:2024-06-01 ${to}:2024/6/1"
  Find "${to}:2024-04-15 ${who}:ann"
  Find "${from}:2024-02-01 ${to}:9999-12-31 ${who}:bob"
  Find "${from}:2024/3/40"
  Find "${from}:yesterday"
}
Check 'hash' {
  $h = (Git history @('rev-parse', 'HEAD~1'))
  Find "${hash}:$($h.Substring(0, 6))"
  'pasted:'; Find $h
  Find "${hash}:xyz"
  Find "${hash}:$($h.Substring(0, 6)) port"
  Find "${hash}:0000"
}
Check 'empty' {
  Do-It 'view scm searchclose' 'view scm search'; Found
  Do-It 'view scm searchkey enter'; Found
  Find "${who}:"
}
Check 'all branches' {
  Find "${who}:a"
  Do-It 'view scm allbranches 1'; Found
  Do-It 'view scm allbranches 0'; Found
}
Check 'a commit found is opened like one of the history' {
  $r = Find 'port 8080'; $r
  $row = [regex]::Match((G 'view scm state'), '(?m)^(\d+) commit g\d+ \w+ Port 8080').Groups[1].Value
  Do-It "view scm open $row"
  $r = Wait 'view scm state' 'commitFile'; if ($r -like 'TIMEOUT*') { $r }
  ($r -split "`n" | Where-Object { $_ -match ' (history|commit|commitFile) ' }) -replace '^\d+ '
  Do-It "view scm open $([regex]::Match($r, '(?m)^(\d+) commitFile').Groups[1].Value)"
  $r = Wait 'state' '(?m)^tab=\d+\.\d+ \*.*app\.ini.*kind=diff'; if ($r -like 'TIMEOUT*') { $r }
  (Tab) -replace ' enc=.*'
}
Check 'back to the history' {
  Do-It 'view scm searchkey esc'
  Wait 'view scm searchstate' 'no search'
  $r = Wait 'view scm graph' 'busy=0 .*commits=[1-9]'; Pick $r @('mode', 'commits', 'more')
}
Check 'the commit that brought in the selected code' {
  Open 'history\conf\app.ini'
  Do-It 'find port'
  Do-It 'run git.searchSelection'
  Found
  'nothing selected:'
  Do-It 'key esc' 'goto 1:1' 'run git.searchSelection'; State '^status='
}
Check 'stopped, replaced by another, ended with Esc while it runs' {
  G 'view scm searchdelay 60000' 'view scm search port'
  Do-It 'view scm searchstop'; Found
  Do-It 'view scm search guide'
  Do-It 'view scm searchdelay 0'
  Find 'port'
  Do-It 'view scm searchdelay 60000' 'view scm search guide' 'view scm searchkey esc'
  'the results before are gone with it:'; G 'view scm searchstate'
  Do-It 'view scm searchdelay 0'
}
Check 'another folder ends the search' {
  Do-It 'view scm search port'
  Make-Workspaces gitdetails
  Do-It "folder $(Path 'gitdetails')"
  $r = Wait 'state' '(?m)^root=.*gitdetails'; if ($r -like 'TIMEOUT*') { $r }
  Wait 'view scm searchstate' 'no search'
}
Check 'several lines of code, in a file with CRLF and in one with LF' {
  New-Item -ItemType Directory (Path 'lines') | Out-Null
  Git lines @('init', '-q') | Out-Null
  $code2 = "if (a[0] == '*' || b.c) {`n  d = `"x\`" + 1;`n}`n"
  foreach ($eol in 'crlf', 'lf') { Write-Bytes "lines\$eol.txt" $(if ($eol -eq 'lf') { "first`n" } else { "first`r`n" }) }
  Git lines @('add', '-A') | Out-Null; Git lines @('commit', '-q', '-m', 'First lines') | Out-Null
  foreach ($eol in 'crlf', 'lf') { $t = "first`n$code2"; Write-Bytes "lines\$eol.txt" $(if ($eol -eq 'lf') { $t } else { $t.Replace("`n", "`r`n") }) }
  Git lines @('add', '-A') | Out-Null; Git lines @('commit', '-q', '-m', 'The condition') | Out-Null
  foreach ($eol in 'crlf', 'lf') { [IO.File]::AppendAllText((Path "lines\$eol.txt"), $(if ($eol -eq 'lf') { "last`n" } else { "last`r`n" })) }
  Git lines @('commit', '-q', '-a', '-m', 'A last line') | Out-Null
  Do-It "folder $(Path 'lines')"
  $r = Wait 'state' '(?ms)^root=\S*\\lines\r?$.*^git=main changes=0 '; if ($r -like 'TIMEOUT*') { $r }
  foreach ($eol in 'crlf', 'lf') {
    Open "lines\$eol.txt"
    $n = (Read-Text "lines\$eol.txt").IndexOf('last')
    Do-It "text select $(if ($eol -eq 'lf') { 6 } else { 7 }) $n" 'run git.searchSelection'
    Found
  }
}
Check 'a branch without commits' {
  Git lines @('checkout', '-q', '--orphan', 'empty') | Out-Null
  Do-It 'run git.refresh' 'view scm searchclose'
  $r = Wait 'state' '(?m)^git=empty '; if ($r -like 'TIMEOUT*') { $r }
  Find 'condition'
  'in all branches:'; Do-It 'view scm allbranches 1'; Found
  Do-It 'view scm allbranches 0'
}
Stop-Glance
