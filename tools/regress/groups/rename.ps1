# Rename (F2) by meaning. Each check works on a fresh copy of samples\rename\<name>, so it shows what is written: every
# line that is different afterwards. Go and Java read the small libraries in sdk\.
Copy-Item -Recurse (Join-Path $Here 'sdk') (Path 'sdk')
[IO.Directory]::CreateDirectory((Path 'sdk\jdk\lib')) | Out-Null
Write-Bytes 'sdk\jdk\release' "JAVA_VERSION=`"21.0.1`"`n"
[IO.Compression.ZipFile]::CreateFromDirectory((Path 'sdk\java'), (Path 'sdk\jdk\lib\src.zip'))
$home_ = if ($env:RUSTUP_HOME) { $env:RUSTUP_HOME } else { "$env:USERPROFILE\.rustup" }
$rust = if (@(Get-Item "$home_\toolchains\*\lib\rustlib\src\rust\library\core\src\lib.rs" -ErrorAction SilentlyContinue)) { '' } else { 'no rust-src' }
$go = Path 'go-home'
Start-Glance '' "[layout]`nside=0" -more @{ GOROOT = (Path 'sdk\go'); GOENV = 'off'; GOPATH = $go; GOMODCACHE = "$go\mod"; JAVA_HOME = (Path 'sdk\jdk'); RUSTUP_HOME = $home_ }

$script:Runs = 0; $script:Ws = ''; $script:Of = ''
function Fresh([string]$sample) {
  $script:Of = Join-Path $Here "samples\rename\$sample"; $script:Runs++; $script:Ws = "r$Runs"
  Copy-Item -Recurse $Of (Path $Ws)
  Name-Path (Path $Ws) '<ws>'
  Do-It 'run editor.closeAll' "folder $(Path $Ws)"
  $r = Wait 'state' "(?m)^root=.*\\$Ws\r?$"; if ($r -like 'TIMEOUT*') { $r }
  $n = @(Get-ChildItem -Recurse -File (Path $Ws)).Count
  $r = Wait 'state' "(?m)^indexedFiles=$n\r?$"; if ($r -like 'TIMEOUT*') { $r }
  $r = G 'lang index wait 60000'; if ($r -ne 'idle') { "index: $r" }
}
function Last-Rename { (Wait 'view search rename last' '^(looking|asking|writing)' -not) -replace '^stale.*', 'STALE' }
function Changed-Lines {
  Do-It 'run file.saveAll'
  $r = Wait 'state' '(?m)^tab=.* dirty' -not; if ($r -like 'TIMEOUT*') { $r }
  $a = @(Get-ChildItem -Recurse -File $Of | ForEach-Object { $_.FullName.Substring($Of.Length + 1) })
  $b = @(Get-ChildItem -Recurse -File (Path $Ws) | ForEach-Object { $_.FullName.Substring((Path $Ws).Length + 1) })
  foreach ($f in $a | Where-Object { $_ -notin $b }) { "gone: $f" }
  foreach ($f in $b | Sort-Object) {
    $new = [IO.File]::ReadAllText((Path "$Ws\$f")) -split "`n"
    $from = if ($f -in $a) { $f } else { "new: $f"; $a | Where-Object { $_ -notin $b } | Select-Object -First 1 }
    if ($from -is [array]) { $from[0]; $from = $from[1] }
    $old = [IO.File]::ReadAllText("$Of\$from") -split "`n"
    if ($old.Count -ne $new.Count) { "${f}: $($old.Count) lines, now $($new.Count)" }
    for ($i = 0; $i -lt [Math]::Min($old.Count, $new.Count); $i++) { if ($old[$i] -cne $new[$i]) { "${f}:$($i + 1): $($new[$i].Trim())" } }
  }
}
# F2 at "<line>:<name>[#nth]" of a file. Shows what is said, the places nobody is sure of and warnings, then what is
# written. -cancel: only the preview. -all: also with the unsure ones.
function Rename([string]$sample, [string]$file, [string]$at, [string]$to, [switch]$cancel, [string]$toggle = '') {
  Fresh $sample
  $script:Source = $Ws
  Open "$Ws\$file" (($p = At $file $at) -replace ':\d+$', (':' + $(if ($at -match ':[^#]{2,}') { [int]($p -replace '.*:') - 1 } else { $p -replace '.*:' })))
  $r = G "view search rename start $to"
  $r = Last-Rename
  if ($r -notlike 'preview*') { "$file $at -> ${to}: $r"; if ($r -like 'done*') { Changed-Lines }; return }
  $s = (G 'view search rename state') -split "`r?`n"
  "$file $at -> ${to}: " + (($s[0] -replace ' ms=\d+') -replace ' texts=\d+')
  $f = ''
  foreach ($l in $s) {
    if ($l -match '^(warn|move)') { "  $l" }
    elseif ($l -match '^file \d+ \[.\] (.*?)( \(collapsed\))?$') { $f = $Matches[1] }
    elseif ($l -match '^\s+\d+\.\d+ \[(.)\] (\S+) (unsure.*|sure.* ; .*)$') { "  [$($Matches[1])] ${f}:$($Matches[2]) $($Matches[3])" }
  }
  if ($cancel) { Do-It 'view search rename cancel'; $r = Wait 'view search rename state' '^none'; if ($r -like 'TIMEOUT*') { $r }; Changed-Lines; return }
  if ($toggle) { Do-It "view search rename toggle $toggle" }
  Do-It 'view search rename apply'
  Wait 'view search rename last' '^(preview|writing)' -not
  Changed-Lines
}

Check 'TypeScript: function, property, default export' {
  Rename ts 'm.ts' '2:load' 'fetchItem'
  Rename ts 'm.ts' '1:name' 'title'
  Rename ts 'm.ts' '7:Widget' 'Panel'
}
Check 'TypeScript: at once: local, bound, alias' {
  Rename ts 'm.ts' '3:name' 'label'
  Rename ts 'a.ts' '4:name' 'nm'
  Rename ts 'b.ts' '1:ld' 'getItem'
}
Check 'TypeScript: overrides, names that are refused, a clash' {
  Rename ts 'm.ts' '12:show' 'display'
  Rename ts 'm.ts' '2:load' 'class'
  Rename ts 'm.ts' '6:rate' 'load' -cancel
  Rename ts2 'a.ts' '1:a' 'n' -toggle '0.1'
}
Check 'JavaScript: module.exports' { Rename js 'lib.js' '1:load' 'fetchIt' }
Check 'C#: class, attribute, interface member' {
  Rename cs 'Use.cs' '5:Order#2' 'Purchase'
  Rename cs 'Order.Part.cs' '3:Column' 'FieldAttribute'
  Rename cs 'Use.cs' '7:Save' 'Store'
}
Check 'C#: parameter given by name, record, anonymous member, library' {
  Rename cs 'Shop.cs' '10:id' 'key'
  Rename cs 'Use.cs' '16:X' 'Y'
  Rename cs2 'A.cs' '1:Id' 'Key'
  Rename cs 'Shop.cs' '13:ToString' 'Text'
}
Check 'C++: class with constructors, virtual function, local' {
  Rename cpp 'widget.cpp' '6:Widget#2' 'Panel'
  Rename cpp 'widget.cpp' '7:draw' 'render'
  Rename cpp 'main.cpp' '5:s' 'shp'
}
Check 'Python: class, keyword argument, attribute' {
  Rename py 'main.py' '2:Shape' 'Figure'
  Rename py 'pkg\shapes.py' '24:width' 'w'
  Rename py 'pkg\shapes.py' '6:width' 'breadth'
}
Check 'Go: embedded type, interface method, export' {
  Rename go 'shape\shape.go' '12:Base' 'Core'
  Rename go 'main.go' '14:Scale' 'Grow'
  Rename go 'shape\shape.go' '7:Width' 'width'
}
Check 'Go and C: names of C are left alone' {
  Rename cgo 'main.go' '12:add' 'plus'
  Rename cgo 'main.go' '15:scale' 'grow'
  Rename cgo 'main.go' '18:add#1' 'plus'
  Rename cgo 'main.go' '20:count' 'total'
  Rename cgo 'main.go' '21:CString' 'total'
  Rename cgo 'lib.h' '3:lib_sum' 'lib_total'
}
Check 'Java: class with its file, interface method' {
  Rename java 'src\other\Main.java' '9:Circle#2' 'Disc'
  Rename java 'src\demo\Circle.java' '11:area' 'surface'
}
Check 'Lombok: the field and what is made from it' {
  Rename lombok 'src\app\User.java' '14:label' 'title'
  Rename lombok 'src\app\User.java' '15:isAdmin' 'boss'
  Rename lombok 'src\app\User.java' '16:open' 'isReady'
  Rename lombok 'src\app\Use.java' '16:setOpen' 'ready'
  Rename lombok 'src\app\User.java' '17:tags' 'words'
  Rename lombok 'src\app\User.java' '11:id' 'key'
}
Check 'Lombok: prefix, fluent, builder of a constructor' {
  Rename lombok 'src\cfg\Conf.java' '7:mTitle' 'mName'
  Rename lombok 'src\cfg\Conf.java' '8:mPlain' 'plain'
  Rename lombok 'src\app\Fluent.java' '9:bark' 'yap'
  Rename lombok 'src\app\Shop.java' '9:sku' 'article'
}
Check 'Lombok: what overrides, implements or is in the way' {
  Rename lombok 'src\app\User.java' '13:secret' 'hush'
  Rename lombok 'src\app\User.java' '12:name' 'call'
  Rename lombok 'src\app\User.java' '18:size' 'width'
  Rename lombok 'src\app\Named.java' '4:getName' 'getCall'
}
Check 'Lombok: asked at a call' {
  Rename lombok 'src\app\Use.java' '11:getLabel' 'title'
  Rename lombok 'src\app\Use.java' '22:toString' 'text'
}
Check 'Lombok: delegates, withXBy, name constants, val' {
  Rename delegate 'src\app\Engine.java' '4:start' 'launch'
  Rename delegate 'src\app\Use.java' '7:start' 'launch'
  Rename delegate 'src\app\Car.java' '22:start' 'launch'
  Rename delegate 'src\app\Engine.java' '5:stop' 'halt'
  Rename delegate 'src\app\Engine.java' '6:title' 'label'
  Rename delegate 'src\app\Item.java' '11:userName' 'login'
  Rename delegate 'src\app\Item.java' '12:open' 'closed'
  Rename delegate 'src\app\Item.java' '13:lock' 'guard'
  Rename delegate 'src\up\Row.java' '7:userName' 'login'
}
Check 'Java: records' {
  Rename lombok 'src\app\Rec.java' '7:count' 'amount'
  Rename lombok 'src\app\Use.java' '29:count#1' 'amount'
  Rename lombok 'src\app\Pt.java' '3:left' 'west'
  Rename lombok 'src\app\Pt.java' '7:left#1' 'west'
  Rename lombok 'src\app\Range.java' '3:from' 'low'
  Rename lombok 'src\app\Range.java' '4:from' 'low'
  Rename lombok 'src\app\Range.java' '9:from' 'low'
  Rename lombok 'src\app\Range.java' '16:from' 'low'
  Rename lombok 'src\app\Range.java' '3:to' 'high'
  Rename lombok 'src\app\Range.java' '13:end' 'last'
  Rename lombok 'src\app\Range.java' '20:length' 'size'
}
Check 'Rust: field, bound name, trait method' {
  Rename rust 'src\shape.rs' '5:width' 'w2'
  Rename rust 'src\main.rs' '7:height' 'h'
  Rename rust 'src\shape.rs' '9:area' 'size'
}
Check 'Rust: names from macros' {
  Rename macros 'src\main.rs' '25:side' 'edge'
  Rename macros 'src\main.rs' '24:Square' 'Quad'
  Rename macros 'src\main.rs' '25:area#1' 'surface'
  Rename macros 'src\main.rs' '31:first_len' 'len'
  Rename macros 'src\main.rs' '31:first' 'one'
  'in the macro itself:'
  Rename macros 'src\main.rs' '8:area' 'surface'
  Rename macros 'src\main.rs' '8:scale' 'by'
  Rename macros 'src\main.rs' '6:name' 'title'
  Rename macros 'src\main.rs' '20:Square' 'Quad'
}
Check 'Rust: one word of a macro is a method and a field' {
  Rename macros 'src\pair.rs' '9:x' 'left'
  Rename macros 'src\pair.rs' '13:x#1' 'left'
  Rename macros 'src\pair.rs' '16:x#1' 'left'
  Rename macros 'src\pair.rs' '16:x#2' 'left'
}
Check 'Rust: macros called in functions' {
  Rename bodies 'src\main.rs' '25:root' 'top'
  Rename bodies 'src\main.rs' '27:extra' 'more'
  Rename bodies 'src\main.rs' '26:id' 'key'
  Rename bodies 'src\main.rs' '2:id' 'key'
  Rename bodies 'src\main.rs' '3:kids' 'children'
  Rename bodies 'src\main.rs' '6:leaf' 'single'
  Rename bodies 'src\main.rs' '28:made' 'first'
  'taken by a macro and declared again:'
  Rename bodies 'src\main.rs' '47:part' 'piece'
  Rename bodies 'src\main.rs' '48:part' 'piece'
  Rename bodies 'src\main.rs' '49:part' 'piece'
  'in the macro itself:'
  Rename bodies 'src\main.rs' '12:made' 'result'
  Rename bodies 'src\main.rs' '35:STEP' 'ONE'
}
Check 'Rust: made by a derive or a macro of the library' -needs $rust {
  Rename macros 'src\main.rs' '30:clone' 'copy'
  Rename macros 'src\main.rs' '33:with' 'use_it'
}

# ---- the view it takes the place of, and where it does not start
function Refs-State { @((G 'view refs state') -split "`r?`n" | ForEach-Object { $_ -replace ' ms=\d+' -replace ' sel=-?\d+' } | Where-Object { $_ -match '^(mode|\d+\*?\t\d+\t(file|ref))' }) -replace '^mode=.*?(word=\S+) .*?(lost=\d+) (stale=\d+).*', '$1 $2 $3' }
Check 'the references view comes back, and knows the new name' {
  Fresh ts; $script:Source = $Ws
  Open "$Ws\m.ts" '2:18'
  Do-It 'run editor.findReferences'
  $r = Wait 'view refs state' 'busy=0 rows=[1-9]'
  $before = @(Refs-State); State '^sidebar='; $before[0]
  Do-It 'view search rename start fetchItem'; Last-Rename; State '^sidebar='
  Do-It 'run references.next'; "F4: $(Where-Now)"
  Do-It 'run references.next'; "F4: $(Where-Now)"
  Do-It 'run references.previous'; "Shift+F4: $(Where-Now)"
  Do-It 'view search rename cancel'; $r = Wait 'view search rename state' '^none'
  State '^sidebar='; $r = Wait 'view refs state' 'busy=0'
  "cancelled, the references are $(if (($before -join "`n") -ceq (@(Refs-State) -join "`n")) { 'as before' } else { 'DIFFERENT' })"
  Open "$Ws\m.ts" '2:18'
  Do-It 'view search rename start fetchItem'; Last-Rename
  Do-It 'view search rename apply'; Wait 'view search rename last' '^(preview|writing)' -not
  $r = Wait 'view refs state' 'word=fetchItem.*lost=0 stale=0 busy=0(.|\r|\n)*summary=(?!索引)'; if ($r -like 'TIMEOUT*') { $r }
  State '^sidebar='; Refs-State
}
Check 'not in a comparison' {
  Do-It 'run file.saveAll'; $r = Wait 'state' '(?m)^tab=.* dirty' -not
  Do-It "compare $(Join-Path $Of 'm.ts')|$(Path "$Ws\m.ts")"
  $r = Wait 'state' '(?m)^tab=.* \*.*kind=.*[Dd]iff'
  G 'view search rename start other'
  State '^status='
}
Check 'ends' { Stop-Glance }
