# Go, Java and Rust: definitions, hover, completion, references. Go and Java read the small libraries in sdk\ (see
# its README.txt), Rust the installed toolchain's rust-src: those questions are skipped where it is not installed.
Copy-Item -Recurse (Join-Path $Here 'sdk') (Path 'sdk')
[IO.Directory]::CreateDirectory((Path 'sdk\jdk\lib')) | Out-Null
Write-Bytes 'sdk\jdk\release' "JAVA_VERSION=`"21.0.1`"`n"
[IO.Compression.ZipFile]::CreateFromDirectory((Path 'sdk\java'), (Path 'sdk\jdk\lib\src.zip'))
$home_ = if ($env:RUSTUP_HOME) { $env:RUSTUP_HOME } else { "$env:USERPROFILE\.rustup" }
$rust = if (@(Get-Item "$home_\toolchains\*\lib\rustlib\src\rust\library\core\src\lib.rs" -ErrorAction SilentlyContinue)) { '' } else { 'no rust-src' }
$go = Path 'go-home'
Start-Glance '' "[layout]`nside=0" -more @{ GOROOT = (Path 'sdk\go'); GOENV = 'off'; GOPATH = $go; GOMODCACHE = "$go\mod"; JAVA_HOME = (Path 'sdk\jdk'); PKG_CONFIG_PATH = (Path 'generated\pc'); PKG_CONFIG_LIBDIR = (Path 'generated\ucrt\lib\pkgconfig'); RUSTUP_HOME = $home_ }

Check 'Go: parsing and index' { Open-Sample go; Parses go; (G 'lang index state') -split "`n" | Select-Object -First 1 | ForEach-Object { Pick $_ @('files', 'decls') } }
Check 'Go: go to definition' { Question 'goToDefinition' 'main.go' @('5:strings', '7:shape', '11:Circle', '11:R', '12:Shape', '13:Println', '13:Area', '13:ToUpper', '13:Name', '14:Biggest', '15:Label') }
Check 'Go: implementations, references, types' {
  Question 'goToImplementation' 'shape\shape.go' @('6:Shape', '7:Area')
  Question 'findReferences' 'shape\shape.go' @('7:Area', '13:Label')
  Question 'goToTypeDefinition' 'main.go' @('14:b')
}
Check 'Go: hover' { Hover 'main.go' @('14:b', '13:ToUpper', '14:Biggest', '13:Area') }
Check 'Go: completion' { Complete 'main.go' 15 @('c.', 's.', 'strings.', 'b.') }
Check 'Go: every name' { All-Definitions 'main.go'; All-Definitions 'shape\shape.go' }

$f = 'src\demo\Main.java'
Check 'Java: parsing and index' { Open-Sample java; Parses java; (G 'lang index state') -split "`n" | Select-Object -First 1 | ForEach-Object { Pick $_ @('files', 'decls') } }
Check 'Java: go to definition' { Question 'goToDefinition' $f @('3:ArrayList', '8:get', '10:area', '17:add', '17:Circle', '18:biggest', '19:println', '19:describe', '19:label', '19:trim', '20:stream', '20:map') }
Check 'Java: implementations, references' {
  Question 'goToImplementation' 'src\demo\Shape.java' @('4:Shape', '5:area')
  Question 'findReferences' 'src\demo\Shape.java' @('5:area', '4:Shape')
}
Check 'Java: hover' { Hover $f @('18:b', '18:biggest', '19:trim', '20:map', '20:c') }
Check 'Java: completion' { Complete $f 20 @('b.', 'all. => add get size stream', 'Math.', 'b.label().', 'String::') }
Check 'Java: every name' { All-Definitions $f; All-Definitions 'src\demo\Circle.java' }

# What Lombok and cgo make of it (samples\generated)
$f = 'src\shop\Use.java'
Check 'Lombok: parsing' { Open-Sample generated; Parses 'generated\src' }
Check 'Lombok: val' {
  Hover $f @('13:names', '14:first', '15:one', '16:two', '17:far', '19:head', '30:in')
  Question 'goToDefinition' $f @('15:getName', '16:getCount', '20:trim', '31:stop')
  Question 'goToDefinition' 'src\own\Plain.java' @('6:val', '9:size#1', '9:size#2')
  Complete $f 19 @('first. => trim length', 'far. => trim', 'head. => trim', 'names. => add get size')
}
Check 'Lombok: @Delegate' {
  Question 'goToDefinition' $f @('10:start', '11:title', '12:speed', '19:get', '27:pong', '28:ping', '29:speed')
  Question 'goToDefinition' 'src\shop\Car.java' @('18:start')
  Hover $f @('10:start', '11:title', '19:get')
  Complete $f 12 @('car.', 'new Garage().', 'new Ping().', 'new Basket<Item>(). => add get size')
  Question 'goToImplementation' 'src\shop\Startable.java' @('4:start')
  Question 'findReferences' 'src\shop\Engine.java' @('7:start')
}
Check 'Lombok: withXBy, name constants, exceptions and the rest' {
  Question 'goToDefinition' $f @('21:withNameBy', '21:withActiveBy', '22:Fields', '22:name', '23:toBuilder', '23:active', '24:ShopException', '32:gross', '32:TAX')
  Hover $f @('21:withNameBy', '21:n', '21:withCountBy', '21:c', '21:a', '21:p', '21:b', '22:name', '24:ShopException', '32:gross')
  Complete $f 22 @('Item.Fields.')
  Question 'findReferences' 'src\shop\Item.java' @('12:name')
}
$f = 'cg\cg.go'
Check 'cgo: pkg-config and flags' {
  Question 'goToDefinition' $f @('49:area', '49:shape_t', '50:color_t', '51:zed_open', '51:FORCED', '52:wide', '52:WIDE', '53:colored', '54:NAME')
  Hover $f @('49:area', '50:c', '51:z', '52:WIDE', '53:k', '54:NAME', '54:SAME')
}
Check 'cgo: two results, helpers, tagged types, macros' {
  Hover $f @('34:cs', '36:n', '37:_type', '37:LIMIT', '38:r', '38:err', '42:err2', '43:m', '44:u', '45:size', '46:p', '47:text', '47:tail', '48:raw', '54:title', '54:ratio', '54:same')
  Question 'goToDefinition' $f @('36:struct_node', '38:walk', '39:Error', '43:enum_mode', '43:ON', '44:union_num')
  Complete $f 52 @('n.', 'c.', 'C. => WIDE NAME CString walk area')
}
Check 'cgo: every name' { All-Definitions $f }

$f = 'src\main.rs'
Check 'Rust: parsing and index' { Open-Sample rust; Parses rust; (G 'lang index state') -split "`n" | Select-Object -First 1 | ForEach-Object { Pick $_ @('files', 'decls') } }
Check 'Rust: go to definition' -needs $rust { Question 'goToDefinition' $f @('1:shape', '3:Circle', '9:area', '17:Circle', '17:new', '19:biggest', '20:describe', '22:label') }
Check 'Rust: go to definition in the library' -needs $rust { Question 'goToDefinition' $f @('4:HashMap', '18:vec', '20:println', '21:new', '22:insert', '22:trim', '23:len') }
Check 'Rust: implementations, references' -needs $rust {
  Question 'goToImplementation' 'src\shape.rs' @('4:Shape')
  Question 'findReferences' 'src\shape.rs' @('5:area', '14:label')
}
Check 'Rust: hover' -needs $rust { Hover $f @('19:b', '19:biggest', '21:m', '22:trim', '23:n') }
Check 'Rust: completion' -needs $rust { Complete $f 23 @('b. => area name describe', 'all. => push len iter', 'm.', 'Circle:: => new area', 'b.label. => push_str trim to_uppercase') }
Check 'Rust: every name' -needs $rust { All-Definitions $f; All-Definitions 'src\shape.rs' }
Check 'Rust: braces in constant arguments' { Copy-Item -Recurse (Join-Path $Here 'samples\rustparse') (Path 'rustparse'); Parses rustparse }
# What macro_rules! and derive make, asked from a use and from the name in the macro (or in what its call is given)
function Callers([string]$file, [string[]]$at) {
  foreach ($a in $at) {
    Open "$Source\$file" (At $file $a)
    Do-It 'view refs clear' 'run editor.showIncomingCalls'
    $s = Wait 'view refs state' 'mode=calls.* busy=0 rows=[2-9]' 10
    if ($s -notlike 'TIMEOUT*') { $s = @($s -split "`r?`n" | ForEach-Object { $p = $_ -split "`t"; if ($p.Count -ge 8 -and $p[1] -ne '0') { "$($p[3]) in $($p[4]), line $($p[7].Trim())" } }) -join ' ; ' }
    "$a <- $s"
  }
}
$f = 'src\main.rs'
Check 'Rust macros: parsing and index' { Open-Sample rustmacro; Parses rustmacro; (G 'lang index state') -split "`n" | Select-Object -First 1 | ForEach-Object { Pick $_ @('files', 'decls') } }
Check 'Rust macros: from a use' -needs $rust {
  Question 'goToDefinition' $f @('31:Circle', '31:r', '33:area#1', '34:make', '36:next', '39:x')
  Question 'goToDefinition' 'src\other.rs' @('4:clone', '5:area', '5:r#2')
  Question 'findReferences' $f @('33:area', '36:next', '39:x')
}
Check 'Rust macros: from the macro' -needs $rust {
  Question 'goToDefinition' 'src\shapes.rs' @('10:$name', '10:$field', '12:area', '12:twice', '12:$field', '12:scale#2', '18:shape')
  Question 'goToImplementation' 'src\shapes.rs' @('2:Area', '3:area', '11:Area')
  Question 'findReferences' 'src\shapes.rs' @('12:area', '10:$field', '12:scale', '21:twice', '18:shape')
  Question 'goToDefinition' $f @('11:$field', '11:$field#2', '23:first#2', '23:helper', '28:Hits', '28:helper')
  Question 'findReferences' $f @('17:x', '23:make', '23:first', '24:next', '28:Hits')
}
Check 'Rust macros: callers' -needs $rust {
  Callers 'src\shapes.rs' @('3:area', '12:area', '21:twice')
  Callers $f @('6:helper', '17:x', '23:make', '24:next')
}
Check 'Rust macros: hover' -needs $rust { Hover 'src\shapes.rs' @('10:$name', '10:$field', '12:area', '12:twice', '12:scale#2'); Hover $f @('23:make', '24:next', '17:y') }
Check 'Rust macros: every name' -needs $rust { foreach ($n in 'main', 'shapes', 'other') { All-Definitions "src\$n.rs" } }
# Macros called in functions: their arguments, what they declare and what they give
Check 'Rust macros in functions: parsing' { Open-Sample rustbody; Parses rustbody }
Check 'Rust macros in functions: from a use' -needs $rust {
  Question 'goToDefinition' $f @('12:price', '17:total', '20:y', '39:it#2', '39:price', '56:helper', '63:sum')
  Question 'findReferences' $f @('17:total', '18:y', '20:y', '37:sum', '52:kept', '55:helper')
  Question 'findReferences' 'src\shop.rs' @('5:price', '29:add')
}
Check 'Rust macros in functions: from the macro' {
  Question 'goToDefinition' 'src\macros.rs' @('3:shop', '3:add', '3:Item', '20:e', '43:out')
  Question 'findReferences' 'src\macros.rs' @('21:v', '41:out')
  Question 'goToDefinition' $f @('48:kept', '48:OFFSET')
  Question 'findReferences' $f @('47:kept', '51:OFFSET')
}
Check 'Rust macros in functions: hover' -needs $rust { Hover $f @('11:first', '13:names', '17:total', '20:y', '35:one', '37:sum', '39:it', '39:r', '47:kept') }
Check 'Rust macros in functions: completion' -needs $rust { Complete $f 40 @('one. => name price', 'r. => len push', 'let q = pick!(shop, 0); q. => name price', 'let q = twice!(one. => name price', 'ShopError:: => Missing Empty'); Complete $f 20 @('names. => push len') }
Check 'Rust macros in functions: names that are seen' -needs $rust {
  (G "lang ws open $(Path $Source)") -replace ' ms=\d+'
  foreach ($a in '20:5', '41:8', '53:20') { "$a -> " + ((Lib-Text (G "lang ws members $(Path "$Source\$f"):$a")) -split "`r?`n" -match ' (Local|Param) ' -join ' ; ') }
}
Check 'Rust macros in functions: callers' { Callers $f @('55:helper'); Callers 'src\shop.rs' @('29:add', '32:find', '35:sum') }
Check 'Rust macros in functions: every name' -needs $rust { foreach ($n in 'main', 'shop') { All-Definitions "src\$n.rs" } }
Check 'Rust macros in functions: a macro that is put right in another file' {
  Open-Sample rustfix; Question 'goToDefinition' 'src\main.rs' @('11:copy')
  $m = Path 'rustfix\src\macros.rs'; [IO.File]::WriteAllText($m, [IO.File]::ReadAllText($m).Replace('($name:ident) => { let $name = 1; }', '($name:ident, $e:expr) => { let $name = $e; }'))
  for ($n = 0; $n -lt 40; $n++) { $r = Question 'goToDefinition' 'src\main.rs' @('11:copy'); if ($r -notmatch 'STAYED') { break }; Start-Sleep -Milliseconds 250 }
  $r
}
Check 'ends' { Stop-Glance }
