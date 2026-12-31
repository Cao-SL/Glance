# The preview beside the editor: follows what the editor shows (tables, Markdown, SVG, Mermaid), locked it stays.
Copy-Item -Recurse (Join-Path $Here 'files') (Path 'side')
Write-Bytes 'side\two.csv' "k,v`nb,2`na,1`nc,3`n"
Write-Bytes 'side\pic.svg' '<svg xmlns="http://www.w3.org/2000/svg" width="40" height="20"><rect width="40" height="20" fill="red"/></svg>'
Write-Bytes 'side\code.cpp' "int main() {}`n"
Write-Bytes 'side\long.md' ((1..200 | ForEach-Object { "Paragraph $_`n" }) -join "`n")
Start-Glance side "[layout]`nside=0"
$rows = 'view csv state', 'ready=1 busy= '
function Tabs { State '^(activeGroup=|tab=0\.\d+ \*|tab=1)' }   # the editor's active tab, every tab beside it
# waits until the preview (group 1) is the tab named so; the tabs
function Side([string]$title) {
  $r = Wait 'state' ('(?m)^tab=1\.\d+ \*' + [regex]::Escape($title) + ' kind=preview'); if ($r -like 'TIMEOUT*') { $r }
  Tabs
}
# a click on a file in the explorer: a tab the next one replaces
function Click-File([string]$name) {
  $y = Wait "view explorer rowy $name" '^\d'
  Do-It "view explorer mouse down 60 $y" "view explorer mouse up 60 $y"
  $r = Wait 'state' ('(?m)^tab=0\.\d+ \*(\(preview\))?' + [regex]::Escape($name)); if ($r -like 'TIMEOUT*') { $r }
}
function Rows([int]$n) { Wait @rows | Out-Null; for ($i = 0; $i -lt $n; $i++) { Show (G "view csv row $i") } }
$table = "table.csv (`u{8868}`u{683C})"; $two = "two.csv (`u{8868}`u{683C})"; $pre = "`u{9884}`u{89C8} "; $gone = "`u{FF08}`u{6E90}`u{5DF2}`u{5173}`u{95ED}`u{FF09}"

Check 'a table follows, in one tab' {
  Open 'side\table.csv'
  Do-It 'run csv.showTableSide'
  Side $table
  Open 'side\two.csv'
  Side $two
  Rows 2
}
Check 'other kinds of previews' {
  Open 'side\doc.md'; Side "${pre}doc.md"
  Open 'side\pic.svg'; Side "${pre}pic.svg"
  Open 'side\mermaid\pie.mmd'; Side "${pre}pie.mmd"
  Open 'side\rows.jsonl'; Side "rows.jsonl (`u{8868}`u{683C})"
}
Check 'a file without a preview changes nothing' {
  Open 'side\code.cpp'; Start-Sleep -Milliseconds 600; Tabs
}
Check 'a table comes back as it was' {
  Open 'side\two.csv'; Side $two | Out-Null; Wait @rows | Out-Null
  Do-It 'view csv sort 0 asc'; Wait @rows | Out-Null
  Do-It 'view csv select 2 1'
  Do-It 'view csv resize 0 50'
  $w = Pick (G 'view csv state') @('widths')
  Open 'side\table.csv'; Side $table | Out-Null
  Pick (Wait @rows) @('sort', 'dir', 'filter')
  Open 'side\two.csv'; Side $two | Out-Null
  Pick (Wait @rows) @('sort', 'dir', 'caret'); Rows 3
  "widths kept: $((Pick (G 'view csv state') @('widths')) -eq $w)"
}
Check 'a Markdown preview comes back to its place' {
  Open 'side\long.md'; Side "${pre}long.md" | Out-Null
  Wait 'view markdown state' 'blocks=200 .*parsing=0' | Out-Null
  Do-It 'view markdown scrollto 1500'
  $a = G 'view markdown top'; $a
  Open 'side\doc.md'; Side "${pre}doc.md" | Out-Null
  Open 'side\long.md'; Side "${pre}long.md" | Out-Null
  "the same place: $((G 'view markdown top') -eq $a)"
}
Check 'going through tabs quickly reads only the last' {
  Do-It "open $(Path 'side\table.csv')" "open $(Path 'side\doc.md')" "open $(Path 'side\two.csv')"
  Side $two
}
Check 'locked: stays, and another one follows' {
  Do-It 'run preview.toggleLock'
  Open 'side\table.csv'; Start-Sleep -Milliseconds 600; Tabs
  Do-It 'run csv.showTableSide'; Side $table
  Open 'side\doc.md'; Side "${pre}doc.md"
}
Check 'unlocked: takes the place of the other' {
  Do-It 'run editor.focusGroup2' 'run editor.prevTab2'; Tabs
  Do-It 'run preview.toggleLock' 'run editor.focusGroup1'; Side "${pre}doc.md"
}
Check 'clicked in the explorer: beside the preview, the closed document said so' {
  Do-It 'run editor.closeAll'; Wait 'state' '(?m)^groups=1' | Out-Null
  Click-File 'table.csv'
  Do-It 'run csv.showTableSide'; Side $table
  Click-File 'two.csv'; Side $two
  Do-It 'run preview.toggleLock'
  Click-File 'code.cpp'; Side "$two$gone"
  Click-File 'two.csv'; Side $two
  Do-It 'type x'; (Wait 'view csv head' '^x'); Do-It 'run file.save'
}
Check 'ends' { Stop-Glance }
