# Reticle - footprint check (CI, Windows). Measures how much CPU and memory Reticle.exe uses
# idle in the tray, in a game with the overlay off and on, and after the game closes.
#
#   footprint.ps1 -Exe dist\Reticle.exe -Game dist\fakegame.exe [-Baseline base\Reticle.exe] [-Profile dist\Reticle-profile.exe]
#
# With -Baseline, the same run is made with that exe first (the latest release), so both are measured
# on the same machine minutes apart. With -Profile, a third run uses the timing build (src/prof.h) and
# prints how long each step of the overlay took. Next to Reticle's own CPU time the table shows what
# the game and the desktop compositor (dwm.exe, which puts the overlay on screen) used meanwhile.
# With -Repeat n the baseline and this build take turns n times, and an average of each is printed
# at the end (CPU readings on a shared runner move around from one run to the next).
# Prints a table; never fails the build.
param([string]$Exe, [string]$Game, [string]$Baseline = "", [string]$Profile = "", [int]$Repeat = 1)

$ErrorActionPreference = 'Continue'
$data = "$env:LOCALAPPDATA\Reticle"
$gameDir = "$env:RUNNER_TEMP\SteamLibrary\steamapps\common\FootprintGame"
New-Item -ItemType Directory -Force $gameDir | Out-Null
Copy-Item $Game "$gameDir\FootprintGame.exe" -Force

function Snap($p) {
    $p.Refresh()
    [pscustomobject]@{ cpu = $p.TotalProcessorTime.TotalMilliseconds; ws = $p.WorkingSet64; priv = $p.PrivateMemorySize64;
                       threads = $p.Threads.Count; handles = $p.HandleCount }
}
# CPU time (ms) of other processes: the game, and the compositor
function CpuOf($procs) {
    $t = 0.0
    foreach ($q in @($procs)) { if ($q) { try { $q.Refresh(); $t += $q.TotalProcessorTime.TotalMilliseconds } catch {} } }
    $t
}
function Window($p, [int]$seconds, $g = $null) {
    $dwm = @(Get-Process dwm -ErrorAction SilentlyContinue)
    $a = Snap $p
    $ga = CpuOf $g; $da = CpuOf $dwm
    Start-Sleep -Seconds $seconds
    $b = Snap $p
    $gb = CpuOf $g; $db = CpuOf $dwm
    [pscustomobject]@{ cpuMsPerSec = [math]::Round(($b.cpu - $a.cpu) / $seconds, 2); wsMB = [math]::Round($b.ws / 1MB, 1);
                       privMB = [math]::Round($b.priv / 1MB, 1); threads = $b.threads; handles = $b.handles;
                       gameMs = $(if ($g) { [math]::Round(($gb - $ga) / $seconds, 2) } else { '' });
                       dwmMs = [math]::Round(($db - $da) / $seconds, 2) }
}

function Measure-One([string]$label, [string]$path) {
    Get-Process Reticle, FootprintGame -ErrorAction SilentlyContinue | Stop-Process -Force
    Start-Sleep -Seconds 1
    Remove-Item $data -Recurse -Force -ErrorAction SilentlyContinue
    # first run opens Settings once; close it so the measured run starts quietly in the tray
    Start-Process -FilePath $path -ArgumentList '--tray'
    Start-Sleep -Seconds 4
    Start-Process -FilePath $path -ArgumentList '--quit' -Wait
    Start-Sleep -Seconds 2

    $t0 = Get-Date
    $p = Start-Process -FilePath $path -ArgumentList '--tray' -PassThru
    Start-Sleep -Milliseconds 1500
    $start = Snap $p
    $rows = [ordered]@{}
    $rows['startup (first 1.5 s)'] = [pscustomobject]@{ cpuMsPerSec = [math]::Round($start.cpu, 0); wsMB = [math]::Round($start.ws / 1MB, 1);
                                                         privMB = [math]::Round($start.priv / 1MB, 1); threads = $start.threads; handles = $start.handles;
                                                         gameMs = ''; dwmMs = '' }
    # past the permission probe (3 s) and the first update check (30 s)
    Start-Sleep -Seconds 38
    $rows['idle in tray'] = Window $p 30

    $g = Start-Process -FilePath "$gameDir\FootprintGame.exe" -PassThru
    Start-Sleep -Seconds 6
    $rows['game, overlay off'] = Window $p 15 $g
    $sh = New-Object -ComObject WScript.Shell
    $null = $sh.AppActivate($g.Id)
    Start-Sleep -Milliseconds 500
    $sh.SendKeys('%+o')
    Start-Sleep -Seconds 3
    $rows['game, overlay on'] = Window $p 20 $g
    $null = $sh.AppActivate($g.Id)
    $sh.SendKeys('%+x')   # crosshair on too
    Start-Sleep -Seconds 2
    $rows['overlay + crosshair'] = Window $p 15 $g
    Stop-Process $g -Force -ErrorAction SilentlyContinue
    # capture stops a minute after the game; then Reticle should be back to its idle size
    Start-Sleep -Seconds 70
    $rows['idle after the game'] = Window $p 15
    Start-Process -FilePath $path -ArgumentList '--quit' -Wait
    Start-Sleep -Seconds 2
    Get-Process Reticle -ErrorAction SilentlyContinue | Stop-Process -Force
    # printed straight to the log; the function's only output is the table's data
    "---- $label ($path, $([math]::Round((Get-Item $path).Length / 1KB)) KB) ----" | Out-Host
    $rows.GetEnumerator() | ForEach-Object { $o = $_.Value; [pscustomobject]@{ phase = $_.Key; 'CPU ms/s' = $o.cpuMsPerSec; 'working set MB' = $o.wsMB;
                                             'private MB' = $o.privMB; threads = $o.threads; handles = $o.handles;
                                             'game CPU ms/s' = $o.gameMs; 'dwm CPU ms/s' = $o.dwmMs } } | Format-Table -AutoSize | Out-String -Width 220 | Out-Host
    $log = Get-Content "$data\reticle.log" -ErrorAction SilentlyContinue
    $log | Select-Object -Last 12 | Out-Host
    $log | Where-Object { $_ -match 'profile:' } | ForEach-Object { ($_ -split ' \| ') -join "`n    " } | Out-Host
    $rows
}

$runs = @{ base = @(); this = @() }
for ($r = 1; $r -le $Repeat; $r++) {
    if ($Baseline -and (Test-Path $Baseline)) { $runs.base += ,(Measure-One "latest release (run $r)" $Baseline) }
    $runs.this += ,(Measure-One "this build (run $r)" $Exe)
}
if ($Repeat -gt 1 -and $runs.base.Count) {
    "---- average of $Repeat runs: latest release -> this build ----"
    $phases = 'idle in tray', 'game, overlay off', 'game, overlay on', 'overlay + crosshair', 'idle after the game'
    $avg = { param($list, $phase, $field) $v = @($list | ForEach-Object { $_[$phase].$field } | Where-Object { $_ -ne '' }); if ($v.Count) { [math]::Round(($v | Measure-Object -Average).Average, 2) } else { '' } }
    $phases | ForEach-Object { [pscustomobject]@{ phase = $_;
        'CPU ms/s' = "$(& $avg $runs.base $_ 'cpuMsPerSec') -> $(& $avg $runs.this $_ 'cpuMsPerSec')";
        'private MB' = "$(& $avg $runs.base $_ 'privMB') -> $(& $avg $runs.this $_ 'privMB')";
        'game CPU ms/s' = "$(& $avg $runs.base $_ 'gameMs') -> $(& $avg $runs.this $_ 'gameMs')";
        'dwm CPU ms/s' = "$(& $avg $runs.base $_ 'dwmMs') -> $(& $avg $runs.this $_ 'dwmMs')" } } | Format-Table -AutoSize | Out-String -Width 220
}

if ($Profile -and (Test-Path $Profile)) { $null = Measure-One 'this build, timed' $Profile }
exit 0
