# Two versions of an image compared: changes in the working tree and the index, commits, a branch comparison, two files;
# added, deleted, renamed, conflicting, damaged ones, a Git LFS pointer, an SVG; what differs, and refreshing.
Make-Workspaces gitdetails   # (for git's configuration)
# A PNG without compression, so that its size is the same everywhere. $at: x, y -> R, G, B, A
$crcTable = foreach ($n in 0..255) { $c = [uint32]$n; foreach ($k in 1..8) { $c = if ($c -band 1) { 0xEDB88320L -bxor ($c -shr 1) } else { $c -shr 1 } }; [uint32]$c }
function Be([uint32]$v) { [byte[]](24, 16, 8, 0 | ForEach-Object { ($v -shr $_) -band 255 }) }
function Chunk([string]$type, [byte[]]$data) {
  $body = [Text.Encoding]::ASCII.GetBytes($type) + $data
  $c = [uint32]::MaxValue; foreach ($b in $body) { $c = $crcTable[($c -bxor $b) -band 255] -bxor ($c -shr 8) }
  (Be $data.Length) + $body + (Be ($c -bxor [uint32]::MaxValue))
}
function Png([int]$w, [int]$h, [scriptblock]$at) {
  $raw = [Collections.Generic.List[byte]]::new()
  foreach ($y in 0..($h - 1)) { $raw.Add(0); foreach ($x in 0..($w - 1)) { foreach ($v in (& $at $x $y)) { $raw.Add($v) } } }
  $a = 1; $b = 0; foreach ($v in $raw) { $a = ($a + $v) % 65521; $b = ($b + $a) % 65521 }
  $n = $raw.Count   # one stored block: below 64 KB
  [byte[]]((0x89, 0x50, 0x4E, 0x47, 13, 10, 26, 10) + (Chunk 'IHDR' ((Be $w) + (Be $h) + [byte[]](8, 6, 0, 0, 0))) +
    (Chunk 'IDAT' ([byte[]](0x78, 1, 1, ($n -band 255), ($n -shr 8), ((-bnot $n) -band 255), (((-bnot $n) -shr 8) -band 255)) + $raw.ToArray() + (Be ([uint32]$b * 65536 + $a)))) + (Chunk 'IEND' @()))
}
$red = { 200, 0, 0, 255 }
$dot = { param($x, $y) if ($x -ge 5 -and $x -lt 8 -and $y -eq 2) { 0, 200, 0, 255 } else { 200, 0, 0, 255 } }   # three pixels of it changed
$two = { param($x, $y) if (($x -eq 0 -and $y -eq 0) -or ($x -eq 39 -and $y -eq 29)) { 0, 0, 0, 255 } else { 200, 0, 0, 255 } }
$clear = { 0, 0, 0, 0 }

New-Item -ItemType Directory (Path 'img') | Out-Null
Git img @('init', '-q') | Out-Null
Write-Bytes 'img\logo.png' (Png 10 6 $red)
Write-Bytes 'img\big.png' (Png 40 30 $red)
Write-Bytes 'img\gone.png' (Png 4 4 $red)
Write-Bytes 'img\old name.png' (Png 7 5 $red)
Write-Bytes 'img\broken.png' (Png 4 4 $red)
Write-Bytes 'img\kept.png' "version https://git-lfs.github.com/spec/v1`noid sha256:$('ab' * 32)`nsize 12345`n"
Write-Bytes 'img\mark.svg' "<svg xmlns=`"http://www.w3.org/2000/svg`" width=`"20`" height=`"10`"><rect width=`"20`" height=`"10`" fill=`"#c00`"/></svg>`n"
Git img @('add', '-A') | Out-Null
Git img @('commit', '-q', '-m', 'Pictures') | Out-Null
Write-Bytes 'img\logo.png' (Png 10 6 $dot)
Write-Bytes 'img\added.png' (Png 3 2 $clear)
Git img @('rm', '-q', 'gone.png') | Out-Null
Git img @('add', '-A') | Out-Null
Git img @('commit', '-q', '-m', 'A dot, one more, one less') | Out-Null
Start-Glance img "[layout]`nside=2`n[scm]`ntree=false"
$r = Wait 'state' '(?m)^git=main '; if ($r -like 'TIMEOUT*') { $r }
function Row([string]$match) {
  $r = Wait 'view scm state' "(?m)^\d+ $match"; if ($r -like 'TIMEOUT*') { throw $r }
  [int][regex]::Match($r, "(?m)^(\d+) $match").Groups[1].Value
}
function Info([string]$match = 'mode=') { (Wait 'view editor imgcmp.info' $match) -replace '(?<=基线 )[\d:-]+( [\d:]+)?', '<time>' }
function Names { (Tab) -replace ' kind=(\w+) .*', ' $1' }
function Refresh([string]$changes) { Do-It 'run git.refresh'; $r = Wait 'state' "(?m)^git=main changes=$changes "; if ($r -like 'TIMEOUT*') { $r } }

Check 'a change in the working tree, and what is done with it' {
  Write-Bytes 'img\big.png' (Png 40 30 $two)
  Refresh 1
  Do-It "view scm open $(Row 'change g2 .*big\.png')"
  Info; Names
  'the modes:'; foreach ($m in 'm', 'm', 'm') { ((G "view editor imgcmp.key $m") -split "`n")[0] }
  'the divider:'
  foreach ($c in 'mode slide', 'line 25', 'key right', 'key left', 'line 400') { ((G "view editor imgcmp.$c") -split "`n")[0] }
  'zoom:'
  foreach ($c in 'mode side', 'zoom actual', 'zoom in', 'zoom 800', 'zoom 100000', 'zoom fit') { ((G "view editor imgcmp.$c") -split "`n")[0] }
}
Check 'it follows the file, the index and keeps the view' {
  Do-It 'view editor imgcmp.mode diff' 'view editor imgcmp.zoom 300'
  Write-Bytes 'img\big.png' (Png 40 30 $dot)
  Info '3 \S+ \('
  Write-Bytes 'img\big.png' (Png 42 30 $dot)
  Info 'right:.*42 x 30'
  Git img @('add', 'big.png') | Out-Null
  Do-It 'run git.refresh'
  Info 'left:.*42 x 30'
  'staged:'
  Do-It "view scm open $(Row 'change g1 .*big\.png')"
  Info 'HEAD'; Names
}
Check 'shown again, the pictures are read again' {
  Do-It 'open big.png' "open $(Path 'img\mark.svg')"
  $r = Wait 'state' '(?m)^tab=.*\*.*mark\.svg'; if ($r -like 'TIMEOUT*') { $r }
  Write-Bytes 'img\big.png' (Png 40 30 $red)
  Do-It "view scm open $(Row 'change g2 .*big\.png')"
  Info 'right:.*40 x 30'
  Do-It 'run editor.closeAll'
  G 'view editor imgcmp.info'
}
Check 'not an image, too short, a pointer without its picture' {
  Write-Bytes 'img\broken.png' 'no picture'
  [IO.File]::WriteAllBytes((Path 'img\big.png'), [byte[]]::new(0))
  Write-Bytes 'img\kept.png' "version https://git-lfs.github.com/spec/v1`noid sha256:$('cd' * 32)`nsize 7`n"
  Refresh 3
  foreach ($f in 'broken', 'kept', 'big') { Do-It "view scm open $(Row "change g2 .*$f\.png")"; Info "$f.*\n.*$f" }
  'with the picture in the local store:'
  Write-Bytes "img\.git\lfs\objects\cd\cd\$('cd' * 32)" (Png 2 2 $red)
  Do-It 'run editor.closeAll' "view scm open $(Row 'change g2 .*kept\.png')"
  Info 'kept.*\n.*kept'
}
Check 'deleted, renamed, not tracked' {
  Git img @('checkout', '-q', '.') | Out-Null; Git img @('reset', '-q', '--hard') | Out-Null
  Remove-Item (Path 'img\logo.png')
  Git img @('mv', 'old name.png', 'new name.png') | Out-Null
  Refresh 2
  Do-It "view scm open $(Row 'change g2 .*logo\.png')"
  Info 'logo'
  'only one picture: '; ((G 'view editor imgcmp.mode diff') -split "`n")[0]
  Do-It "view scm open $(Row 'change g1 .*new name\.png')"
  Info 'new name'; Names
  Git img @('reset', '-q', '--hard') | Out-Null
  Refresh 0
}
Check "a commit's files" {
  Do-It 'run editor.closeAll' "view scm open $(Row 'commit g3 \w+ A dot')"
  foreach ($f in 'logo', 'added', 'gone') { Do-It "view scm open $(Row "commitFile .*$f\.png")"; Info $f; Names }
}
Check 'the versions of a file' {
  Do-It 'run editor.closeAll' "open $(Path 'img\logo.png')"
  $r = Wait 'state' '(?m)^tab=.*\*.*kind=image'; if ($r -like 'TIMEOUT*') { $r }
  Do-It 'run git.fileHistory'
  $r = Wait 'pick state' 'open=1.*'; if ($r -like 'TIMEOUT*') { $r }
  Do-It 'key down' 'key enter'
  Info 'logo'
  Do-It 'run editor.closeAll'
}
Check 'against a branch' {
  Git img @('branch', 'before', 'HEAD~1') | Out-Null
  Do-It 'run git.refresh' 'view scm compare before'
  $r = Wait 'view scm compare state' 'status=ok busy=0(.|\n)*logo'; if ($r -like 'TIMEOUT*') { $r }
  Do-It "view scm open $(Row 'compareFile .*logo\.png')"
  Info 'logo'; Names
  Write-Bytes 'img\logo.png' (Png 10 6 $red)
  Info ([regex]::Escape('[regions 0]'))
  Do-It 'view scm compare mode committed'
  $r = Wait 'view scm compare state' 'status=ok busy=0'; if ($r -like 'TIMEOUT*') { $r }
  Do-It "view scm open $(Row 'compareFile .*logo\.png')"
  Info '\(HEAD '
  Do-It 'view scm compare off' 'run editor.closeAll'
  Git img @('reset', '-q', '--hard') | Out-Null
}
Check 'a conflict: ours and theirs' {
  Git img @('checkout', '-q', '-b', 'other', 'before') | Out-Null
  Write-Bytes 'img\logo.png' (Png 10 6 $clear)
  Git img @('commit', '-q', '-am', 'Nothing left') | Out-Null
  Git img @('checkout', '-q', 'main') | Out-Null
  Git img @('merge', '-q', 'other') | Where-Object { $_ -match '^CONFLICT' }
  Refresh 1
  Do-It "view scm open $(Row 'change g0 .*logo\.png')"
  Info 'logo'; Names
  Git img @('merge', '--abort') | Out-Null
  Refresh 0
}
Check 'two files, and an SVG' {
  Do-It 'run editor.closeAll' "open $(Path 'img\mark.svg')"
  $r = Wait 'state' '(?m)^tab=.*\*.*mark\.svg'; if ($r -like 'TIMEOUT*') { $r }
  $r = Wait 'index verify' '^same'; if ($r -like 'TIMEOUT*') { $r }   # (the list to choose from stays as it was when opened)
  Do-It 'run compare.withFile'
  $r = Wait 'pick rows 50' 'added\.png'; if ($r -like 'TIMEOUT*') { $r }
  Do-It 'pick enter added.png'
  Info 'added'; Names
  'its text is compared as text, and from there as a picture:'
  Write-Bytes 'img\mark.svg' "<svg xmlns=`"http://www.w3.org/2000/svg`" width=`"20`" height=`"10`"><rect width=`"10`" height=`"10`" fill=`"#c00`"/></svg>`n"
  Refresh 1
  Do-It "view scm open $(Row 'change g2 .*mark\.svg')"; Names
  Do-It 'run imageCompare.svg'
  Info 'mark'; Names
  'a size of its own beyond every number of pixels:'
  Write-Bytes 'img\mark.svg' "<svg xmlns=`"http://www.w3.org/2000/svg`" viewBox=`"0 0 4e10 2e10`"><rect width=`"2e10`" height=`"2e10`" fill=`"#c00`"/></svg>`n"
  ((Info '(?m)^right: .*1000000 x') -split "`n")[0..2]
  'a few bytes that draw a hundred million squares:'
  $s = '<rect id="a0" width="1" height="1"/>'
  foreach ($i in 1..8) { $s += "<g id=`"a$i`">" + ("<use xlink:href=`"#a$($i - 1)`" x=`"1`"/>" * 10) + '</g>' }
  Write-Bytes 'img\mark.svg' "<svg xmlns=`"http://www.w3.org/2000/svg`" xmlns:xlink=`"http://www.w3.org/1999/xlink`" width=`"20`" height=`"10`"><defs>$s</defs><use xlink:href=`"#a8`"/></svg>`n"
  ((Info '(?m)^right: .*failed') -split "`n")[0..2]
  'the same, with the references written as escapes:'
  Write-Bytes 'img\mark.svg' "<svg xmlns=`"http://www.w3.org/2000/svg`" width=`"21`" height=`"10`"><rect id=`"r`" width=`"1`" height=`"1`"/><use href=`"#r`"/></svg>`n"
  ((Info '(?m)^right: .*21 x 10') -split "`n")[1]
  Write-Bytes 'img\mark.svg' "<svg xmlns=`"http://www.w3.org/2000/svg`" xmlns:xlink=`"http://www.w3.org/1999/xlink`" width=`"20`" height=`"10`"><defs>$($s.Replace('"#a', '"&#35;a'))</defs><use xlink:href=`"&#35;a8`"/></svg>`n"
  ((Info '(?m)^right: .*failed') -split "`n")[0..2]
}
Check 'in the change review, and on to the next file' {
  Do-It 'run editor.closeAll'
  Write-Bytes 'img\big.png' (Png 40 30 $two)
  Write-Bytes 'img\logo.png' (Png 10 6 $red)
  $r = Wait 'review state' '(?s)M big\.png.*M logo\.png.*M mark\.svg'; if ($r -like 'TIMEOUT*') { $r }
  Do-It 'review diff big.png'
  Info 'right:.*40 x 30'; Names
  'F7:'
  Do-It 'run diff.nextChange'
  Info 'logo'; Names
  'it follows the file:'
  Write-Bytes 'img\logo.png' (Png 10 6 $two)
  Info '(?m)^4 \S+ \('
  'back:'
  Do-It 'run diff.previousChange'
  Info 'big'; Names
  'accepted, and on:'
  Do-It 'run diff.markViewed'
  Info 'logo'; Names
  $r = Wait 'review state' '(?m)^M big\.png' -not; if ($r -like 'TIMEOUT*') { $r } else { 'big.png is not listed' }
}
Check 'a version whose content is not in the repository is not called missing' {   # (as in a partial clone)
  # Its files were listed above, and are not any more when the history was read while the other branch was checked out.
  # Listed before the picture is gone: git looks for renames in the contents.
  $commit = Row 'commit g3 \w+ A dot'
  if ((G 'view scm state') -notmatch '(?m)^\d+ commitFile ') { Do-It "view scm open $commit" }
  $row = Row 'commitFile .*added\.png'
  $id = Git img @('rev-parse', 'HEAD:added.png')
  Remove-Item -Force (Path "img\.git\objects\$($id.Substring(0, 2))\$($id.Substring(2))")
  Do-It 'run editor.closeAll' "view scm open $row"
  Info 'added'
}
Stop-Glance
