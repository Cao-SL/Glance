# The list of changes, the diff view, and staging / unstaging / discarding files, change blocks and lines. What git
# then has in the index is part of the output; files are compared byte by byte.
Make-Workspaces changes
Start-Glance changes "[layout]`nside=2`n[scm]`ntree=true"
$cn = "`u{4E2D}`u{6587} `u{6587}`u{4EF6}.txt"
function Row([string]$path, [int]$group = -1) {   # the row of a changed file: in the index 1, not staged 2
  foreach ($l in (G 'view scm state') -split "`n") {
    if ($l -match '^(\d+) change g(\d+) (.*)$' -and $Matches[3].EndsWith($path) -and ($group -lt 0 -or $Matches[2] -eq $group)) { return [int]$Matches[1] }
  }
  throw "no row for $path in group ${group}: $(G 'view scm state')"
}
function Diff-Of([string]$path, [int]$group) {
  Do-It "view scm open $(Row $path $group)"
  $name = [regex]::Escape([IO.Path]::GetFileName($path))
  $r = Wait 'state' "(?m)^tab=\d+\.\d+ \*(\(preview\))?$name.* kind=diff"; if ($r -like 'TIMEOUT*') { $r }
  Pick (Wait 'view editor diff.info' 'rows=[1-9].* loading=0') @('rows', 'hunks', 'added', 'removed', 'identical', 'eolOnly')
}
function Hunks { (G 'view editor diff.hunkinfo') -replace ' (hover|strip|gutter\d|btn\d)=\S+' -replace ' busy=\d' }
# git's index after the action is through
function Index([string[]]$paths) {
  $r = Wait 'view editor diff.hunkinfo' 'busy=0|^error'; if ($r -like 'TIMEOUT*') { $r }
  Git changes (@('diff', '--cached', '-U0', '--no-color', '--') + $paths) | Where-Object { $_ -notmatch '^(diff|---|\+\+\+) ' }
}

Check 'changes as a tree' {
  Wait 'view scm state' ' commit '
  State '^git='
}
Check 'changes as a list' {
  Do-It 'run scm.viewAsList'
  (Wait 'view scm state' ' folder ' -not) -split "`n" | Where-Object { $_ -match ' (change|group|folder) ' }
}
Check 'diff of a staged change block' {
  Diff-Of 'src\math.c' 1
  Tab
  Hunks
  'inline=0', 'inline=1' | ForEach-Object { Do-It 'run diff.toggleInline'; Pick (G 'view editor diff.info') @('rows', 'inline') }
}
Check 'find in a diff' {
  Pick (G 'view editor diff.find int') @('open', 'on', 'query', 'total', 'cur', 'old', 'new')
  Pick (G 'view editor diff.findnext') @('cur', 'line', 'col')
  Pick (G 'view editor diff.findopts word case') @('case', 'word', 'total')
  Pick (G 'view editor diff.find return') @('total', 'cur', 'line')
  Do-It 'view editor diff.findclose'
  Pick (G 'view editor diff.findinfo') @('open')
}
Check 'diffs of the other files' {
  foreach ($f in @('src\math.c', 2), @('crlf.txt', 2), @('gbk.txt', 2), @($cn, 2), @('README.md', 2), @('gone.txt', 2), @('gone-staged.txt', 1), @('staged-new.txt', 1)) {
    "$($f[0]) ($(if ($f[1] -eq 1) { 'staged' } else { 'worktree' })): " + (Diff-Of $f[0] $f[1])
    if ($f[0] -in 'gbk.txt', 'crlf.txt', $cn) { Do-It 'view editor diff.selectall'; '  ' + (G 'view editor diff.text'); '  ' + ((Tab) -replace '.* (?=kind=)' -replace ' eol=.*') }
  }
}
Check 'an untracked file opens as text' {
  Do-It "view scm open $(Row 'gen\f1.txt' 2)"
  $r = Wait 'state' '(?m)^tab=\d+\.\d+ \*(\(preview\))?f1\.txt'; if ($r -like 'TIMEOUT*') { $r }
  Tab
}
Check 'stage a change block' {
  Diff-Of 'src\calc.c' 2
  Hunks
  G 'view editor diff.hunk stage 0'
  Index 'src/calc.c'
  Pick (Wait 'view editor diff.info' 'hunks=2 .*loading=0') @('hunks', 'added', 'removed')
}
Check 'stage single lines' {
  G 'view editor diff.select R 22 22' 'view editor diff.picked' 'view editor diff.stagelines'
  Index 'src/calc.c'
}
Check 'unstage lines and a change block' {
  $r = Wait 'view scm state' 'change g1 .*calc\.c'; if ($r -like 'TIMEOUT*') { $r }
  Diff-Of 'src\calc.c' 1
  Hunks
  G 'view editor diff.hunk unstage 0'
  Index 'src/calc.c'
  Pick (Wait 'view editor diff.info' 'hunks=1 .*loading=0') @('hunks', 'added', 'removed')
  G 'view editor diff.select R 21 21' 'view editor diff.unstagelines'
  Index 'src/calc.c'
}
Check 'discard a change block (asks)' {
  $r = Wait 'view scm state' 'change g1 .*calc\.c' -not; if ($r -like 'TIMEOUT*') { $r }
  Diff-Of 'src\calc.c' 2
  Ask 'view editor diff.hunk discard 0' 2
  'cancelled: ' + (Pick (G 'view editor diff.info') @('hunks'))
  Ask 'view editor diff.hunk discard 0' 1
  Pick (Wait 'view editor diff.info' 'hunks=2 .*loading=0') @('hunks', 'added', 'removed')
  Git changes diff, '-U0', '--no-color', '--', 'src/calc.c' | Where-Object { $_ -match '^[-+@]' }
}
Check 'discard single lines (asks)' {
  G 'view editor diff.select R 21 22'
  Ask 'view editor diff.discardlines' 1
  Pick (Wait 'view editor diff.info' 'added=1 .*loading=0') @('hunks', 'added', 'removed')
  Git changes diff, '-U0', '--no-color', '--', 'src/calc.c' | Where-Object { $_ -match '^[-+@]' }
}
Check 'CRLF and GBK survive staging and discarding' {
  Diff-Of 'crlf.txt' 2
  G 'view editor diff.hunk stage 0'
  Index 'crlf.txt' | Where-Object { $_ -match '^[-+@]' }
  'in the index: ' + ((Git changes ls-files, '--eol', 'crlf.txt') -replace '\s+', ' ')
  Diff-Of 'gbk.txt' 2
  Ask 'view editor diff.hunk discard 0' 1
  $r = Wait 'view scm state' 'change g2 .*gbk\.txt' -not; if ($r -like 'TIMEOUT*') { $r }
  Same-Bytes 'changes\gbk.txt' $gbk.GetBytes("`u{7F16}`u{7801}`u{6D4B}`u{8BD5}`r`nplain`r`n`u{7ED3}`u{675F}`r`n")
}
Check 'lines in the editor: stage, revert' {
  Open 'changes\src\math.c' '14'
  $r = Wait 'view editor git.picked' 'base=2.* blocks=[1-9]'; $r
  Do-It 'view editor git.stagechange'
  (Wait 'state' "(?m)^status=(`u{5DF2}`u{6682}`u{5B58}|`u{65E0}`u{6CD5}|.*`u{672A}`u{6267}`u{884C}|.*`u{5931}`u{8D25})") -split "`n" | Where-Object { $_ -match '^(status=|TIMEOUT)' }
  $r = Wait 'view scm state' 'change g2 .*math\.c' -not; if ($r -like 'TIMEOUT*') { $r }
  Index 'src/math.c'
  Open 'changes\README.md' '3'
  $r = Wait 'view editor git.picked' 'base=2.* blocks=[1-9]'; $r
  $x = G 'view editor git.revertlines'
  $x = Wait 'view editor git.picked' 'base=2 dirty=1'; $x
  G 'view editor conflict.text'
  Do-It 'text undo'
  G 'view editor conflict.text'
}
Check 'whole files: stage, unstage, all' {
  $r = Row $cn 2
  G "view scm stage $r"
  $x = Wait 'view scm state' "change g1 .*$([regex]::Escape($cn))"; if ($x -like 'TIMEOUT*') { $x }
  Git changes status, '--short'
  G "view scm unstage $(Row $cn 1)"
  $x = Wait 'view scm state' "change g2 .*$([regex]::Escape($cn))"; if ($x -like 'TIMEOUT*') { $x }
  Do-It 'run git.stageAll'
  $x = Wait 'view scm state' 'change g2' -not; if ($x -like 'TIMEOUT*') { $x }
  'all staged:'; Git changes status, '--short'
  Do-It 'run git.unstageAll'
  $x = Wait 'view scm state' 'change g1' -not; if ($x -like 'TIMEOUT*') { $x }
  'none staged:'; Git changes status, '--short'
}
Check 'commit' {
  G "view scm stage $(Row 'README.md' 2)"
  $x = Wait 'view scm state' 'change g1 .*README'; if ($x -like 'TIMEOUT*') { $x }
  G "view scm message `u{8BF4}`u{660E}\n\nBody" | ForEach-Object { Show $_ }
  G 'view scm commitbox'
  $x = Wait 'view scm state' "commit g\d+ \w+ `u{8BF4}`u{660E}"; $x -split "`n" | Where-Object { $_ -match ' commit ' } | ForEach-Object { $_ -replace '^\d+ ' }
  Git changes log, '-1', '--stat', '--format=%h %an %s%n%b'
  'message box: [' + (G 'view scm message') + ']'
}
Check 'hunk arithmetic (built-in test)' { Open 'changes\README.md'; G 'view editor git.selftest' }
Check 'ends' { Stop-Glance }
