# Creates the git workspaces of the regression suite from scratch: the same commits (and hashes) every time.
#   make-workspaces.ps1 [-out <folder>] [-only merge,changes,history,modules,gitdetails]      (run.ps1 makes its own copies)
# Histories are written with git fast-import (one process each). The person's git configuration is neither read nor
# changed: GIT_CONFIG_GLOBAL points to a file in <folder>. ASCII only: other characters as `u{...}.
param([string]$out, [string[]]$only = @('merge', 'changes', 'history', 'modules', 'gitdetails'))
$ErrorActionPreference = 'Stop'
if (-not $out) { $out = Join-Path $PSScriptRoot '..\..\build\regress\ws' }
$out = [IO.Path]::GetFullPath($out)
$utf8 = [Text.UTF8Encoding]::new($false)
[Text.Encoding]::RegisterProvider([Text.CodePagesEncodingProvider]::Instance)
$gbk = [Text.Encoding]::GetEncoding(936)
[IO.Directory]::CreateDirectory($out) | Out-Null

# The environment for git, here and in the test instances (run.ps1 uses the same)
$config = Join-Path $out 'gitconfig'
[IO.File]::WriteAllText($config, @"
[user]
	name = Tess Tester
	email = tess@example.com
[init]
	defaultBranch = main
[core]
	autocrlf = false
[protocol "file"]
	allow = always
[advice]
	detachedHead = false
[gc]
	auto = 0
"@.Replace("`r", ''), $utf8)
$gitEnv = @{ GIT_CONFIG_GLOBAL = $config; GIT_CONFIG_NOSYSTEM = '1'; GIT_CEILING_DIRECTORIES = $out.Replace('\', '/'); GIT_TERMINAL_PROMPT = '0'
             GIT_AUTHOR_DATE = '1717236000 +0800'; GIT_COMMITTER_DATE = '1717236000 +0800'; GIT_DIR = $null; GIT_WORK_TREE = $null; GIT_INDEX_FILE = $null
             GIT_AUTHOR_NAME = $null; GIT_AUTHOR_EMAIL = $null; GIT_COMMITTER_NAME = $null; GIT_COMMITTER_EMAIL = $null }   # (they would change the hashes)

function Invoke-Git([string]$dir, [string[]]$arguments, [byte[]]$stdin, [switch]$mayFail) {
  $si = [Diagnostics.ProcessStartInfo]::new('git')
  $si.WorkingDirectory = $dir; $si.UseShellExecute = $false; $si.CreateNoWindow = $true
  $si.RedirectStandardOutput = $si.RedirectStandardError = $si.RedirectStandardInput = $true
  $si.StandardOutputEncoding = $si.StandardErrorEncoding = $utf8
  foreach ($k in $gitEnv.Keys) { if ($null -eq $gitEnv[$k]) { $si.Environment.Remove($k) | Out-Null } else { $si.Environment[$k] = $gitEnv[$k] } }
  foreach ($a in $arguments) { $si.ArgumentList.Add($a) }
  $p = [Diagnostics.Process]::Start($si)
  $o = $p.StandardOutput.ReadToEndAsync(); $e = $p.StandardError.ReadToEndAsync()
  if ($stdin) { $p.StandardInput.BaseStream.Write($stdin, 0, $stdin.Length) }
  $p.StandardInput.Close(); $p.WaitForExit()
  if ($p.ExitCode -and -not $mayFail) { throw "git $($arguments -join ' ') in ${dir}: exit code $($p.ExitCode)`n$($e.Result)" }
  $o.Result.TrimEnd("`n")
}

# A fast-import stream. Files: path -> text (UTF-8, line ends as given), byte[], $null (deleted) or 'gitlink:<hash>'.
$people = @{ ann = 'Ann Lee <ann@example.com>'; bob = 'Bob Stone <bob@example.com>'; cid = "`u{738B}`u{4E94} <wang@example.com>" }
function New-Stream { @{ s = [IO.MemoryStream]::new(); mark = 0; at = 1709251200 } }   # 2024-03-01 00:00:00 UTC, a day per commit
function Add-Bytes($st, [byte[]]$b) { $st.s.Write($b, 0, $b.Length) }
function Add-Text($st, [string]$t) { Add-Bytes $st $utf8.GetBytes($t) }
function Add-Data($st, $v) { $b = if ($v -is [byte[]]) { $v } else { $utf8.GetBytes([string]$v) }; Add-Text $st "data $($b.Length)`n"; Add-Bytes $st $b; Add-Text $st "`n" }
function Add-Commit($st, [string]$ref, [string]$who, [string]$message, $files, [int]$from = 0, [int]$merge = 0) {
  $st.mark++; $st.at += 86400
  Add-Text $st "commit $ref`nmark :$($st.mark)`nauthor $($people[$who]) $($st.at) +0800`ncommitter $($people[$who]) $($st.at) +0800`n"
  Add-Data $st $message
  if ($from) { Add-Text $st "from :$from`n" }
  if ($merge) { Add-Text $st "merge :$merge`n" }
  foreach ($f in $files.Keys) {
    $v = $files[$f]
    if ($null -eq $v) { Add-Text $st "D $f`n" }
    elseif ($v -is [string] -and $v.StartsWith('gitlink:')) { Add-Text $st "M 160000 $($v.Substring(8)) $f`n" }
    else { Add-Text $st "M 100644 inline $f`n"; Add-Data $st $v }
  }
  Add-Text $st "`n"
  $st.mark
}
function New-Repo([string]$name) {
  $dir = Join-Path $out $name
  if (Test-Path -LiteralPath $dir) { Remove-Item -LiteralPath $dir -Recurse -Force }
  [IO.Directory]::CreateDirectory($dir) | Out-Null
  Invoke-Git $dir @('init', '-q') | Out-Null
  $dir
}
function Import-Stream([string]$dir, $st) {
  Add-Text $st "done`n"
  Invoke-Git $dir @('fast-import', '--quiet', '--done') $st.s.ToArray() | Out-Null
  Invoke-Git $dir @('reset', '-q', '--hard', 'main') | Out-Null
}
function Write-File([string]$dir, [string]$rel, $v) {
  $p = Join-Path $dir $rel
  [IO.Directory]::CreateDirectory([IO.Path]::GetDirectoryName($p)) | Out-Null
  [IO.File]::WriteAllBytes($p, $(if ($v -is [byte[]]) { $v } else { $utf8.GetBytes([string]$v) }))
}
function Lines([string[]]$l, [string]$eol = "`n") { ($l -join $eol) + $eol }

# ---- merge: shape.py by three people over five commits, a merge stopped at two conflicts in it
function New-Merge {
  $dir = New-Repo 'merge'
  $st = New-Stream
  $v1 = Lines @('"""Shapes."""', 'import math', '', '', 'class Circle:', '    def __init__(self, r):', '        self.r = r', '',
    '    def area(self):', '        return 3.14 * self.r ** 2', '', '    def scaled(self, k):', '        return Circle(self.r * k)', '', '', 'def biggest(items):', '    best = items[0]', '    for it in items:',
    '        if it.area() > best.area():', '            best = it', '    return best')
  $v2 = $v1.Replace('"""Shapes."""', '"""Shapes with an area."""').Replace("        self.r = r`n", "        self.r = r`n        self.name = `"circle`"`n")
  $v3 = $v2.Replace("    return best`n", "    return best`n`n`ndef total(items):`n    return sum(s.area() for s in items)`n")
  $mine = $v3.Replace('3.14 * self.r ** 2', 'math.pi * self.r ** 2').Replace("    best = items[0]`n", "    best = next(iter(items))`n")
  $theirs = $v3.Replace('return 3.14 * self.r ** 2', 'return round(3.14159 * self.r * self.r, 2)').Replace("    best = items[0]`n", "    if not items:`n        return None`n    best = items[0]`n")
  $a = Add-Commit $st 'refs/heads/main' ann 'Shapes: circle and biggest' ([ordered]@{ 'shape.py' = $v1; 'README.md' = "# Shapes`n" })
  $a = Add-Commit $st 'refs/heads/main' bob 'Circles have a name' @{ 'shape.py' = $v2 }
  $base = Add-Commit $st 'refs/heads/main' cid "`u{6C42}`u{603B}`u{9762}`u{79EF}" @{ 'shape.py' = $v3 }
  $a = Add-Commit $st 'refs/heads/main' ann 'Use math.pi, accept any iterable' @{ 'shape.py' = $mine } 
  $a = Add-Commit $st 'refs/heads/feature' bob 'Round areas, biggest of nothing is None' ([ordered]@{ 'shape.py' = $theirs; 'notes.txt' = "rounded to 2 digits`n" }) $base
  Import-Stream $dir $st
  Invoke-Git $dir @('merge', '-q', 'feature') -mayFail | Out-Null
  if (-not (Test-Path "$dir\.git\MERGE_HEAD")) { throw 'the merge did not stop at conflicts' }
}

# ---- changes: every kind of change at once
function New-Changes {
  $dir = New-Repo 'changes'
  $st = New-Stream
  $math = Lines @('#include "math.h"', '', '/* Adds two numbers. */', 'int add(int a, int b) {', '  return a + b;', '}', '', 'int sub(int a, int b) {',
    '  return a - b;', '}', '', 'int mul(int a, int b) {', '  return a * b;', '}', '', 'int twice(int a) {', '  return add(a, a);', '}')
  $calc = Lines (1..40 | ForEach-Object { "int value_$_ = $_;" })
  $crlf = Lines @('first', 'second', 'third', 'fourth') "`r`n"
  $cn = Lines @("`u{7B2C}`u{4E00}`u{884C}", "`u{7B2C}`u{4E8C}`u{884C}", "`u{7B2C}`u{4E09}`u{884C}")
  $cnName = "`u{4E2D}`u{6587} `u{6587}`u{4EF6}.txt"
  $long = Lines (1..12 | ForEach-Object { "a line that stays the same, number $_" })
  $files = [ordered]@{ 'src/math.c' = $math.Replace("int twice(int a) {`n  return add(a, a);`n}`n", "int twice(int a) {`n  return a + a;`n}`n"); 'README.md' = "# Changes`n`nThe first text.`n" }
  $x = Add-Commit $st 'refs/heads/main' ann 'First files' $files
  $files = [ordered]@{ 'src/math.c' = $math; 'src/calc.c' = $calc; 'crlf.txt' = $crlf; $cnName = $cn; 'gbk.txt' = $gbk.GetBytes((Lines @("`u{7F16}`u{7801}`u{6D4B}`u{8BD5}", 'plain', "`u{7ED3}`u{675F}") "`r`n"))
    'docs/old-name.txt' = $long; 'gone.txt' = "goes away`n"; 'gone-staged.txt' = "goes away too`n"; 'whole.txt' = "one`ntwo`n" }
  $x = Add-Commit $st 'refs/heads/main' bob "More files: `u{4E2D}`u{6587}" $files
  Import-Stream $dir $st
  # staged
  Write-File $dir 'src/math.c' $math.Replace('  return a + b;', "  /* no overflow check */`n  return a + b;")
  Move-Item "$dir\docs\old-name.txt" "$dir\docs\new-name.txt"
  Remove-Item "$dir\gone-staged.txt"
  Write-File $dir 'staged-new.txt' "new and staged`n"
  Invoke-Git $dir @('add', '-A') | Out-Null
  # not staged
  Write-File $dir 'src/math.c' $math.Replace('  return a + b;', "  /* no overflow check */`n  return a + b;").Replace('  return a * b;', "  int r = a * b;`n  return r;")
  $edited = $calc.Replace("int value_3 = 3;`n", "int value_3 = 33;`n").Replace("int value_20 = 20;`n", "int value_20 = 20;`nint extra_a = 1;`nint extra_b = 2;`nint extra_c = 3;`n").Replace("int value_37 = 37;`n", '')
  Write-File $dir 'src/calc.c' $edited
  Write-File $dir 'crlf.txt' $crlf.Replace('second', 'SECOND')
  Write-File $dir $cnName $cn.Replace("`u{4E8C}", "`u{8D30}")
  Write-File $dir 'gbk.txt' $gbk.GetBytes((Lines @("`u{7F16}`u{7801}`u{6D4B}`u{8BD5}", 'plain text', "`u{7ED3}`u{675F}") "`r`n"))
  Write-File $dir 'README.md' "# Changes`n`nThe second text.`n"
  Remove-Item "$dir\gone.txt"
  # untracked
  Write-File $dir 'gen/f1.txt' "1`n"
  Write-File $dir 'gen/f10.txt' "10`n"
  Write-File $dir "`u{65B0}`u{5EFA}.md" "# `u{65B0}`n"
}

# ---- history: branches, two merges, tags, a remote branch, a renamed file, a stash
function New-History {
  $dir = New-Repo 'history'
  $st = New-Stream
  $app = 'int main() { return 0; }'
  $c1 = Add-Commit $st 'refs/heads/main' ann 'Project skeleton' ([ordered]@{ 'README.md' = "# Demo`n"; 'src/app/main.c' = "$app`n"; 'src/app/util/str.c' = "// strings`n"; 'src/app/util/str.h' = "#pragma once`n"; 'docs/guide.md' = "Guide`n" })
  $c2 = Add-Commit $st 'refs/heads/main' bob 'Read the settings' ([ordered]@{ 'src/app/main.c' = "// settings`n$app`n"; 'conf/app.ini' = "[app]`nport=80`n" })
  $f1 = Add-Commit $st 'refs/heads/feature/login' cid "`u{767B}`u{5F55}`u{9875}" ([ordered]@{ 'src/login/form.c' = "int form;`n"; 'src/login/form.h' = "extern int form;`n" }) $c2
  $f2 = Add-Commit $st 'refs/heads/feature/login' cid "`u{767B}`u{5F55}: remember me" @{ 'src/login/form.c' = "int form;`nint remember;`n" }
  $c3 = Add-Commit $st 'refs/heads/main' ann "Port 8080`n`nThe old port needs an administrator.`nSecond line of the text." @{ 'conf/app.ini' = "[app]`nport=8080`n" } $c2
  $m1 = Add-Commit $st 'refs/heads/main' ann "Merge branch 'feature/login'" ([ordered]@{ 'src/login/form.c' = "int form;`nint remember;`n"; 'src/login/form.h' = "extern int form;`n" }) $c3 $f2
  Add-Text $st "reset refs/tags/v1.0`nfrom :$m1`n`n"
  $h1 = Add-Commit $st 'refs/heads/hotfix' bob 'Hotfix: no crash without settings' @{ 'src/app/main.c' = "// settings, may be missing`n$app`n" } $m1
  $c4 = Add-Commit $st 'refs/heads/main' bob 'Rename the guide' ([ordered]@{ 'docs/guide.md' = $null; 'docs/manual.md' = "Guide`n" }) $m1
  $m2 = Add-Commit $st 'refs/heads/main' bob "Merge branch 'hotfix'" @{ 'src/app/main.c' = "// settings, may be missing`n$app`n" } $c4 $h1
  Add-Text $st "tag v1.1`nfrom :$m2`ntagger $($people.ann) $($st.at) +0800`n"; Add-Data $st 'Version 1.1'
  Add-Text $st "reset refs/remotes/origin/main`nfrom :$m2`n`n"
  $c5 = Add-Commit $st 'refs/heads/main' ann 'Not pushed yet' @{ 'README.md' = "# Demo`n`nA small program.`n" } $m2
  $w1 = Add-Commit $st 'refs/heads/wip' cid 'Work in progress' ([ordered]@{ 'src/wip.c' = "int wip;`n"; 'README.md' = "# Demo (wip)`n"; 'conf/app.ini' = $null }) $m1
  Import-Stream $dir $st
  Invoke-Git $dir @('remote', 'add', 'origin', '../nowhere.git') | Out-Null
  Invoke-Git $dir @('branch', '-q', '--set-upstream-to=origin/main', 'main') | Out-Null
  Write-File $dir 'conf/app.ini' "[app]`nport=9090`n"
  Invoke-Git $dir @('stash', 'push', '-q', '-m', 'try port 9090') | Out-Null
}

# ---- modules: a repository with one submodule checked out (with a change in it), one not, and a second worktree
function New-Modules {
  $sub = New-Repo 'modules-lib'
  $st = New-Stream
  $a = Add-Commit $st 'refs/heads/main' ann 'Library' @{ 'lib.c' = "int lib;`n" }
  Import-Stream $sub $st
  $hash = Invoke-Git $sub @('rev-parse', 'HEAD')
  $dir = New-Repo 'modules'
  $st = New-Stream
  $modules = "[submodule `"libs/one`"]`n`tpath = libs/one`n`turl = ../modules-lib`n[submodule `"libs/two`"]`n`tpath = libs/two`n`turl = ../modules-lib`n"
  $a = Add-Commit $st 'refs/heads/main' bob 'With two submodules' ([ordered]@{ '.gitmodules' = $modules; 'app.c' = "int app;`n"; 'libs/one' = "gitlink:$hash"; 'libs/two' = "gitlink:$hash" })
  $b = Add-Commit $st 'refs/heads/side' ann 'Beside' @{ 'side.c' = "int side;`n" } $a
  Import-Stream $dir $st
  Invoke-Git $dir @('submodule', '--quiet', 'update', '--init', 'libs/one') | Out-Null
  Write-File $dir 'libs/one/lib.c' "int lib;`nint more;`n"
  $tree = Join-Path $out 'modules-side'
  if (Test-Path -LiteralPath $tree) { Remove-Item -LiteralPath $tree -Recurse -Force }
  Invoke-Git $dir @('worktree', 'add', '-q', '../modules-side', 'side') | Out-Null
}

# ---- gitdetails: files renamed in a commit, in the index and (git add -N) in the working tree; lines ended by a lone CR
function New-GitDetails {
  $dir = New-Repo 'gitdetails'
  $st = New-Stream
  $text = Lines (1..12 | ForEach-Object { "line number $_ of the text" })
  $cr = "one`rtwo`nthree`rfour`nfive`nsix`nseven`n"
  $first = [ordered]@{ 'src/alpha.txt' = $text; 'a/same.txt' = $text.Replace('text', 'other text'); 'b.txt' = $text.Replace('text', 'third text'); 'cr.txt' = $cr
    'plain.txt' = Lines (1..9 | ForEach-Object { "plain $_" }) }
  $x = Add-Commit $st 'refs/heads/main' ann 'All the files' $first
  Add-Text $st "reset refs/heads/start`nfrom :$x`n`n"
  $beta = $text.Replace('number 6 ', 'number six ')
  $x = Add-Commit $st 'refs/heads/main' bob 'Alpha is beta' ([ordered]@{ 'src/alpha.txt' = $null; 'src/beta.txt' = $beta }) $x
  $x = Add-Commit $st 'refs/heads/main' bob 'A lone CR more' @{ 'cr.txt' = $cr.Replace('five', 'FIVE') } $x
  Import-Stream $dir $st
  # staged: a new name with two changed lines, another folder with one
  Remove-Item "$dir\src\beta.txt"; Remove-Item "$dir\a\same.txt"
  Write-File $dir 'src/gamma.txt' $beta.Replace('number 2 ', 'number two ').Replace('number 11 ', 'number eleven ')
  Write-File $dir 'c/same.txt' $text.Replace('text', 'other text').Replace('number 3 ', 'number three ')
  Invoke-Git $dir @('add', '-A') | Out-Null
  # not staged
  Remove-Item "$dir\b.txt"
  Write-File $dir 'd.txt' $text.Replace('text', 'third text').Replace('number 1 ', 'number one ').Replace('number 8 ', 'number eight ')
  Invoke-Git $dir @('add', '-N', 'd.txt') | Out-Null
  Write-File $dir 'cr.txt' $cr.Replace('five', 'FIVE').Replace('four', 'FOUR').Replace("six`n", '')
  Write-File $dir 'plain.txt' (Lines ('plain 1', 'plain two', 'plain 3', 'plain 4', 'plain five', 'plain 6', 'plain 7', 'plain 8', 'plain nine'))
}

foreach ($n in $only) {
  switch ($n) {
    'merge' { New-Merge } 'changes' { New-Changes } 'history' { New-History } 'modules' { New-Modules } 'gitdetails' { New-GitDetails }
    default { throw "no such workspace: $n" }
  }
}
