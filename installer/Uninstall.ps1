<# Steam Link Full Colour - PC uninstall. Run with SteamVR closed. #>
$ErrorActionPreference = 'Stop'
$dest = Join-Path $env:LOCALAPPDATA 'Programs\SteamLinkFullColour'
foreach ($p in 'vrserver', 'vrmonitor', 'vrcompositor') {
    if (Get-Process $p -ErrorAction SilentlyContinue) { throw 'SteamVR is running. Close SteamVR, then run the uninstaller again.' }
}
$driverDir = Join-Path $dest 'driver\slfc'
$vrpathreg = $null
$saved = Join-Path $dest 'vrpathreg.path'
if (Test-Path $saved) { $vrpathreg = (Get-Content $saved | Select-Object -First 1).Trim() }
if ($vrpathreg -and (Test-Path $vrpathreg)) {
    & $vrpathreg removedriver $driverDir
    Write-Host "Unregistered $driverDir"
} else {
    Write-Warning "vrpathreg not found: remove $driverDir from %LOCALAPPDATA%\openvr\openvrpaths.vrpath (external_drivers) by hand."
}
# The script itself lives in $dest: remove everything else, then the folder once PowerShell has exited
Get-ChildItem $dest | Where-Object { $_.Name -ne 'Uninstall.ps1' } | Remove-Item -Recurse -Force
Start-Process -WindowStyle Hidden cmd.exe -ArgumentList "/c timeout /t 2 >nul & rmdir /s /q `"$dest`""
Write-Host 'Uninstalled (logs in %LOCALAPPDATA%\SteamLinkFullColour are kept).' -ForegroundColor Green
