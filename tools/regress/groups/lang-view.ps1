# What is built on the resolvers: colours, the parameter hint, the references view, hierarchies, the languages inside
# a comparison, and code that is generated (Lombok, cgo).
Start-Glance '' "[layout]`nside=0"

function Tones([string]$file, [int[]]$lines) {
  Open "$Source\$file"
  Start-Sleep -Milliseconds 500   # (until it asks: the state is that of the document before)
  $r = Wait 'view editor tones state' 'done=1 asking=0 .*busy=0'; if ($r -like 'TIMEOUT*') { $r }
  foreach ($l in $lines) { "${l}: " + (G "view editor tones $l") }
}
function Hint([string]$file, [string[]]$at) {
  foreach ($a in $at) {
    Open "$Source\$file" $a
    Do-It 'run editor.triggerParameterHints' 'view editor sig show'
    "$a -> " + (Lib-Text ((Wait 'view editor sig' '^pending' -not) -replace ' \| at=.*'))
    Do-It 'view editor sig esc'
  }
}
# The rows of the references view, without what only says how they are drawn
function View-Rows { ((G 'view refs state') -split "`r?`n" | Where-Object { $_ -match "^\d+\*?`t" }) -replace "`t", ' | ' | ForEach-Object { Lib-Text $_ } }
function Hierarchy([string]$cmd, [string]$file, [string]$at) {
  Open "$Source\$file" (At $file $at)
  Do-It 'view refs clear' "run $cmd"
  $r = Wait 'view refs state' 'busy=0 rows=[2-9]'; if ($r -like 'TIMEOUT*') { return $r }
  "$at"; View-Rows
}
$hier = 'editor.showCallHierarchy'; $types = 'editor.showTypeHierarchy'

Check 'colours by meaning' {
  Open-Sample ts; Tones 'main.ts' @(2, 3, 4, 5, 6)
  Open-Sample cpp; Tones 'a.cpp' @(13, 24, 36, 52)
  Open-Sample py; Tones 'main.py' @(9, 14, 15, 20)
}
Check 'parameter hint' {
  Open-Sample ts; Hint 'main.ts' @('3:18', '3:23', '5:27', '1:3')
  Open-Sample cpp; Hint 'a.cpp' @('35:12', '35:28', '36:38')
  Open-Sample made; Hint 'demo\Use.java' @('5:21')
}
Check 'references view: kinds, one entry taken out, changed code' {
  Open-Sample cpp
  Open 'cpp\a.cpp' '7:8'
  Do-It 'view refs clear' 'run editor.findReferences'
  $r = Wait 'view refs state' 'busy=0 rows=[2-9]'; if ($r -like 'TIMEOUT*') { $r }
  View-Rows
  '- writes'; Do-It 'view refs show 1'; View-Rows
  Do-It 'view refs show 0' 'view refs dismiss 2'; '- without row 2'; View-Rows
  Do-It 'goto 1:1' 'key enter'; Start-Sleep -Milliseconds 700
  '- a line further down'; View-Rows
  Do-It 'run file.revert'
}
Check 'calls and types' {
  Open-Sample cpp; Hierarchy $hier 'a.cpp' '10:Make'; Hierarchy $types 'a.cpp' '41:Shape'
  Open-Sample py; Hierarchy $hier 'pkg\shapes.py' '11:area'; Hierarchy $types 'pkg\shapes.py' '5:Shape'
  Open-Sample java; Hierarchy $hier 'src\demo\Shape.java' '5:area'
  Open-Sample ts; Hierarchy $hier 'm.ts' '2:pick'
}
Check 'inside a comparison' {
  Copy-Item -Recurse (Join-Path $Here 'samples\ts') (Path 'tsdiff')
  Git tsdiff @('init', '-q', '-b', 'main') | Out-Null; Git tsdiff @('add', '-A') | Out-Null; Git tsdiff @('-c', 'user.name=t', '-c', 'user.email=t@t', 'commit', '-qm', 'base')
  $f = Path 'tsdiff\main.ts'
  [IO.File]::WriteAllText($f, [IO.File]::ReadAllText($f).Replace('one!.label.toUpperCase()', '"up " + one!.label'))
  $script:Source = 'tsdiff'
  Do-It 'run editor.closeAll' "folder $(Path tsdiff)"
  $r = Wait 'view scm state' 'change g2 .*main\.ts'; $r2 = Wait 'lang index wait 300' '^idle' 60
  $row = [regex]::Match($r, '(?m)^(\d+) change g2 .*main\.ts').Groups[1].Value
  Do-It "view scm open $row"
  $r = Wait 'view editor diff.info' 'rows=[1-9].* loading=0'; if ($r -like 'TIMEOUT*') { $r }
  foreach ($q in 'L 4 23', 'R 4 27', 'R 3 14') {   # toUpperCase in the old text, label in the new one, pick
    Do-It "view editor diff.caret $q" 'view editor diff.tip at'
    "$q -> " + (Lib-Text ((Wait 'view editor diff.tip' '.' 5) -split "`r?`n" | Select-Object -First 1))
    Do-It 'view refs clear' 'run editor.findReferences'
    $r = Wait 'view refs state' 'busy=0 rows=[2-9]'; if ($r -like 'TIMEOUT*') { $r }
    @(View-Rows | Where-Object { $_ -notmatch '<library>' })
  }
  Do-It 'view editor diff.caret R 3 14' 'run editor.goToDefinition'
  Wait 'state' '(?m)^tab=.* \*(\(preview\))?m\.ts' | Out-Null
  Tab; State '^cursor'
}
Check 'Lombok' {
  Open-Sample made
  Question 'goToDefinition' 'demo\Use.java' @('5:setActive', '6:builder', '6:name', '6:withId', '7:getName', '7:isActive')
  Question 'findReferences' 'demo\User.java' @('8:name', '9:active', '10:id')
  Hover 'demo\Use.java' @('7:getName', '6:v')
}
Check 'an annotation of the package goes before import lombok.*' { Question 'goToDefinition' 'own\Plain.java' @('7:Plain', '7:getSize') }
Check 'cgo' {
  Question 'goToDefinition' 'native\native.go' @('11:point', '12:x', '13:norm', '13:twice', '13:LIMIT')
  Hover 'native\native.go' @('13:norm', '13:twice', '13:y', '13:LIMIT')
}
Check 'ends' { Stop-Glance }
