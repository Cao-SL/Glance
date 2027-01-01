# Updates: what the answer about the latest release is taken for, the download and its checks, the installer, the
# windows that close and come back. Nothing outside this machine is asked: a small server here stands for GitHub. The
# registry entries are under a key of their own (GLANCE_TEST_HKCU), downloads in the run's folder.
Add-Type -TypeDefinition @'
using System;
using System.Collections.Concurrent;
using System.IO;
using System.Net;
using System.Net.Sockets;
using System.Text;
using System.Threading;
namespace Regress {
public sealed class Server : IDisposable {
  readonly TcpListener l_ = new TcpListener(IPAddress.Loopback, 0);
  public readonly ConcurrentDictionary<string, byte[]> Files = new ConcurrentDictionary<string, byte[]>();
  public readonly ConcurrentQueue<string> Asked = new ConcurrentQueue<string>();
  public string Headers = "";       // of the last request
  public volatile int Status = 200, Delay;  // Delay: milliseconds before the second half of an answer
  public int Port => ((IPEndPoint)l_.LocalEndpoint).Port;
  public Server() {
    l_.Start();
    new Thread(() => { try { for (;;) { var c = l_.AcceptTcpClient(); new Thread(() => { try { Serve(c); } catch (Exception) {} }) { IsBackground = true }.Start(); } } catch (Exception) {} }) { IsBackground = true }.Start();
  }
  void Serve(TcpClient c) {
    using (c) {
      var s = c.GetStream(); var head = new StringBuilder();
      while (!head.ToString().EndsWith("\r\n\r\n")) { int b = s.ReadByte(); if (b < 0) return; head.Append((char)b); }
      string path = head.ToString().Split(' ')[1];
      Headers = head.ToString(); Asked.Enqueue(path);
      byte[] body = null; int status = Status;
      if (status == 200 && !Files.TryGetValue(path, out body)) status = 404;
      if (status != 200) body = Encoding.ASCII.GetBytes("no");
      var h = Encoding.ASCII.GetBytes("HTTP/1.1 " + status + " X\r\nContent-Length: " + body.Length + "\r\nConnection: close\r\n\r\n");
      s.Write(h, 0, h.Length);
      int half = body.Length / 2;
      s.Write(body, 0, half); s.Flush();
      if (Delay > 0) Thread.Sleep(Delay);
      s.Write(body, half, body.Length - half); s.Flush();
    }
  }
  public void Dispose() => l_.Stop();
}
}
'@
$server = [Regress.Server]::new()
$base = "http://127.0.0.1:$($server.Port)/"
Name-Path $base '<server>/'
$this = [Diagnostics.FileVersionInfo]::GetVersionInfo((Path 'app\glance.exe')).FileVersion
function Shown { (G 'update state').Replace($this, '<this>') }   # (the expected output must not change with every release)
function Release([string]$tag, $asset = $null, [string]$notes = "## New`n`n- one") {
  $assets = @(@{ name = 'notes.txt'; size = 3; browser_download_url = "${base}v/notes.txt"; digest = 'sha256:' + '0' * 64 })
  if ($asset) { $assets += $asset }
  $server.Files['/latest'] = $utf8.GetBytes((@{ tag_name = $tag; body = $notes; assets = $assets; html_url = 'http://elsewhere/' } | ConvertTo-Json -Depth 5))
}
function Asset([byte[]]$bytes, [hashtable]$but = @{}) {
  $server.Files['/v/Glance-Setup.exe'] = $bytes
  $a = @{ name = 'Glance-Setup.exe'; size = $bytes.Length; browser_download_url = "${base}v/Glance-Setup.exe"
          digest = 'sha256:' + [Convert]::ToHexString([Security.Cryptography.SHA256]::HashData($bytes)).ToLower() }
  foreach ($k in $but.Keys) { $a[$k] = $but[$k] }
  $a
}
function Status { (@(State '^status=') -join '').Replace($this, '<this>') }
# 检查更新..., and how it ended: the list that came up, or what the status bar says
function Look {
  Do-It 'run help.checkUpdate'
  $r = Wait 'update state' 'checking=0'; if ($r -like 'TIMEOUT*') { $r }
  Shown
  if ((G 'pick state') -match 'open=1') { ((G 'pick rows') -split "`n").TrimEnd(); Do-It 'key esc' } else { Status }
}
$key = "Software\GlanceTest-$PID-$([Guid]::NewGuid().ToString('N').Substring(0, 8))"
$uninst = "HKCU:\$key\Software\Microsoft\Windows\CurrentVersion\Uninstall\Glance"
[IO.Directory]::CreateDirectory((Path 'temp')) | Out-Null
$more = @{ GLANCE_TEST_HKCU = $key; TEMP = (Path 'temp'); TMP = (Path 'temp') }
Write-Bytes 'work\a.txt' "one`ntwo`n"
Write-Bytes 'other folder\b.txt' "three`n"

try {
  Start-Glance work -more $more
  Do-It "update source ${base}latest"
  Check 'a portable copy: nothing is asked by itself' {
    Shown
    Do-It 'update tick'
    Shown; "asked: $($server.Asked.Count)"
  }
  Check 'a newer version: a portable copy is led to the page' {
    Release 'v99.1.0' (Asset $utf8.GetBytes('setup'))
    Look
    "the request names nothing: " + [bool]($server.Headers -notmatch [regex]::Escape($this) -and $server.Headers -notmatch '(?i)cookie|referer|authorization')
  }
  Check 'what is new, as a page' {
    Do-It 'run help.checkUpdate'; $r = Wait 'pick state' 'open=1'; if ($r -like 'TIMEOUT*') { $r }
    Do-It "pick enter `u{66F4}`u{65B0}`u{5185}`u{5BB9}"
    Tab
    Do-It 'run editor.closeAll'
  }
  Check 'not newer, and answers that are none' {
    Release "v$this"; Look
    Release 'v0.1.0'; Look
    Release 'nightly'; Look
    Release 'v99.1'; Look
    $server.Files['/latest'] = $utf8.GetBytes('<html>'); Look
    foreach ($s in 403, 404, 500) { $server.Status = $s; Look }
    $server.Status = 200
  }
  Stop-Glance | Out-Null

  New-Item $uninst -Force | Out-Null
  Set-ItemProperty $uninst InstallLocation (Path 'app')
  foreach ($n in 'GlanceMenu', 'GlanceStartMenu', 'GlanceDesktop', 'GlancePath') { Set-ItemProperty $uninst $n 0 -Type DWord }

  Start-Glance work -more $more
  Do-It "update source ${base}latest"
  Check 'an installed copy looks by itself, once a day, and only says so' {
    Release 'v99.1.0' (Asset $utf8.GetBytes('setup'))
    $server.Asked.Clear()
    Shown
    Do-It 'update tick'; $r = Wait 'update state' 'version=99'; if ($r -like 'TIMEOUT*') { $r }
    Shown; "a list came up: $((G 'pick state') -match 'open=1')"
    Do-It 'update tick'; "asked: $($server.Asked.Count)"
  }
  Check 'an installer that cannot be checked is not offered' {
    $a = Asset $utf8.GetBytes('setup')
    foreach ($but in @{ digest = '' }, @{ digest = 'md5:00' }, @{ size = 0 }, @{ size = 900MB }, @{ browser_download_url = 'http://127.0.0.1:1/x/Glance-Setup.exe' }, @{ name = 'Other.exe' }) {
      Release 'v99.1.0' (Asset $utf8.GetBytes('setup') $but); "$($but.Keys)=$($but.Values): " + ((Look)[0] -replace '.*(installer=\d).*', '$1')
    }
  }
  $download = "`u{4E0B}`u{8F7D}`u{5E76}"
  function Fetch { Do-It 'run help.checkUpdate'; $r = Wait 'pick state' 'open=1'; if ($r -like 'TIMEOUT*') { $r }; Do-It "pick enter $download" }
  function Left { $n = @(Get-ChildItem (Path 'temp\glance-update') -ErrorAction SilentlyContinue | ForEach-Object Name); "files: $($n -join ' ')" }
  Check 'a download that is not what it should be' {
    $good = $utf8.GetBytes('setup' * 100000)
    foreach ($bytes in $utf8.GetBytes('sEtup' + 'setup' * 99999), $utf8.GetBytes('setup' * 90000), $utf8.GetBytes('setup' * 110000)) {
      Release 'v99.1.0' (Asset $good); $server.Files['/v/Glance-Setup.exe'] = $bytes
      Fetch
      $r = Wait 'update state' 'phase=idle'; if ($r -like 'TIMEOUT*') { $r }
      Status; Left
    }
  }
  Check 'a download is cancelled' {
    Release 'v99.1.0' (Asset $utf8.GetBytes('setup' * 100000)); $server.Delay = 1500
    Fetch
    (Wait 'update state' 'phase=downloading .* [1-9]\d?%') -replace '\d+%', '<n>%'   # (half of it has come, the rest waits)
    Do-It 'update click'
    Shown; Status
    for ($i = 0; $i -lt 400 -and (Left) -ne 'files: '; $i++) { Start-Sleep -Milliseconds 25 }
    Left; $server.Delay = 0
  }
  Check 'downloaded, and not now' {
    Release 'v99.1.0' (Asset $utf8.GetBytes('setup' * 100000))
    Do-It 'run help.checkUpdate'; $r = Wait 'pick state' 'open=1'; if ($r -like 'TIMEOUT*') { $r }
    Ask "pick enter $download" 2
    Shown; Left
  }
  Check 'the file is changed before it is used' {
    Write-Bytes 'temp\glance-update\Glance-Setup-99.1.0.exe' ('sEtup' + 'setup' * 99999)
    Ask 'update click' 1
    $r = Wait 'update state' 'phase=idle'; if ($r -like 'TIMEOUT*') { $r }
    Status; "running: $($App.Running)"
  }
  Check 'a version is skipped' {
    Do-It 'run help.checkUpdate'; $r = Wait 'pick state' 'open=1'; if ($r -like 'TIMEOUT*') { $r }
    Do-It "pick enter `u{8DF3}`u{8FC7}"
    Shown
    Release 'v99.2.0' (Asset $utf8.GetBytes('setup' * 100000)); Look
  }

  # the real installer, with another glance.exe in it (this one and a few bytes behind it)
  $stub = Join-Path $Build 'glance-setup-stub.exe'; $needs = if (Test-Path $stub) { '' } else { 'glance-setup-stub.exe beside the exe' }
  if (-not $needs) {
    $old = [IO.File]::ReadAllBytes((Path 'app\glance.exe')); $new = [byte[]]::new($old.Length + 64); $old.CopyTo($new, 0)
    [IO.File]::WriteAllBytes((Path 'new.exe'), $new)
    Start-Process $stub '--pack', "`"$(Path 'new.exe')`"", "`"$(Path 'setup.exe')`"" -Wait -WindowStyle Hidden
    Release 'v99.3.0' (Asset ([IO.File]::ReadAllBytes((Path 'setup.exe'))))
  }
  function Exe { if ((Get-Item (Path 'app\glance.exe')).Length -eq $new.Length) { 'the exe: the new one' } else { 'the exe: the old one' } }
  Check 'a window with unsaved text stays: no update' {
    Open 'work\a.txt' '2'
    $script:first = $App.Pid
    Do-It 'run workbench.newWindow'
    for ($i = 0; $i -lt 800 -and -not $App.Others(); $i++) { Start-Sleep -Milliseconds 25 }
    $script:second = $App.Others()[0]
    "second window: $($App.Follow($second, 20000 * $Slow))"
    Do-It "folder $(Path 'other folder')"; $r = Wait 'state' '(?m)^root=.*other folder'; if ($r -like 'TIMEOUT*') { $r }
    Open 'other folder\b.txt'; Do-It 'type x'
    $App.Follow($first, 20000) | Out-Null
    Do-It 'run help.checkUpdate'; $r = Wait 'pick state' 'open=1'; if ($r -like 'TIMEOUT*') { $r }
    Ask "pick enter $download" 1
    $App.Follow($second, 20000) | Out-Null
    for ($i = 0; $i -lt 800 -and -not $App.Dialog(); $i++) { Start-Sleep -Milliseconds 25 }
    'the other one asks: ' + (($App.Dialog() -split "`n" | Select-Object -Skip 1) -join ' / ').Replace("`r", '')
    $App.Press(2, '') | Out-Null
    $App.Follow($first, 20000) | Out-Null
    $r = Wait 'update state' 'phase=ready'; if ($r -like 'TIMEOUT*') { $r }
    Status; Exe; "windows: $(1 + $App.Others().Count)"
  } $needs
  Check 'installed: both windows come back in the new version' {
    $App.Follow($second, 20000) | Out-Null; Do-It 'run file.save'
    $r = Wait 'state' '(?m)^tab=.*\*.* dirty' -not; if ($r -like 'TIMEOUT*') { $r }
    $App.Follow($first, 20000) | Out-Null
    Ask 'update click' 1
    "ended: $($App.WaitExit(30000 * $Slow)) $($App.ExitCode)"
    for ($i = 0; $i -lt 1600 -and $App.Others().Count -lt 2; $i++) { Start-Sleep -Milliseconds 25 }
    Exe
    $roots = foreach ($p in $App.Others()) {
      if (-not $App.Follow($p, 20000 * $Slow)) { "no window of $p"; continue }
      $r = Wait 'state' '(?m)^tab=.*\*(a|b)\.txt'
      (@($r -split "`n" | Where-Object { $_ -match '^(root|tab|TIMEOUT)' }) -join ' ').Replace("`r", '')
    }
    $roots | Sort-Object
    Same-Bytes 'other folder\b.txt' $utf8.GetBytes("xthree`n")
    "registered: $((Get-ItemProperty $uninst).DisplayVersion -eq $this) $((Get-ItemProperty $uninst).InstallLocation)"
    "shortcuts, menu, PATH: " + [int](Test-Path "HKCU:\$key\Software\Classes\Directory\shell\Glance") + [int](Test-Path "HKCU:\$key\Environment")
    Left
  } $needs
} finally {
  $server.Dispose()
  if (Test-Path "HKCU:\$key") { Remove-Item "HKCU:\$key" -Recurse -Force }
}
