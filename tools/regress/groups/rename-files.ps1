# Rename (F2) and the files it writes: encodings and line ends stay, all or nothing when a file is in the way, several
# groups, folder links, names that would change what the code means, the keyboard. (What is found: rename.ps1.)
Start-Glance '' "[layout]`nside=0"
Name-Path ([ComponentModel.Win32Exception]::new(183).Message) '<the file exists>'   # (in the language of Windows)

function Workspace([string]$ws, [string]$sample = '') {
  if ($sample) { Copy-Item -Recurse (Join-Path $Here "samples\rename\$sample") (Path $ws) }
  Name-Path (Path $ws) '<ws>'
  Do-It 'run file.saveAll'; $r = Wait 'state' '(?m)^tab=.* dirty' -not
  Do-It 'run editor.closeAll' "folder $(Path $ws)"
  $r = Wait 'state' "(?m)^root=.*\\$ws\r?$"; if ($r -like 'TIMEOUT*') { $r }
  $n = @(Get-ChildItem -Recurse -File (Path $ws) | Where-Object { $_.FullName -notmatch '\\\.git\\' }).Count
  $r = Wait 'state' "(?m)^indexedFiles=$n\r?$"; if ($r -like 'TIMEOUT*') { $r }
  Start-Sleep -Milliseconds 200   # (the wait holds the thread that hands the list to the index)
  $r = G 'lang index wait 60000'; if ($r -ne 'idle') { "index: $r" }
}
function Ended([string]$until = '^(looking|asking|writing)') { (Wait 'view search rename last' $until -not) -replace '^stale.*', 'STALE' }
function View-State([string]$match = '^(ready|applied|status|warn|move|file)') {
  @((G 'view search rename state') -split "`r?`n" | Where-Object { $_ -match $match } | ForEach-Object { $_ -replace ' ms=\d+' })
}
function Ask-Name([string]$file, [string]$at, [string]$to) {
  Open $file $at
  $r = G "view search rename start $to"
  $r = Ended; if ($r -notlike 'preview*') { $r }
}
function Apply { Do-It 'view search rename apply'; Ended '^(preview|writing)' }
function Save-All { Do-It 'run file.saveAll'; $r = Wait 'state' '(?m)^tab=.* dirty' -not; if ($r -like 'TIMEOUT*') { $r } }
function Cancel { Do-It 'view search rename cancel'; $r = Wait 'view search rename state' '^none'; if ($r -like 'TIMEOUT*') { $r } }
function Count([string]$ws, [string[]]$names) {   # how often each name is in each file
  (Get-ChildItem -Recurse -File (Path $ws) | Sort-Object Name | ForEach-Object {
    $t = Read-Text ([IO.Path]::GetRelativePath($Run, $_.FullName))
    "$($_.Name) " + (($names | ForEach-Object { [regex]::Matches($t, "\b$_\b").Count }) -join '/')
  }) -join ', '
}
function Same-As([string]$ws, [string]$sample) {
  $of = Join-Path $Here "samples\rename\$sample"
  $bad = @(Get-ChildItem -Recurse -File $of | Where-Object {
    $f = Path (Join-Path $ws $_.FullName.Substring($of.Length + 1)); -not (Test-Path $f) -or (Get-FileHash $f).Hash -ne (Get-FileHash $_.FullName).Hash })
  if ($bad) { "DIFFERENT: $($bad.Name -join ' ')" } else { 'every file is as it was' }
}
function At-Now { (G 'view search rename rows') -replace '^.* at=', '' }

Check 'encodings and line ends stay' {
  $u16 = [Text.UnicodeEncoding]::new($false, $true); $u16be = [Text.UnicodeEncoding]::new($true, $true); $bom = [Text.UTF8Encoding]::new($true)
  $zh = "$([char]0x4E2D)$([char]0x6587)"
  $body = { param($nl) "import { load } from './m';$nl// $zh$($nl)const x = load(1);$nl$($nl)console.log(load(2), `"$zh`");$nl" }
  $files = [ordered]@{
    'm.ts' = @($utf8, "export function load(id: number) { return id; }`n"); 'u16.ts' = @($u16, (& $body "`r`n")); 'u16be.ts' = @($u16be, (& $body "`n"))
    'gbk.ts' = @($gbk, (& $body "`r`n")); 'bom.ts' = @($bom, (& $body "`n")); 'cr.ts' = @($utf8, (& $body "`r"))
    'mix.ts' = @($utf8, "import { load } from './m';`r`nconst a = load(1);`nconst b = load(2);`rconst c = load(3);`r`rload(4);`n`r`nload(5);") }
  foreach ($f in $files.Keys) { $e, $t = $files[$f]; Write-Bytes "enc\$f" ([byte[]]($e.GetPreamble() + $e.GetBytes($t))) }
  Workspace enc
  Ask-Name 'enc\m.ts' '1:18' 'fetchAll'; Apply; Save-All
  foreach ($f in $files.Keys) { $e, $t = $files[$f]; Same-Bytes "enc\$f" ([byte[]]($e.GetPreamble() + $e.GetBytes($t.Replace('load', 'fetchAll')))) }
  # a name that one of the encodings has no code for
  Workspace enc
  Ask-Name 'enc\m.ts' '1:18' "a$([char]0x0E01)"; Apply; View-State '^(status|warn)'; Count enc 'fetchAll'; Cancel
}
Check 'all or nothing: changed, read-only, locked and deleted files' {
  Workspace way ts
  Ask-Name 'way\m.ts' '2:18' 'fetchItem'
  $lock = [IO.File]::Open((Path 'way\b.ts'), 'Open', 'Read', 'Read')
  try {
    [IO.File]::AppendAllText((Path 'way\c.ts'), "// more`n"); [IO.File]::Delete((Path 'way\e.ts')); (Get-Item (Path 'way\d.ts')).IsReadOnly = $true
    Apply; View-State; Count way load, fetchItem
  } finally { $lock.Dispose(); (Get-Item (Path 'way\d.ts')).IsReadOnly = $false }
  'the rest all the same:'; Apply; Save-All; Count way load, fetchItem
}
Check 'two groups, unsaved text in the other one, undo' {
  Workspace two ts
  Open 'two\m.ts'; Do-It 'run editor.split'; Open 'two\b.ts'; Do-It 'goto 1:1' 'type // mine\n'
  Do-It 'run editor.focusGroup1'
  Ask-Name 'two\m.ts' '2:18' 'fetchItem'; Apply; Tab
  Do-It 'run editor.focusGroup2'; Open 'two\b.ts'
  Do-It "text dump $(Path 'dump.txt')"; Show ((Read-Text 'dump.txt').Substring(0, 60))
  Do-It 'text undo' "text dump $(Path 'dump.txt')"; Show ((Read-Text 'dump.txt').Substring(0, 60))
  Do-It 'text redo'; Save-All; Count two load, fetchItem
}
Check 'every file open: undone, renamed again, and back right after saving' {
  Workspace open ts
  foreach ($f in 'a', 'b', 'c', 'd', 'e') { Open "open\$f.ts"; Do-It 'run editor.keepOpen' }
  Ask-Name 'open\m.ts' '2:18' 'fetchItem'; Apply
  foreach ($f in 'a', 'b', 'c', 'd', 'e', 'm') { Open "open\$f.ts"; Do-It 'text undo' }
  Save-All; Same-As open ts
  Ask-Name 'open\m.ts' '2:18' 'getItem'; Apply; Save-All
  Ask-Name 'open\m.ts' '2:18' 'load'; Apply; Save-All; Same-As open ts
}
Check 'a file too large for the index' {
  Write-Bytes 'large\m.ts' "export function load(id: number) { return id; }`n"
  Write-Bytes 'large\use.ts' "import { load } from './m';`nload(1);`n"
  Write-Bytes 'large\big.ts' ("import { load } from './m';`nload(2);`n" + ("// 0123456789012345678901234567890123456789`n" * 120000))
  Workspace large
  Ask-Name 'large\m.ts' '1:18' 'fetchAll'; View-State; Cancel
}
Check 'the same files through a folder link' {
  Write-Bytes 'link\src\A.cs' "class Order { public int Id; }`nclass User { int F(Order o) { return o.Id; } }`n"
  Write-Bytes 'link\src\B.cs' "class Other { Order o; }`n"
  Write-Bytes 'link\src\m.ts' "export function load(id: number) { return id; }`n"
  Write-Bytes 'link\src\n.ts' "import { load } from './m';`nload(1);`n"
  Write-Bytes 'link\top.ts' "import { load } from './again/m';`nload(2);`n"
  $null = New-Item -ItemType Junction -Path (Path 'link\again') -Target (Path 'link\src')
  Git 'link' init, -q | Out-Null
  Name-Path (Path 'link') '<ws>'
  Do-It 'run editor.closeAll' "folder $(Path 'link')"
  $r = Wait 'state' '(?m)^indexedFiles=9\r?$'; if ($r -like 'TIMEOUT*') { State '^indexedFiles' }
  Start-Sleep -Milliseconds 200   # (the wait holds the thread that hands the list to the index)
  $r = G 'lang index wait 60000'
  Ask-Name 'link\src\A.cs' '1:7' 'Purchase'; View-State; Apply; Save-All; Count 'link\src' Order, Purchase
  Ask-Name 'link\src\m.ts' '1:18' 'fetchAll'; View-State; Apply; Save-All; Count 'link\src' load, fetchAll; Show (Read-Text 'link\top.ts')
}
Check 'Java: the file of the class' {
  Workspace java java
  Ask-Name 'java\src\demo\Circle.java' '3:15' 'CIRCLE'; Apply; Save-All
  (Get-ChildItem (Path 'java\src\demo')).Name -join ' '
  'and back:'; Ask-Name 'java\src\demo\CIRCLE.java' '3:15' 'Circle'; Apply; Save-All
  (Get-ChildItem (Path 'java\src\demo')).Name -join ' '; Same-As java java
  Ask-Name 'java\src\demo\Circle.java' '3:15' 'Disc'; Write-Bytes 'java\src\demo\Disc.java' "// in the way`n"; Apply
  Tab; Show (Read-Text 'java\src\demo\Disc.java')
}
Check 'names that would mean something else' {
  Write-Bytes 'names\a.ts' "export const load = 1;`nexport function f() { const zed = 1; return load + zed; }`nconsole.log(load);`nexport class Box {}`n"
  1..3 | ForEach-Object { Write-Bytes "names\u$_.ts" "import { load } from './a';`nimport * as fresh from './m';`nexport const w$_ = load;`n" }
  Write-Bytes 'names\A.cs' "class Order { }`nclass User { Order o; }`n"
  Workspace names
  foreach ($q in @('a.ts', '1:14', 'zed'), @('a.ts', '1:14', 'console'), @('a.ts', '1:14', 'fresh'), @('a.ts', '1:14', 'fine'), @('a.ts', '1:14', "a$([char]::ConvertFromUtf32(0x1F600))"),
      @('a.ts', '1:14', 'arguments'), @('a.ts', '4:14', 'string'), @('A.cs', '1:7', 'var'), @('A.cs', '1:7', 'record')) {
    "$($q[0]) $($q[1]) -> $($q[2])"; $r = Ask-Name "names\$($q[0])" $q[1] $q[2]; $r
    if (-not $r) { View-State '^(ready|warn)'; Cancel }
  }
}
Check 'the keyboard' {
  Workspace keys java
  Ask-Name 'keys\src\demo\Circle.java' '3:15' 'Disc'
  'Tab: ' + ((1..9 | ForEach-Object { $r = G 'view search rename key 9'; At-Now }) -join ' ')
  $r = G 'view search rename key 9 2'; "Shift+Tab: $(At-Now)"; $r = G 'view search rename key 9'
  while ((At-Now) -ne 'row') { $r = G 'view search rename key 9' }
  $r = G 'view search rename key 38'; "Up: $(At-Now)"; $r = G 'view search rename key 38'; "Up: $(At-Now)"
  $r = G 'view search rename key 32'; View-State '^move'; $r = G 'view search rename key 32'; View-State '^move'
  $r = G 'view search rename key 40'; $r = G 'view search rename key 40'; $r = G 'view search rename key 40'; $r = G 'view search rename key 13'; State '^(focus|cursor)'
  Do-It 'run view.search'; "back in the preview: $((G 'view search rename rows') -replace '.*(focus=\d).*', '$1')"
  $r = G 'view search rename key 27'; $r = Wait 'view search rename state' '^none'; if ($r -like 'TIMEOUT*') { $r }; State '^focus'
  Same-As keys java
}
Check 'ends' { Stop-Glance }
