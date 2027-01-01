# What the check scripts (groups\*.ps1) use. run.ps1 loads this and one group in a runspace of its own, with $Run
# (this group's folder: app\glance.exe, the workspaces it asks for, scratch files), $Here (tools\regress) and $Slow (the
# factor for every timeout) set; $Build is the folder the exe came from.
$ErrorActionPreference = 'Stop'
$script:App = $null
$script:Checks = [Collections.Generic.List[object]]::new()
$script:Names = [Collections.Generic.List[object]]::new()   # path -> name, in the order they are replaced
$utf8 = [Text.UTF8Encoding]::new($false)
[Text.Encoding]::RegisterProvider([Text.CodePagesEncodingProvider]::Instance)
$gbk = [Text.Encoding]::GetEncoding(936)

# ---------------------------------------------------------------- files
function Path([string]$rel) { Join-Path $Run $rel }
function Write-Bytes([string]$rel, $v) {   # text is written as UTF-8 without a BOM, line ends as given
  $p = Path $rel
  [IO.Directory]::CreateDirectory([IO.Path]::GetDirectoryName($p)) | Out-Null
  [IO.File]::WriteAllBytes($p, $(if ($v -is [array]) { [byte[]]$v } else { $utf8.GetBytes([string]$v) }))
}
function Read-Bytes([string]$rel) {   # (whoever wrote it may still have it open)
  for ($i = 0; ; $i++) { try { return , [IO.File]::ReadAllBytes((Path $rel)) } catch [IO.FileNotFoundException] { throw } catch { if ($i -ge 100) { throw }; Start-Sleep -Milliseconds 50 } }
}
function Read-Text([string]$rel, $enc = $utf8) { $enc.GetString((Read-Bytes $rel)) }
# Text with its line ends and other invisible characters shown
function Read-Shared([string]$file) {   # a file the app may be writing: never in its way, '' while it cannot be read
  try {
    $f = [IO.FileStream]::new($file, 'Open', 'Read', 'ReadWrite, Delete'); try { [IO.StreamReader]::new($f, $utf8).ReadToEnd() } finally { $f.Dispose() }
  } catch { '' }
}
function Show([string]$s) { $s.Replace('\', '\\').Replace("`r", '\r').Replace("`n", '\n').Replace("`t", '\t').Replace("`u{FEFF}", '\uFEFF') }
function Same-Bytes([string]$rel, [byte[]]$want) {
  $have = Read-Bytes $rel
  if ([Convert]::ToHexString($have) -ceq [Convert]::ToHexString($want)) { return "${rel}: bytes as expected" }
  $i = 0; while ($i -lt $have.Length -and $i -lt $want.Length -and $have[$i] -eq $want[$i]) { $i++ }
  "${rel}: DIFFERENT at byte $i (length $($have.Length), expected $($want.Length)): " +
    [Convert]::ToHexString($have, $i, [Math]::Min(16, $have.Length - $i)) + ', expected ' + [Convert]::ToHexString($want, $i, [Math]::Min(16, $want.Length - $i))
}

# ---------------------------------------------------------------- git (the workspaces' own configuration)
$gitEnv = @{ GIT_CONFIG_GLOBAL = (Path 'gitconfig'); GIT_CONFIG_NOSYSTEM = '1'; GIT_CEILING_DIRECTORIES = $Run.Replace('\', '/'); GIT_TERMINAL_PROMPT = '0'
             GIT_AUTHOR_DATE = '1717236000 +0800'; GIT_COMMITTER_DATE = '1717236000 +0800'; GIT_DIR = $null; GIT_WORK_TREE = $null; GIT_INDEX_FILE = $null
             GIT_AUTHOR_NAME = $null; GIT_AUTHOR_EMAIL = $null; GIT_COMMITTER_NAME = $null; GIT_COMMITTER_EMAIL = $null }   # (they would change the hashes)
function Make-Workspaces([string[]]$only) { & (Join-Path $Here 'make-workspaces.ps1') -out $Run -only $only }
function Git([string]$ws, [string[]]$arguments) {
  $si = [Diagnostics.ProcessStartInfo]::new('git')
  $si.WorkingDirectory = Path $ws; $si.UseShellExecute = $false; $si.CreateNoWindow = $true
  $si.RedirectStandardOutput = $si.RedirectStandardError = $true
  $si.StandardOutputEncoding = $si.StandardErrorEncoding = $utf8
  foreach ($k in $gitEnv.Keys) { if ($null -eq $gitEnv[$k]) { $si.Environment.Remove($k) | Out-Null } else { $si.Environment[$k] = $gitEnv[$k] } }
  foreach ($a in @('--no-optional-locks', '-c', 'core.quotepath=false') + $arguments) { $si.ArgumentList.Add($a) }
  $p = [Diagnostics.Process]::Start($si)
  $e = $p.StandardError.ReadToEndAsync(); $o = $p.StandardOutput.ReadToEnd(); $p.WaitForExit()
  ($o + $e.Result).TrimEnd("`r", "`n") -split "`r?`n"
}

# ---------------------------------------------------------------- the instance
# Starts this group's glance.exe on a folder. The settings are written first, unless -keep (a second start).
function Start-Glance([string]$ws, [string]$ini = '', [switch]$keep, [hashtable]$more = @{}) {
  if (-not $keep) {
    [IO.File]::WriteAllText((Path 'app\glance.ini'), "[workbench]`ntheme=light`n[window]`nx=0`ny=0`nw=1280`nh=820`nmax=false`n[terminal]`nshell=cmd.exe`n$ini`n", $utf8)
  }
  $env = $gitEnv.Clone(); foreach ($k in $more.Keys) { $env[$k] = $more[$k] }
  $arg = '--new-window --test-dpi=96' + $(if ($ws) { " `"$(Path $ws)`"" } else { ' --empty' })
  $script:App = [Regress.App]::new((Path 'app\glance.exe'), $arg, $Run, $env, (Path 'reply'), $Visible)
  if (-not $App.WaitWindow(20000 * $Slow)) { throw "no window after $(20 * $Slow) s (exit code $($App.ExitCode))" }
  if ($ws) { Wait 'state' "(?m)^root=.+" | Out-Null }
}
function Stop-Glance {
  if (-not $App) { return }
  if ($App.Running) { $App.Send('quit', 5000) | Out-Null }
  $ok = $App.WaitExit(10000 * $Slow); $code = if ($ok) { $App.ExitCode } else { "did not end; dialog: $($App.Dialog())" }
  $App.Dispose(); $script:App = $null
  "ended: $code"
}
# Ends the instance as a crash does (after Windows said it shuts down, with -shutdown)
function Kill-Glance([switch]$shutdown) {
  if ($shutdown) { "agrees to the shutdown: $($App.EndSession())" }
  $App.Dispose(); $script:App = $null
}
function G { foreach ($c in $args) { $App.Send($c, 60000) } }
function Do-It { foreach ($c in $args) { $r = $App.Send($c, 60000); if ($r -like 'error*') { "[$c] $r" } } }   # only errors are worth a line
# Repeats a command until its answer matches (or no longer matches, with -not); the last answer, or a line saying so.
function Wait([string]$cmd, [string]$match, [double]$sec = 20, [switch]$not) {
  for ($t = [Diagnostics.Stopwatch]::StartNew(); ; Start-Sleep -Milliseconds 25) {
    $r = $App.Send($cmd, 60000)
    if (($r -cmatch $match) -ne [bool]$not) { return $r }
    if ($t.Elapsed.TotalSeconds -gt $sec * $Slow -or -not $App.Running) { return "TIMEOUT [$cmd] waiting for $(if ($not) { 'the end of ' })/$match/: $r" }
  }
}
# A command that asks something: presses that button (1 OK, 2 Cancel, 6 Yes, 7 No). The question is part of the result.
function Ask([string]$cmd, [int]$button, [string]$text = '') {
  $r = $App.Ask($cmd, $button, $text, 20000 * $Slow)
  if ($r[1]) { 'asks: ' + (($r[1] -split "`n" | Where-Object { $_ -notmatch '^\[Glance\]$' }) -join ' / ').Replace("`r", '') } else { 'asks: nothing' }
  if ($r[0] -like 'error*') { $r[0] }
}
# Until the index has everything. In short pieces: the command holds up the window, and the list of files the index is
# made from reaches it through the window's queue. Asked before that arrived, one long wait would wait for itself.
function Wait-Index { $r = Wait 'lang index wait 300' '^idle' 60; if ($r -ne 'idle') { "index: $r" } }
function State([string]$match) { @((G 'state') -split "`n" | Where-Object { $_ -cmatch $match }) }
function Tab { @(State '^tab=\d+\.\d+ \*') -replace '^tab=', '' }   # the active tab (of each group)
# The named values of an answer made of name=value words (pixel sizes and timings are left out this way)
function Pick([string]$text, [string[]]$names) {
  ($names | ForEach-Object { $m = [regex]::Match($text, "(?<![\w])$_=(\[[^\]]*\]|\S*)"); if ($m.Success) { "$_=$($m.Groups[1].Value)" } else { "$_=?" } }) -join ' '
}
function Open([string]$rel, [string]$at = '') {
  $r = Do-It "open $(Path $rel)"; $r
  $name = [IO.Path]::GetFileName($rel)
  $r = Wait 'state' ('(?m)^tab=\d+\.\d+ \*(\(preview\))?' + [regex]::Escape($name) + '(?!.* loading)'); if ($r -like 'TIMEOUT*') { $r }
  if ($at) { Do-It "goto $at" }
}

# ---------------------------------------------------------------- checks
# Check <name> { ... }: what the block writes is compared with the lines under "## <name>" in expected\<group>.txt.
function Check([string]$name, [scriptblock]$body, [string]$needs = '') {
  if ($needs) { $script:Checks.Add([pscustomobject]@{ Name = $name; Skip = $needs; Lines = @() }); return }
  $t = [Diagnostics.Stopwatch]::StartNew()
  $lines = try { @(& $body) } catch { @("EXCEPTION $($_.Exception.Message) at line $($_.InvocationInfo.ScriptLineNumber)") }
  $lines = @($lines | ForEach-Object { "$_" -split "`r?`n" } | ForEach-Object { (Clean $_).TrimEnd() })
  $script:Checks.Add([pscustomobject]@{ Name = $name; Skip = ''; Lines = $lines; Ms = $t.ElapsedMilliseconds })
}
function Name-Path([string]$path, [string]$name) { if ($path) { $script:Names.Insert(0, @($path.TrimEnd('\'), $name)) } }
function Clean([string]$s) {
  foreach ($n in $script:Names) {
    $s = $s.Replace($n[0], $n[1], [StringComparison]::OrdinalIgnoreCase).Replace($n[0].Replace('\', '/'), $n[1], [StringComparison]::OrdinalIgnoreCase)
  }
  $s
}
Name-Path $Run '<run>'

# ---------------------------------------------------------------- questions about code (groups\lang-*.ps1)
# A place in the workspace is <file>:<line>:<column>; in a library it is <file> and the text of the line, so that
# another version of the library gives the same answer.
$script:Source = ''   # the sample folder that is open
function Open-Sample([string]$name) {
  if (-not (Test-Path (Path $name))) { Copy-Item -Recurse (Join-Path $Here "samples\$name") (Path $name) }
  $script:Source = $name
  Do-It 'run editor.closeAll' "folder $(Path $name)"
  $r = Wait 'state' "(?m)^root=.*\\$name\r?$"; if ($r -like 'TIMEOUT*') { $r }
  $n = @(Get-ChildItem -Recurse -File (Path $name)).Count
  $r = Wait 'state' "(?m)^indexedFiles=$n\r?$"; if ($r -like 'TIMEOUT*') { $r }
  Wait-Index
}
function Is-Own([string]$file) { @(Get-ChildItem -Recurse -File -LiteralPath (Path $script:Source) | Where-Object Name -EQ $file).Count -gt 0 }
function Lib-Text([string]$s) {   # full paths of library files: the name only, no position
  $s = [regex]::Replace($s, '(?i)[a-z]:[\\/][^|\r\n]*?[\\/]([^\\/|:\r\n]+)((?::\d+)+)', { $p = $args[0].Value; if ($p.StartsWith($Run, 'OrdinalIgnoreCase') -and $p -notmatch '\\(sdk|app)\\') { $p } else { '<library>\' + $args[0].Groups[1].Value } })
  [regex]::Replace($s, '(?i)[a-z]:[\\/][^|\r\n:]*[\\/]([^\\/|:\r\n]+\.\w+)', { if ($args[0].Value.StartsWith($Run, 'OrdinalIgnoreCase') -and $args[0].Value -notmatch '\\(sdk|app)\\') { $args[0].Value } else { '<library>\' + $args[0].Groups[1].Value } })
}
$busy = "(?m)^status=`u{6B63}`u{5728}"
# Where the caret is now, or the list that came up
function Where-Now([int]$rows = 8) {
  $s = Wait 'state' $busy -not; if ($s -like 'TIMEOUT*') { return $s }
  if ((G 'pick state') -match 'open=1') {
    $r = @((Lib-Text (G "pick rows $rows")) -split "`n" | ForEach-Object { ($_ -replace '^[> ] ' -replace ' \| [\d,]*$').TrimEnd() })
    Do-It 'key esc'
    return "$($r.Count) in a list: " + ($r -join ' ; ')
  }
  for ($i = 0; $i -lt 200 * $Slow; $i++) {   # (a big library file is still being read when its tab appears; the caret follows)
    $name = [regex]::Match($s, '(?m)^tab=0\.\d+ \*(?:\(preview\))?(.*?) kind=').Groups[1].Value; $c = [regex]::Match($s, '(?m)^cursor=0: line=(\d+) col=(\d+)')
    $line = [int]$c.Groups[1].Value
    Do-It "text dump $(Path 'dump.txt')"
    $text = (Read-Text 'dump.txt') -split "`r?`n"
    if ($line -le $text.Count -and "$($text[$line - 1])".Trim()) { break }
    if (Is-Own $name) { break }
    Start-Sleep -Milliseconds 50
    $s = G 'state'
  }
  if (Is-Own $name) { "${name}:${line}:$($c.Groups[2].Value) | $($text[$line - 1].Trim())" } else { "<library>\$name | $($text[$line - 1].Trim())" }
}
# "<line>:<name>" -> "<line>:<column inside the name>"; "<name>#2" is its second occurrence on the line
function At([string]$file, [string]$a) {
  $line, $name = $a -split ':', 2; $name, $nth = $name -split '#'
  $text = ((Read-Text "$Source\$file") -split "`r?`n")[[int]$line - 1]
  $m = [regex]::Matches($text, '(?<!\w)' + [regex]::Escape($name) + '(?!\w)')
  $i = [int]$(if ($nth) { $nth } else { 1 }) - 1
  if ($i -ge $m.Count) { throw "$file has no '$a'" }
  "${line}:$($m[$i].Index + $(if ($name.Length -gt 1) { 2 } else { 1 }))"
}
# What the references view lists for the name at the caret: "line of code | file:line", with D (declaration) / W (write)
function References {
  Do-It 'view refs clear' 'run editor.findReferences'
  $s = Wait 'view refs state' 'busy=0 rows=[1-9]'; if ($s -like 'TIMEOUT*') { return $s }
  $file = ''; $r = @()
  foreach ($l in $s -split "`r?`n") {
    $p = $l -split "`t"
    if ($p.Count -ge 4 -and $p[2] -eq 'file') { $file = $p[3] }
    elseif ($p.Count -ge 6 -and $p[2] -eq 'ref') { $r += "$($p[5].Trim()) | ${file}:$($p[3] -replace ':\d+$')$(if ($p[4]) { " $($p[4])" })" }
  }
  "$($r.Count) in a list: " + ($r -join ' ; ')
}
function Question([string]$cmd, [string]$file, [string[]]$at) {
  foreach ($a in $at) {
    $p = At $file $a
    Open "$Source\$file" $p
    if ($cmd -eq 'findReferences') { "$a -> " + (References); continue }
    Do-It "run editor.$cmd"
    $w = Where-Now
    if ($w.StartsWith("$([IO.Path]::GetFileName($file)):$p ")) { $w = 'STAYED; ' + ((State '^status=') -join '') }
    "$a -> $w"
  }
}
function Hover([string]$file, [string[]]$at) {
  foreach ($a in $at) {
    Open "$Source\$file" (At $file $a)
    Do-It 'deftip at'
    "$a -> " + (Lib-Text ((Wait 'deftip' '.' 5) -split "`r?`n" -join ' / '))
  }
}
# What is offered after typing on a line of its own below $line: the first $most names, or with "<typed> => <names>"
# whether those are among them
function Complete([string]$file, [int]$line, [string[]]$typed, [int]$most = 12) {
  foreach ($a in $typed) {
    $t, $names = $a -split ' => '
    Open "$Source\$file" "${line}:1"
    Do-It 'key end' 'key enter' "macro type $t"
    $r = Wait 'suggest' 'active=1 members' 5
    if ($r -notlike 'TIMEOUT*') { $r = @(($r -replace '^active=1 members ') -split ' ' -replace '\?\d$'); $r = $(if ($names) { @($names -split ' ' | Where-Object { $r -ccontains $_ }) } else { $r | Select-Object -First $most }) -join ' ' }
    "$t -> $r"
    Do-It 'key esc' 'run file.revert'
    $r = Wait 'state' '(?m)^tab=.*\*.* dirty' -not; if ($r -like 'TIMEOUT*') { $r }
  }
}
# The definition of every name in a file, straight from the resolver
function All-Definitions([string]$file) {
  $r = G "lang ws open $(Path $Source)" "lang ws defs $(Path "$Source\$file") > $(Path 'defs.txt')"
  $r -replace ' ms=\d+'
  (Lib-Text (Read-Text 'defs.txt')).TrimEnd() -split "`n"
}
function Parses([string]$name) {
  foreach ($f in Get-ChildItem -Recurse -File (Path $name) | Sort-Object FullName) {
    $r = G "lang check $($f.FullName)"
    if ($r -notmatch 'no front end') { "$($f.FullName.Substring($Run.Length + 1)): " + ($r -replace '\b\w*ms=\S+ ?' -replace '\d+(\.\d+)? ms') }
  }
}
