# Go, Java and Rust: definitions, hover, completion, references. Go and Java read the small libraries in sdk\ (see
# its README.txt), Rust the installed toolchain's rust-src: those questions are skipped where it is not installed.
Copy-Item -Recurse (Join-Path $Here 'sdk') (Path 'sdk')
[IO.Directory]::CreateDirectory((Path 'sdk\jdk\lib')) | Out-Null
Write-Bytes 'sdk\jdk\release' "JAVA_VERSION=`"21.0.1`"`n"
[IO.Compression.ZipFile]::CreateFromDirectory((Path 'sdk\java'), (Path 'sdk\jdk\lib\src.zip'))
$home_ = if ($env:RUSTUP_HOME) { $env:RUSTUP_HOME } else { "$env:USERPROFILE\.rustup" }
$rust = if (@(Get-Item "$home_\toolchains\*\lib\rustlib\src\rust\library\core\src\lib.rs" -ErrorAction SilentlyContinue)) { '' } else { 'no rust-src' }
$go = Path 'go-home'
Start-Glance '' "[layout]`nside=0" -more @{ GOROOT = (Path 'sdk\go'); GOENV = 'off'; GOPATH = $go; GOMODCACHE = "$go\mod"; JAVA_HOME = (Path 'sdk\jdk'); RUSTUP_HOME = $home_ }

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

$f = 'src\main.rs'
Check 'Rust: parsing and index' { Open-Sample rust; Parses rust; (G 'lang index state') -split "`n" | Select-Object -First 1 | ForEach-Object { Pick $_ @('files', 'decls') } }
Check 'Rust: go to definition' { Question 'goToDefinition' $f @('1:shape', '3:Circle', '9:area', '17:Circle', '17:new', '19:biggest', '20:describe', '22:label') }
Check 'Rust: go to definition in the library' -needs $rust { Question 'goToDefinition' $f @('4:HashMap', '18:vec', '20:println', '21:new', '22:insert', '22:trim', '23:len') }
Check 'Rust: implementations, references' {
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
Check 'Rust macros: from a use' {
  Question 'goToDefinition' $f @('31:Circle', '31:r', '33:area#1', '34:make', '36:next', '39:x')
  Question 'goToDefinition' 'src\other.rs' @('4:clone', '5:area', '5:r#2')
  Question 'findReferences' $f @('33:area', '36:next', '39:x')
}
Check 'Rust macros: from the macro' {
  Question 'goToDefinition' 'src\shapes.rs' @('10:$name', '10:$field', '12:area', '12:twice', '12:$field', '12:scale#2', '18:shape')
  Question 'goToImplementation' 'src\shapes.rs' @('2:Area', '3:area', '11:Area')
  Question 'findReferences' 'src\shapes.rs' @('12:area', '10:$field', '12:scale', '21:twice', '18:shape')
  Question 'goToDefinition' $f @('11:$field', '11:$field#2', '23:first#2', '23:helper', '28:Hits', '28:helper')
  Question 'findReferences' $f @('17:x', '23:make', '23:first', '24:next', '28:Hits')
}
Check 'Rust macros: callers' {
  Callers 'src\shapes.rs' @('3:area', '12:area', '21:twice')
  Callers $f @('6:helper', '17:x', '23:make', '24:next')
}
Check 'Rust macros: hover' -needs $rust { Hover 'src\shapes.rs' @('10:$name', '10:$field', '12:area', '12:twice', '12:scale#2'); Hover $f @('23:make', '24:next', '17:y') }
Check 'Rust macros: every name' -needs $rust { foreach ($n in 'main', 'shapes', 'other') { All-Definitions "src\$n.rs" } }
Check 'ends' { Stop-Glance }
