@echo off
title Pikmin 3DS updater
powershell -NoProfile -ExecutionPolicy Bypass -Command "$s=(Get-Content -LiteralPath '%~f0' -Raw) -split '#PSSTART#'; Invoke-Expression $s[2]"
echo.
pause
exit /b
#PSSTART#
$ErrorActionPreference = 'Stop'
try {
    # 1. newest patch zip from Downloads -> C:\work3ds
    $dl = Join-Path $env:USERPROFILE 'Downloads'
    $zip = Get-ChildItem -LiteralPath $dl -Filter 'pikmin3ds_*.zip' -ErrorAction SilentlyContinue | Sort-Object LastWriteTime -Descending | Select-Object -First 1
    if ($zip) {
        Write-Host "Applying $($zip.Name) ..." -ForegroundColor Cyan
        Expand-Archive -LiteralPath $zip.FullName -DestinationPath 'C:\work3ds' -Force
    } else {
        Write-Host 'No pikmin3ds zip found in Downloads - just rebuilding.' -ForegroundColor Yellow
    }

    # 2. build
    $bash = @('C:\devkitPro\msys2\usr\bin\bash.exe', 'C:\msys64\usr\bin\bash.exe') | Where-Object { Test-Path $_ } | Select-Object -First 1
    if (-not $bash) { throw 'Could not find MSYS2 (looked in C:\devkitPro\msys2 and C:\msys64).' }
    Write-Host 'Building (this can take a while)...' -ForegroundColor Cyan
    & $bash -lc 'cd /c/work3ds/pikmin3ds && make'
    if ($LASTEXITCODE -ne 0) { throw 'The build failed. Take a photo or copy of the text above and send it to Claude.' }
    $out = 'C:\work3ds\pikmin3ds\pikmin3ds.3dsx'

    # 3. SD card: grab the logs from the last run, then put the new build on it
    $sd = Get-PSDrive -PSProvider FileSystem | Where-Object { $_.Root -ne 'C:\' -and (Test-Path (Join-Path $_.Root '3ds')) } | Select-Object -First 1
    $logs = Join-Path ([Environment]::GetFolderPath('Desktop')) 'pikmin_logs'
    if ($sd) {
        $root = $sd.Root
        New-Item -ItemType Directory -Force -Path $logs | Out-Null
        foreach ($f in 'pikmin_log.txt', 'watchdog.txt', 'gpuprobe.txt') {
            $p = Join-Path $root "pikmin\$f"
            if (Test-Path $p) { Copy-Item -LiteralPath $p -Destination $logs -Force }
        }
        Copy-Item -LiteralPath $out -Destination (Join-Path $root '3ds') -Force
        Write-Host ''
        Write-Host "DONE. New build copied to the SD card ($root). Put the card back in the 3DS and run it." -ForegroundColor Green
        Write-Host "Logs from the last run are in the 'pikmin_logs' folder on your Desktop (send those to Claude)." -ForegroundColor Green
    } else {
        Copy-Item -LiteralPath $out -Destination ([Environment]::GetFolderPath('Desktop')) -Force
        Write-Host ''
        Write-Host 'DONE. No SD card found, so pikmin3ds.3dsx is on your Desktop - copy it into the 3ds folder on the SD card.' -ForegroundColor Green
    }
} catch {
    Write-Host ''
    Write-Host $_.Exception.Message -ForegroundColor Red
}
