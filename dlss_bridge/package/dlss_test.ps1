param([string]$Game, [int]$seconds = 25)
$ErrorActionPreference = 'Continue'
$d = Split-Path -Parent $MyInvocation.MyCommand.Path
$out = Join-Path $d 'dlss_test_result.txt'
$ini = Join-Path $d 'dlss_bridge.ini'; $guard = Join-Path $d 'dlss_bridge_guard.txt'; $blog = Join-Path $d 'dlss_bridge.log'
$log = if (Test-Path (Join-Path $d 'user')) { Join-Path $d 'user\log\shad_log.txt' } else { Join-Path $env:APPDATA 'shadPS4\log\shad_log.txt' }
$r = New-Object System.Collections.Generic.List[string]
function Save-Result {
  $name = [regex]::Escape($env:USERNAME)
  $r | ForEach-Object { $_ -replace "(?i)([\\/]Users[\\/])$name", '$1USER' } | Set-Content -LiteralPath $out -Encoding UTF8
}
function Stop-Test($message) { $r.Add("TEST DID NOT START: $message"); Save-Result; Write-Host ''; Write-Host $message; exit 2 }
trap { $r.Add("SCRIPT ERROR: $_ (line $($_.InvocationInfo.ScriptLineNumber))"); Save-Result; Write-Host "$_"; exit 3 }
function Find-Games {
  foreach ($c in (Join-Path $d 'user\config.toml'), (Join-Path $env:APPDATA 'shadPS4\config.toml')) {
    if (-not (Test-Path -LiteralPath $c)) { continue }
    $m = [regex]::Match([IO.File]::ReadAllText($c), '(?s)installDirs\s*=\s*\[(.*?)\]')
    foreach ($q in [regex]::Matches($m.Groups[1].Value, '"([^"]+)"|''([^'']+)''')) {
      $dir = ($q.Groups[1].Value + $q.Groups[2].Value) -replace '\\\\', '\'
      Get-ChildItem -LiteralPath $dir -Directory -ErrorAction SilentlyContinue | Where-Object { $_.Name -notmatch '-(UPDATE|patch|mods)$' } |
        ForEach-Object { $_.FullName; Get-ChildItem -LiteralPath $_.FullName -Directory -ErrorAction SilentlyContinue | Where-Object { $_.Name -match '^[A-Z]{4}\d{5}$' } | ForEach-Object FullName } |
        ForEach-Object { Join-Path $_ 'eboot.bin' } | Where-Object { Test-Path -LiteralPath $_ }
    }
  }
}
$r.Add("script started $(Get-Date -Format 'HH:mm:ss'), PowerShell $($PSVersionTable.PSVersion), given file: $Game"); Save-Result
if ($Game -and (Test-Path -LiteralPath $Game -PathType Container)) { $Game = Join-Path $Game 'eboot.bin' }
if (-not $Game) {
  $games = @(Find-Games | Select-Object -Unique)
  if ($games.Count -eq 1) { $Game = $games[0] }
  elseif ($games.Count -gt 1) {
    'Which game should be tested?'; for ($k = 0; $k -lt $games.Count; $k++) { "  $($k + 1)  $(Split-Path (Split-Path $games[$k]) -Leaf)" }
    $n = 0; $null = [int]::TryParse((Read-Host 'Type the number and press Enter'), [ref]$n)
    if ($n -ge 1 -and $n -le $games.Count) { $Game = $games[$n - 1] }
  }
}
if (-not $Game) {
  Add-Type -AssemblyName System.Windows.Forms
  $dialog = New-Object Windows.Forms.OpenFileDialog; $dialog.Title = 'Choose the game''s eboot.bin'; $dialog.Filter = 'eboot.bin|eboot.bin'
  if ($dialog.ShowDialog() -eq 'OK') { $Game = $dialog.FileName }
}
if (-not $Game -or -not (Test-Path -LiteralPath $Game)) { Stop-Test "game not found: $Game" }
"Game: $Game"; $r.Add("game: $Game")
if (-not (Test-Path (Join-Path $d 'shadPS4.exe'))) { Stop-Test 'shadPS4.exe is not in this folder. Extract the files next to shadPS4.exe.' }
if (Get-Process shadPS4 -ErrorAction SilentlyContinue) { Stop-Test 'The emulator is still running. Close it (with Task Manager if needed) and try again.' }
$user = if (Test-Path (Join-Path $d 'user')) { Join-Path $d 'user' } else { Join-Path $env:APPDATA 'shadPS4' }
$configs = @((Join-Path $user 'config.toml'), (Join-Path $user "custom_configs\$(Split-Path (Split-Path $Game) -Leaf).toml"))
function Set-DetailedLog {
  foreach ($c in $configs) {
    if (-not (Test-Path -LiteralPath $c)) { continue }
    Copy-Item -LiteralPath $c "$c.dlssbackup" -Force
    $text = [IO.File]::ReadAllText($c) -replace '(?m)^logFilter = .*?(\r?)$', 'logFilter = "*:Error Kernel.Vmm:Info"$1' -replace '(?m)^isIdenticalLogGrouped = \w+', 'isIdenticalLogGrouped = false'
    [IO.File]::WriteAllText($c, $text)
  }
}
function Restore-Bridge {
  foreach ($f in 'vulkan-1.dll', 'version.dll') { $p = Join-Path $d $f; if (Test-Path "$p.off") { Move-Item "$p.off" $p -Force } }
  if (Test-Path "$ini.backup") { Move-Item "$ini.backup" $ini -Force }
  foreach ($c in $configs) { if (Test-Path -LiteralPath "$c.dlssbackup") { Move-Item -LiteralPath "$c.dlssbackup" $c -Force } }
}
function Get-FreeMemory { [int]((Get-CimInstance Win32_OperatingSystem).FreeVirtualMemory / 1024) }
Restore-Bridge
if (-not (Test-Path (Join-Path $d 'vulkan-1.dll')) -or -not (Test-Path (Join-Path $d 'version.dll'))) { Stop-Test 'vulkan-1.dll and version.dll must be next to shadPS4.exe.' }
$free0 = Get-FreeMemory
$r.Add("test $(Get-Date -Format 'yyyy-MM-dd HH:mm:ss'), free memory (RAM + page file) $free0 MB")
$tests = @(
  @{ n = '1 DLSS 2x, gap at 320 GB'; gap = 320 }, @{ n = '2 DLSS 2x, gap at 192 GB'; gap = 192 },
  @{ n = '3 DLSS 2x, gap at 640 GB'; gap = 640 }, @{ n = '4 without the bridge'; bridge = $false })
$p = $null; $works = 0
try {
  foreach ($t in $tests) { if ($t.gap -eq 192 -and $works) { continue }; foreach ($try in 1..2) {
    foreach ($k in 1..15) { $free = Get-FreeMemory; if ($k -gt 2 -and $free -ge 0.85 * $free0) { break }; Start-Sleep 1 }
    Write-Host "Try $($t.n) ... (up to $seconds seconds, leave the window alone)"
    if ($t.bridge -eq $false) { foreach ($f in 'vulkan-1.dll', 'version.dll') { Move-Item (Join-Path $d $f) (Join-Path $d "$f.off") -Force } }
    Copy-Item $ini "$ini.backup" -Force
    $text = (Get-Content $ini) -replace '^GeneratedFrames=.*', 'GeneratedFrames=1' -replace '^Enabled=.*', "Enabled=$(if ($t.enabled -eq 0) { 0 } else { 1 })"
    $text = @($text | Where-Object { $_ -notmatch '^AddressGapGB=' }) + "AddressGapGB=$($t.gap)"
    Set-Content $ini $text -Encoding Ascii
    Set-DetailedLog
    if ($t.guard) { Set-Content $guard "crashes $($t.guard)" -Encoding Ascii } else { Remove-Item $guard -ErrorAction SilentlyContinue }
    $before = if (Test-Path $blog) { @(Get-Content $blog).Count } else { 0 }
    $i = New-Object Diagnostics.ProcessStartInfo (Join-Path $d 'shadPS4.exe'), "-g `"$Game`""
    $i.WorkingDirectory = $d; $i.UseShellExecute = $false; $i.CreateNoWindow = $true; $i.RedirectStandardOutput = $true; $i.RedirectStandardError = $true
    $w = [Diagnostics.Stopwatch]::StartNew(); $p = [Diagnostics.Process]::Start($i); $null = $p.Handle
    $null = $p.StandardOutput.ReadToEndAsync(); $err = $p.StandardError.ReadToEndAsync(); $peak = [long]0; $low = $free; $title = ''
    while (-not $p.WaitForExit(500) -and $w.Elapsed.TotalSeconds -lt $seconds) {
      $p.Refresh(); $peak = [Math]::Max($peak, [long]$p.PrivateMemorySize64); $low = [Math]::Min($low, (Get-FreeMemory))
      if ($p.MainWindowTitle) { $title = $p.MainWindowTitle }
    }
    $r.Add(''); $r.Add("######## $($t.n)$(if ($try -eq 2) { ' (again)' })")
    if ($p.HasExited) { $r.Add("CLOSED BY ITSELF: $([Math]::Round($w.Elapsed.TotalSeconds, 1)) s, exit code 0x$('{0:X8}' -f $p.ExitCode)") }
    else {
      $null = $p.CloseMainWindow()
      if (-not $p.WaitForExit(6000)) { $p.Kill(); $null = $p.WaitForExit(5000); $how = 'ended by the test' } else { $how = "exit code after closing 0x$('{0:X8}' -f $p.ExitCode)" }
      if ($t.gap -and -not $works) { $works = $t.gap }
      $r.Add("WORKED: stayed open for $seconds s, $how")
    }
    $r.Add("emulator used up to $([int]($peak / 1MB)) MB, free memory $free MB before, $low MB at least, window: $title")
    Restore-Bridge
    if (Test-Path $blog) { $r.Add('--- bridge log'); Get-Content $blog | Select-Object -Skip $before -First 140 | ForEach-Object { $r.Add($_) } }
    if (Test-Path $log) { $r.Add('--- memory requests of the game'); Get-Content $log | Select-String 'Kernel\.Vmm' | Select-Object -First 70 | ForEach-Object { $r.Add($_.Line.Substring(0, [Math]::Min(230, $_.Line.Length))) } }
    $tail = if (Test-Path $log) { @(Get-Content $log -Tail 25) } else { @() }
    $r.Add('--- emulator log'); $tail | ForEach-Object { $r.Add($_.Substring(0, [Math]::Min(260, $_.Length))) }
    if ($err.Wait(2000) -and $err.Result.Trim()) { $r.Add('--- error output'); ($err.Result.Trim() -split "`r?`n" | Select-Object -Last 15) | ForEach-Object { $r.Add($_.Substring(0, [Math]::Min(260, $_.Length))) } }
    Save-Result
    if ("$tail" -notmatch 'Insufficient system resources') { break }
    $r.Add('the emulator could not start for lack of free memory')
  } }
} finally {
  if ($p -and -not $p.HasExited) { $p.Kill(); $null = $p.WaitForExit(5000) }
  Restore-Bridge; Remove-Item $guard -ErrorAction SilentlyContinue
  if ($works -eq 192) { Set-Content $ini (@(Get-Content $ini | Where-Object { $_ -notmatch '^AddressGapGB=' }) + 'AddressGapGB=192') -Encoding Ascii }
  $r.Add("working gap: $works")
  Save-Result
}
''; $r | Select-String '^####|^CLOSED|^WORKED|for lack|^working' | ForEach-Object Line; ''; "Done. The result is in: $out"
