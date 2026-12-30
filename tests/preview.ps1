# Reticle - records the README preview clip (CI, Windows): Reticle's overlay and crosshair over the
# made-up scene of fakegame.exe --preview. Every number on it is measured live from that scene.
#
#   preview.ps1 -Exe dist\Reticle.exe -Game dist\fakegame.exe [-Seconds 6] [-Fps 10]
#
# Prints each frame as a base64 JPEG between PREVIEW-FRAME-<n>-BEGIN and -END lines.
param([string]$Exe, [string]$Game, [int]$Seconds = 6, [int]$Fps = 10)

$ErrorActionPreference = 'Continue'
$data = "$env:LOCALAPPDATA\Reticle"
$gameDir = "$env:RUNNER_TEMP\SteamLibrary\steamapps\common\Skyline"
New-Item -ItemType Directory -Force $gameDir | Out-Null
Copy-Item $Game "$gameDir\Skyline.exe" -Force
Get-Process Reticle -ErrorAction SilentlyContinue | Stop-Process -Force
Remove-Item $data -Recurse -Force -ErrorAction SilentlyContinue
New-Item -ItemType Directory -Force $data | Out-Null
# overlay and crosshair on for new games; the stats this machine can measure (it has no GPU or sensors):
# FPS, frame time, graph, lows, CPU use, RAM and time played
$stats = 1 + 2 + 4 + 8 + 16 + 2048 + 8192
@"
{ "schema": 2, "overlayNewGames": true, "crosshairDefault": true,
  "overlay": { "stats": $stats, "statsKnown": 65535 } }
"@ | Set-Content -Encoding utf8 "$data\settings.json"

Start-Process -FilePath $Exe -ArgumentList '--tray'
Start-Sleep -Seconds 4
$g = Start-Process -FilePath "$gameDir\Skyline.exe" -ArgumentList '--preview' -PassThru
Start-Sleep -Seconds 3
$sh = New-Object -ComObject WScript.Shell
$null = $sh.AppActivate($g.Id)
# let the lows and the 4-second graph fill up
Start-Sleep -Seconds 9

Add-Type -AssemblyName System.Windows.Forms, System.Drawing
$jpeg = [System.Drawing.Imaging.ImageCodecInfo]::GetImageEncoders() | Where-Object { $_.MimeType -eq 'image/jpeg' }
$ep = New-Object System.Drawing.Imaging.EncoderParameters 1
$ep.Param[0] = New-Object System.Drawing.Imaging.EncoderParameter ([System.Drawing.Imaging.Encoder]::Quality), 92L
$area = New-Object System.Drawing.Rectangle 32, 32, 960, 540
$shots = New-Object System.Collections.Generic.List[System.Drawing.Bitmap]
$sw = [System.Diagnostics.Stopwatch]::StartNew()
$count = $Seconds * $Fps
# grab raw frames first and encode them afterwards, so the recording takes as little CPU from the
# "game" as it can
for ($i = 0; $i -lt $count; $i++) {
    while ($sw.ElapsedMilliseconds -lt $i * 1000 / $Fps) { Start-Sleep -Milliseconds 2 }
    $bmp = New-Object System.Drawing.Bitmap $area.Width, $area.Height
    $gr = [System.Drawing.Graphics]::FromImage($bmp)
    $gr.CopyFromScreen($area.Location, [System.Drawing.Point]::Empty, $area.Size)
    $gr.Dispose()
    $shots.Add($bmp)
}
$elapsed = $sw.ElapsedMilliseconds
$frames = New-Object System.Collections.Generic.List[byte[]]
foreach ($bmp in $shots) {
    $ms = New-Object System.IO.MemoryStream
    $bmp.Save($ms, $jpeg, $ep)
    $frames.Add($ms.ToArray())
    $bmp.Dispose()
}
"recorded $($frames.Count) frames in $elapsed ms"
for ($i = 0; $i -lt $frames.Count; $i++) {
    "PREVIEW-FRAME-$i-BEGIN"
    [Convert]::ToBase64String($frames[$i]) -split '(.{4000})' | Where-Object { $_ }
    "PREVIEW-FRAME-$i-END"
}
Stop-Process $g -Force -ErrorAction SilentlyContinue
Start-Process -FilePath $Exe -ArgumentList '--quit' -Wait
Get-Content "$data\reticle.log" -ErrorAction SilentlyContinue | Select-Object -Last 20
exit 0
