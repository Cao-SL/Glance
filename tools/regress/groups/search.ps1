# Search and replace across files: options, filters, and what is written (each file keeps its encoding, BOM and line
# ends: compared byte by byte). Then finding, folding and splitting in the editor.
$u16 = [Text.UnicodeEncoding]::new($false, $true); $u16be = [Text.UnicodeEncoding]::new($true, $true); $bom = [Text.UTF8Encoding]::new($true)
$cn = "`u{4E2D}`u{6587}`u{5185}`u{5BB9}"
$files = [ordered]@{
  'utf8.txt' = @($utf8, "$cn needle one`nNeedle two needle`nneedles`n")
  'bom.txt' = @($bom, "needle `u{00E9}`r`n$cn`r`n")
  'gbk.txt' = @($gbk, "$cn`r`n`u{67E5}`u{627E} needle `u{66FF}`u{6362}`r`n$cn`r`n")
  'utf16.txt' = @($u16, "$cn needle`r`nend`r`n")
  'utf16be.txt' = @($u16be, "needle $cn`r`nend")
  'mixed.txt' = @($utf8, "needle lf`nneedle crlf`r`nneedle cr`rlast needle")
  'sub/code.c' = @($utf8, "int needle(int a) {`n  if (a) {`n    return needle(a - 1);`n  }`n  return 0;`n}`n")
  'sub/deep/skip.md' = @($utf8, "needle in markdown`n")
  'dirty.txt' = @($utf8, "needle here`n")
}
function Bytes-Of($enc, [string]$text) { $enc.GetPreamble() + $enc.GetBytes($text) }
foreach ($f in $files.Keys) { Write-Bytes "text\$f" (Bytes-Of $files[$f][0] $files[$f][1]) }
Write-Bytes 'text\binary.bin' ([byte[]](0, 1, 2) + $utf8.GetBytes('needle') + [byte[]](0, 255))
Start-Glance text "[layout]`nside=1"
$r = Wait 'state' '(?m)^indexedFiles=1\d'
function Search([string]$q, [string]$opts = '-') {
  Do-It "view search opts $opts" "view search query $q"
  $e = G 'view search run'; if ($e -ne 'ok') { return $e }
  (Wait 'view search state' 'searching=0')
}

Check 'plain search' { Search 'needle' }
Check 'case, whole word, regular expression' {
  Search 'needle' 'c' | ForEach-Object { ($_ -split "`n")[0] }
  Search 'needle' 'w' | ForEach-Object { ($_ -split "`n")[0] }
  Search 'needle' 'cw' | ForEach-Object { ($_ -split "`n")[0] }
  Search '^(need)le\s+(\w+)$' 'r'
  Search '(' 'r'
}
Check 'non-ASCII text in every encoding' { Search $cn }
Check 'filters' {
  Do-It 'view search include *.txt'
  Search 'needle' | ForEach-Object { ($_ -split "`n") -match '^(\S|searching)' }
  Do-It 'view search include ' 'view search exclude sub/deep, *.txt'
  Search 'needle' | ForEach-Object { ($_ -split "`n") -match '^(\S|searching)' }
  Do-It 'view search exclude '
}
Check 'replacement shown before it is made' {
  Do-It 'view search showReplace 1' 'view search replace <$2-$1>'
  Search '(need)(le)' 'cr'
}
Check 'replace one match, then a file' {
  Do-It 'view search replace nadel' 'view search showReplace 1'
  $r = Search 'needle' 'c'; if ($r -like 'TIMEOUT*') { $r }
  G 'view search replaceMatch utf8.txt 1'
  Wait 'view search state' 'replacing=0' | ForEach-Object { ($_ -split "`n")[0] }
  Same-Bytes 'text\utf8.txt' (Bytes-Of $utf8 "$cn needle one`nNeedle two nadel`nneedles`n")
  G 'view search replaceFile gbk.txt'
  Wait 'view search state' 'replacing=0' | ForEach-Object { ($_ -split "`n")[0] }
  Same-Bytes 'text\gbk.txt' (Bytes-Of $gbk $files['gbk.txt'][1].Replace('needle', 'nadel'))
}
Check 'replace in all files (asks); unsaved text is left alone' {
  Open 'text\dirty.txt'
  Do-It 'type unsaved_'
  Do-It 'side 1' "view search replace $cn-x"
  $r = Search 'needle' 'c'; if ($r -like 'TIMEOUT*') { $r }
  G 'view search replaceAll skip'
  Wait 'view search state' 'replacing=0' | ForEach-Object { ($_ -split "`n")[0] }
  Same-Bytes 'text\utf8.txt' (Bytes-Of $utf8 "$cn $cn-x one`nNeedle two nadel`n$cn-xs`n")
  foreach ($f in 'bom.txt', 'utf16.txt', 'utf16be.txt', 'mixed.txt', 'sub/code.c', 'sub/deep/skip.md') { Same-Bytes "text\$f" (Bytes-Of $files[$f][0] $files[$f][1].Replace('needle', "$cn-x")) }
  Same-Bytes 'text\dirty.txt' (Bytes-Of $utf8 $files['dirty.txt'][1])
  Same-Bytes 'text\binary.bin' ([byte[]](0, 1, 2) + $utf8.GetBytes('needle') + [byte[]](0, 255))
  State '^tab='
}
Check 'replace what the encoding cannot hold' {
  Write-Bytes 'text\gbk.txt' (Bytes-Of $gbk $files['gbk.txt'][1])
  Do-It "view search replace `u{1F600}" 'view search include gbk.txt'
  $r = Search 'needle' 'c'; ($r -split "`n")[0]
  G 'view search replaceAll skip'
  Wait 'view search state' 'replacing=0' | ForEach-Object { ($_ -split "`n")[0] }
  $b = Read-Bytes 'text\gbk.txt'
  State '^status='
  if ([Convert]::ToHexString($b) -eq [Convert]::ToHexString((Bytes-Of $gbk $files['gbk.txt'][1]))) { 'gbk.txt: unchanged' } else { 'gbk.txt: ' + (Show $gbk.GetString($b)) + ' / as UTF-8: ' + (Show $utf8.GetString($b)) }
  Do-It 'view search include '
}
Check 'the encodings as the editor reads them' {
  Do-It 'run file.revert'
  foreach ($f in 'bom.txt', 'utf16.txt', 'utf16be.txt', 'mixed.txt') { Open "text\$f"; Tab }
}
Check 'edit and save keeps encoding and line ends' {
  Open 'text\utf16be.txt' '2'
  Do-It 'macro type new\n' 'run file.save'
  Same-Bytes 'text\utf16be.txt' (Bytes-Of $u16be "$cn-x $cn`r`nnew`r`nend")
  Open 'text\bom.txt' '2'
  Do-It 'macro type new_' 'run file.save'
  Same-Bytes 'text\bom.txt' (Bytes-Of $bom "$cn-x `u{00E9}`r`nnew_$cn`r`n")
}
Check 'find in the editor' {
  Open 'text\sub\code.c'
  Do-It 'find return'
  State '^cursor='
  Do-It 'run editor.findNext'; State '^cursor='
  Do-It 'run editor.findNext'; State '^cursor='
  Do-It 'run editor.findPrev'; State '^cursor='
}
Check 'fold and unfold' {
  # (one line down from the first: over what is folded)
  Open 'text\sub\code.c' '1'
  Do-It 'run editor.foldAll' 'macro sci 2300'; State '^cursor='
  Do-It 'run editor.unfoldAll' 'goto 1' 'macro sci 2300'; State '^cursor='
}
Check 'split the editor' {
  Do-It 'goto 3'
  Do-It 'run editor.split'
  State '^(groups|activeGroup|tab|cursor)='
  Do-It 'type x'
  State '^tab=.*code'
  Do-It 'text undo' 'run editor.closeGroup'
  State '^(groups|tab=.*code)'
}
Check 'ends' { Stop-Glance }
Write-Bytes 'lone\lone.txt' "one`rneedle two`nneedle three`n"
Write-Bytes 'lone\cr.txt' "one`rneedle two`rneedle three`r"
Start-Glance lone "[layout]`nside=1"
$r = Wait 'state' '(?m)^indexedFiles=2'
Check 'a lone CR ends a line, as in the editor' {
  Do-It 'view search replace pin' 'view search showReplace 1'
  $r = Search 'needle' 'c'; $r
  $rows = @($r -split "`n" | Select-Object -Skip 1)
  for ($i = 0; $i -lt $rows.Count; $i++) {
    if ($rows[$i] -notmatch '^\s+\d') { continue }
    Do-It "view search openrow $i"
    $x = Wait 'state' '(?m)^cursor=0: .* sel=6'; if ($x -like 'TIMEOUT*') { $x }
    (Tab) -replace ' kind=.*' -replace '^\S+ '; State '^cursor='
  }
  $x = G 'view search replaceMatch lone.txt 1'; Wait 'view search state' 'replacing=0' | ForEach-Object { ($_ -split "`n")[0] }
  Same-Bytes 'lone\lone.txt' (Bytes-Of $utf8 "one`rneedle two`npin three`n")
  Do-It 'view search replace <$1>\n'
  $r = Search '(two|three)' 'r'; $r
  $x = G 'view search replaceAll'; $x; Wait 'view search state' 'replacing=0' | ForEach-Object { ($_ -split "`n")[0] }
  foreach ($f in 'lone.txt', 'cr.txt') { "${f}: " + (Show (Read-Text "lone\$f")) }
}
Check 'ends again' { Stop-Glance }
