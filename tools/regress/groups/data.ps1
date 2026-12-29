# CSV and JSONL tables, the hexadecimal view, a file of about 100 MB (made here, deleted afterwards).
Copy-Item -Recurse (Join-Path $Here 'files') (Path 'data')
Write-Bytes 'data\semi.csv' $gbk.GetBytes("`u{59D3}`u{540D};`u{57CE}`u{5E02}`r`n`u{5F20}`u{4E09};`u{5317}`u{4EAC}`r`n")
Write-Bytes 'data\bytes.bin' ([byte[]](0..255) + [byte[]](0, 0, 72, 105))
# 104 MB: a million lines and a half, one long, the last without an end
$line = [byte[]]::new(0)
$big = [IO.File]::Create((Path 'data\big.log'), 1MB)
$sb = [Text.StringBuilder]::new()
for ($i = 1; $i -le 1000; $i++) { [void]$sb.Append(('{0:d4} the quick brown fox jumps over the lazy dog, again and again{1}' -f $i, "`n")) }
$block = $utf8.GetBytes($sb.ToString())
for ($i = 0; $i -lt 1500; $i++) { if ($i -eq 700) { $b = $utf8.GetBytes("special LINE in the middle `u{4E2D}`u{6587}`n"); $big.Write($b, 0, $b.Length) }; $big.Write($block, 0, $block.Length) }
$b = $utf8.GetBytes('the end'); $big.Write($b, 0, $b.Length); $size = $big.Length; $big.Close()
Start-Glance data "[layout]`nside=0"

function Table { $r = Wait 'view csv state' 'ready=1 busy= '; if ($r -like 'TIMEOUT*') { return $r }; Pick $r @('records', 'rows', 'shown', 'cols', 'delim', 'header', 'bad', 'sort', 'dir', 'numeric', 'filter', 'filtercol', 'enc') }
function Rows([int]$n) { for ($i = 0; $i -lt $n; $i++) { Show (G "view csv row $i") } }
Check 'CSV as a table' {
  Open 'data\table.csv'
  Do-It 'view csv open'
  Table
  G 'view csv head'
  Rows 5
}
Check 'sort and filter' {
  Do-It 'view csv sort 1 asc'; Table; Rows 5
  Do-It 'view csv sort 1 desc'; Table; (Rows 1)
  Do-It 'view csv sort 1 none' 'view csv filter berlin'; Table; Rows 2
  Do-It 'view csv filter -' 'view csv filtercol 0' 'view csv filter e'; Table; Rows 1
  Do-It 'view csv filter -' 'view csv filtercol -1'; Table
}
Check 'copy and jump to the source' {
  Do-It 'view csv select 1 0 2 3'
  Show (G 'view csv copy')
  G 'view csv srcpos 2 3'
  Do-It 'view csv jump'
  $r = Wait 'state' '(?m)^tab=\d+\.\d+ \*.*table\.csv kind=text'; if ($r -like 'TIMEOUT*') { $r }
  State '^cursor='
}
Check 'semicolons, GBK' {
  Open 'data\semi.csv'
  Do-It 'view csv open'
  Table; G 'view csv head'; Rows 1
  Do-It 'view csv header 0'; Table
}
Check 'JSONL as a table' {
  Open 'data\rows.jsonl'
  Do-It 'view csv open'
  Table; G 'view csv head' 'view csv columns'; Rows 4
  G 'view csv rowerror 2'
  Do-It 'view csv addcol deep.x'; Rows 2
  Do-It 'view csv select 1 0'
  (G 'view csv detail') -replace ' (contentH|viewH|w)=\d+'
  Do-It 'run editor.closeAll'
}
Check 'hexadecimal view' {
  Open 'data\bytes.bin'
  Tab
  Pick (G 'view editor hex.state') @('size', 'digits', 'caret', 'error', 'col', 'dirty')
  G 'view editor hex.row 0' 'view editor hex.row 4' 'view editor hex.row 16'
  Do-It 'view editor hex.select 0x41 0x44'
  G 'view editor hex.copytext' 'view editor hex.status'
}
Check 'change bytes and save' {
  Do-It 'view editor hex.goto 0x100' 'view editor hex.type 4142'
  G 'view editor hex.value 0x100' 'view editor hex.value 0x101'
  Pick (G 'view editor hex.state') @('caret', 'dirty', 'edits', 'undo')
  Do-It 'view editor hex.undo'
  G 'view editor hex.value 0x101'
  Do-It 'view editor hex.col text' 'view editor hex.goto 0x102' 'view editor hex.type OK' 'run file.save'
  $r = Wait 'view editor hex.state' 'dirty=0'; if ($r -like 'TIMEOUT*') { $r }
  Same-Bytes 'data\bytes.bin' ([byte[]](0..255) + [byte[]](0x41, 0, 79, 75))
  Do-It 'run editor.close'
}
Check 'text file as bytes' {
  Open 'data\table.csv'
  Do-It 'run editor.openAsHex'
  Tab
  G 'view editor hex.row 0'
  Do-It 'run editor.closeAll'
}
Check 'huge file' {
  Do-It "open $(Path 'data\big.log')"
  $r = Wait 'state' '(?m)^tab=.*big\.log kind=huge.* indexed=1' 60; $r -split "`n" | Where-Object { $_ -match '^(tab|TIMEOUT)' }
  Do-It 'goto 700001'; State '^cursor='
  Do-It 'goto 1' 'find special LINE'
  $r = Wait 'state' '(?m)^cursor=.*line=700001 col=13' 60; $r -split "`n" | Where-Object { $_ -match '^(cursor|TIMEOUT)' }
  Do-It 'goto 1500002'; State '^cursor='
  $m = [regex]::Match((G 'state'), 'memPrivate=(\d+)(\.\d+)? MB'); if ($m.Success -and [int]$m.Groups[1].Value -lt 200) { 'memory below 200 MB' } else { "MEMORY: $($m.Value)" }
}
Check 'change and save the huge file' {
  Do-It 'goto 1' 'type changed_'
  Tab
  Do-It 'run file.save'
  $r = Wait 'state' '(?m)^tab=.*big\.log(?!.*( dirty| saving)).* indexed=1' 60; $r -split "`n" | Where-Object { $_ -match '^(tab|TIMEOUT)' }
  $f = [IO.File]::OpenRead((Path 'data\big.log')); $h = [byte[]]::new(20); [void]$f.Read($h, 0, 20)
  "size: $(if ($f.Length -eq $size + 8) { 'as expected' } else { "$($f.Length), expected $($size + 8)" }), begins with: " + $utf8.GetString($h)
  $f.Close()
}
Check 'ends' { Stop-Glance }
Remove-Item (Path 'data\big.log')
