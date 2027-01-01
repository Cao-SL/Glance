# The regression suite: drives a glance.exe through its remote commands and compares what it says with expected\*.txt.
#   run.ps1 [-exe <glance.exe>] [-only <group>[,<group>...]] [-accept] [-jobs 3] [-visible] [-keep] [-slow 2]
# See README.md in this folder. Needs PowerShell 7 and git. Exit code: 0 all passed, 1 something differs, 2 cannot run.
param(
  [string]$exe = (Join-Path $PSScriptRoot '..\..\dist\glance.exe'),
  [string[]]$only,          # these groups
  [switch]$accept,          # writes the output as the new expected output (read the diff before committing it)
  [ValidateRange(1, 3)][int]$jobs = 3,
  [switch]$visible,         # shows the windows on this desktop (to look at; they take the focus from each other)
  [switch]$keep,            # leaves the run's folder
  [double]$slow = 2,        # factor for every timeout
  [string]$expected = (Join-Path $PSScriptRoot 'expected')
)
$ErrorActionPreference = 'Stop'
if ($PSVersionTable.PSVersion.Major -lt 7) { 'PowerShell 7 is needed (pwsh)'; exit 2 }
$here = $PSScriptRoot
$utf8 = [Text.UTF8Encoding]::new($false)
[Console]::OutputEncoding = $utf8
$PSStyle.OutputRendering = 'PlainText'
if (-not (Test-Path -LiteralPath $exe -PathType Leaf)) { "no such exe: $exe"; exit 2 }
if (-not (Get-Command git -CommandType Application -ErrorAction SilentlyContinue)) { 'git is needed'; exit 2 }
$exe = (Resolve-Path -LiteralPath $exe).Path
$all = @(Get-ChildItem -LiteralPath "$here\groups" -Filter *.ps1 | ForEach-Object BaseName)
$groups = if ($only) { @($only | ForEach-Object { $_ -split ',' }) } else { $all }
foreach ($g in $groups) { if ($g -notin $all) { "no such group: $g (there are: $($all -join ', '))"; exit 2 } }
# (the longest first, so that the last one does not run alone)
$first = @('changes', 'history', 'lang-go-java-rust', 'lang-cs-cpp', 'modules')
$groups = @($first | Where-Object { $_ -in $groups }) + @($groups | Where-Object { $_ -notin $first })

# Everything of a run is in run\<process id>. What is left of a run that was ended is closed and removed first: only
# processes started from that folder.
$runs = [IO.Path]::GetFullPath((Join-Path $here '..\..\build\regress\run'))
[IO.Directory]::CreateDirectory($runs) | Out-Null
function Clear-Run([string]$dir) {
  Get-Process glance -ErrorAction SilentlyContinue | Where-Object { $_.Path -and $_.Path.StartsWith($dir + '\', [StringComparison]::OrdinalIgnoreCase) } |
    ForEach-Object { try { $_.Kill($true); $_.WaitForExit(5000) | Out-Null } catch {} }
  for ($i = 0; $i -lt 20 -and (Test-Path -LiteralPath $dir); $i++) {
    try { Remove-Item -LiteralPath $dir -Recurse -Force -ErrorAction Stop } catch { Start-Sleep -Milliseconds 200 }
  }
}
foreach ($d in Get-ChildItem -LiteralPath $runs -Directory) {
  if ($d.Name -match '^\d+$' -and $d.Name -ne "$PID" -and (Get-Process -Id ([int]$d.Name) -ErrorAction SilentlyContinue | Where-Object { $_.ProcessName -in 'pwsh', 'powershell' })) { continue }
  Clear-Run $d.FullName
}
$run = Join-Path $runs $PID
[IO.Directory]::CreateDirectory($run) | Out-Null
$watch = [Diagnostics.Stopwatch]::StartNew()
$failed = 0; $passed = 0; $skipped = 0

# The lines of "## name" sections
function Read-Expected([string]$file) {
  $map = [ordered]@{}; $name = $null
  if (Test-Path -LiteralPath $file) {
    foreach ($l in [IO.File]::ReadAllText($file, $utf8).Replace("`r", '').TrimEnd("`n") -split "`n") {
      if ($l.StartsWith('## ')) { $name = $l.Substring(3); $map[$name] = [Collections.Generic.List[string]]::new() } elseif ($name) { $map[$name].Add($l.Substring([Math]::Min(2, $l.Length))) }
    }
  }
  $map
}
# "-" expected, "+" now: the lines outside the longest common subsequence
function Compare-Lines([string[]]$a, [string[]]$b) {
  $n = $a.Count; $m = $b.Count
  $t = [int[, ]]::new($n + 1, $m + 1)
  for ($i = $n - 1; $i -ge 0; $i--) { for ($j = $m - 1; $j -ge 0; $j--) {
    $t[$i, $j] = if ($a[$i] -ceq $b[$j]) { $t[($i + 1), ($j + 1)] + 1 } else { [Math]::Max($t[($i + 1), $j], $t[$i, ($j + 1)]) } } }
  $i = $j = 0
  while ($i -lt $n -or $j -lt $m) {
    if ($i -lt $n -and $j -lt $m -and $a[$i] -ceq $b[$j]) { $i++; $j++ }
    elseif ($i -lt $n -and ($j -ge $m -or $t[($i + 1), $j] -ge $t[$i, ($j + 1)])) { "    - $($a[$i])"; $i++ }
    else { "    + $($b[$j])"; $j++ }
  }
}

try {
  Add-Type -Path "$here\app.cs"
  $groups | ForEach-Object -ThrottleLimit $jobs -Parallel {
    $group = $_; $Here = $using:here; $Slow = $using:slow; $Visible = [bool]$using:visible
    $Run = Join-Path $using:run $group; $Build = Split-Path $using:exe
    $t = [Diagnostics.Stopwatch]::StartNew(); $err = ''; $ErrorActionPreference = 'Stop'
    try {
      [IO.Directory]::CreateDirectory("$Run\app") | Out-Null
      for ($i = 1; ; $i++) {   # (a machine short of memory refuses the copy now and then)
        try { Copy-Item -LiteralPath $using:exe -Destination "$Run\app\glance.exe"; break } catch { if ($i -ge 10) { throw }; Start-Sleep 1 }
      }
      . "$Here\lib.ps1"
      . "$Here\groups\$group.ps1" | Out-Null
    } catch { $err = "$($_.Exception.Message) ($([IO.Path]::GetFileName($_.InvocationInfo.ScriptName)):$($_.InvocationInfo.ScriptLineNumber))" }
    finally { if ($App) { $App.Dispose() } }
    [pscustomobject]@{ Group = $group; Checks = $Checks; Error = $err; Seconds = $t.Elapsed.TotalSeconds; Crash = @(Get-ChildItem -LiteralPath "$Run\app" -Filter crash.log -ErrorAction SilentlyContinue | ForEach-Object { Get-Content -LiteralPath $_.FullName -TotalCount 12 }) }
  } | ForEach-Object {
    $r = $_; $file = Join-Path $expected "$($r.Group).txt"
    '== {0} ({1} checks, {2:0.0} s)' -f $r.Group, $r.Checks.Count, $r.Seconds
    if ($r.Error) { $failed++; "FAIL $($r.Group): the script stopped: $($r.Error)" }
    if ($r.Crash) { $failed++; "FAIL $($r.Group): Glance crashed"; $r.Crash | ForEach-Object { "    $_" } }
    $want = Read-Expected $file; $seen = @{}
    foreach ($c in $r.Checks) {
      $seen[$c.Name] = 1
      if ($c.Skip) { $skipped++; "SKIP $($c.Name): $($c.Skip)"; continue }
      if ($want.Contains($c.Name) -and (($want[$c.Name] -join "`n") -ceq ($c.Lines -join "`n"))) { $passed++; "PASS $($c.Name)" + $(if ($env:REGRESS_TIMES) { "  $($c.Ms) ms" }); continue }
      if (-not $accept) { $failed++ }
      "$(if ($accept) { 'NEW ' } else { 'FAIL' }) $($c.Name)" + $(if ($env:REGRESS_TIMES) { "  $($c.Ms) ms" }) + $(if (-not $want.Contains($c.Name)) { ' (no expected output)' })
      Compare-Lines @($want[$c.Name]) $c.Lines
    }
    if (-not $r.Error) { foreach ($n in $want.Keys) { if (-not $seen[$n]) { if (-not $accept) { $failed++ }; "$(if ($accept) { 'GONE' } else { 'FAIL' }) $n (expected, but not checked any more)" } } }
    if ($accept -and -not $r.Error) {
      $o = [Text.StringBuilder]::new()
      foreach ($c in $r.Checks) {
        $lines = if (-not $c.Skip) { $c.Lines } elseif ($want.Contains($c.Name)) { $want[$c.Name] } else { continue }   # (skipped here: kept)
        [void]$o.Append("## $($c.Name)`n"); foreach ($l in $lines) { [void]$o.Append($(if ($l) { "  $l`n" } else { "`n" })) }
      }
      [IO.Directory]::CreateDirectory($expected) | Out-Null
      [IO.File]::WriteAllText($file, $o.ToString(), $utf8)
    }
  }
} finally {
  if ($keep) { "kept: $run" } else { Clear-Run $run }
}
''
'{0} passed, {1} failed{2}, {3:0} s: {4}' -f $passed, $failed, $(if ($skipped) { ", $skipped skipped" }), $watch.Elapsed.TotalSeconds, $(if ($failed) { 'FAIL' } elseif ($accept) { "accepted, see git diff $expected" } else { 'PASS' })
exit [int]($failed -gt 0)
