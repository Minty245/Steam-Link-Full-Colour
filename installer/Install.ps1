<#
  Steam Link Full Colour - PC install (no administrator rights needed).

  Installs the SteamVR driver to %LOCALAPPDATA%\Programs\SteamLinkFullColour\driver\slfc and registers it with
  vrpathreg. Run with SteamVR closed. Undo: Uninstall.cmd. Off switch without uninstalling: create
  %TEMP%\slfc_off (checked when SteamVR starts).
  Don't run it together with Steam Link Pyrowave: it stays inactive while Pyrowave's backend is loaded.
#>
$ErrorActionPreference = 'Stop'
$here = $PSScriptRoot
$version = (Get-Content (Join-Path $here 'VERSION') -ErrorAction SilentlyContinue | Select-Object -First 1)
$dest = Join-Path $env:LOCALAPPDATA 'Programs\SteamLinkFullColour'

# From Steam Link Pyrowave's installer
function Find-VrPathReg {
    $steam = $null
    try { $steam = (Get-ItemProperty 'HKCU:\SOFTWARE\Valve\Steam' -Name SteamPath).SteamPath } catch {}
    if (-not $steam) { $steam = Join-Path ${Env:ProgramFiles(x86)} 'Steam' }
    $candidates = @((Join-Path $steam 'steamapps\common\SteamVR\bin\win64\vrpathreg.exe'))
    $lib = Join-Path $steam 'steamapps\libraryfolders.vdf'
    if (Test-Path $lib) {
        try {
            foreach ($m in (Select-String -Path $lib -Pattern '"path"\s+"([^"]+)"' -AllMatches).Matches) {
                $p = $m.Groups[1].Value -replace '\\\\', '\'
                try { $candidates += [System.IO.Path]::Combine($p, 'steamapps\common\SteamVR\bin\win64\vrpathreg.exe') } catch {}
            }
        } catch { Write-Warning "Could not read $lib ($($_.Exception.Message)); looking in the main Steam folder only." }
    }
    foreach ($c in $candidates) {
        try { if ([System.IO.File]::Exists($c)) { return $c } } catch {}
    }
    throw 'SteamVR not found (vrpathreg.exe). Install SteamVR from Steam first.'
}

Write-Host "Steam Link Full Colour $version - PC install" -ForegroundColor Cyan
if (-not (Test-Path (Join-Path $here 'driver\slfc\bin\win64\driver_slfc.dll'))) {
    throw 'driver\slfc is missing next to this script. Run Install.cmd from the extracted package.'
}
foreach ($p in 'vrserver', 'vrmonitor', 'vrcompositor') {
    if (Get-Process $p -ErrorAction SilentlyContinue) { throw 'SteamVR is running. Close SteamVR, then run the installer again.' }
}
$vrpathreg = Find-VrPathReg

New-Item -ItemType Directory -Force -Path $dest | Out-Null
$target = Join-Path $dest 'driver'
if (Test-Path $target) { Remove-Item -Recurse -Force $target }
Copy-Item -Recurse -Force (Join-Path $here 'driver') $target
foreach ($f in 'Uninstall.ps1', 'Uninstall.cmd', 'VERSION', 'README.txt', 'OPENVR_LICENSE.txt') {
    $src = Join-Path $here $f
    if (Test-Path $src) { Copy-Item -Force $src $dest }
}
Set-Content -Encoding UTF8 -Path (Join-Path $dest 'vrpathreg.path') -Value $vrpathreg

$driverDir = Join-Path $dest 'driver\slfc'
& $vrpathreg adddriver $driverDir
if ($LASTEXITCODE -ne 0) { Write-Warning "vrpathreg adddriver returned $LASTEXITCODE" }
$vrpaths = Join-Path $env:LOCALAPPDATA 'openvr\openvrpaths.vrpath'
$listed = $false
try { $listed = [bool](@((Get-Content -Raw $vrpaths | ConvertFrom-Json).external_drivers) | Where-Object { $_ -and $_.TrimEnd('\') -ieq $driverDir }) } catch {}
if (-not $listed) { throw "SteamVR's driver list ($vrpaths) does not contain $driverDir after vrpathreg." }
Write-Host "Registered the SteamVR driver: $driverDir"

if (Test-Path (Join-Path $env:TEMP 'slfc_off')) { Write-Warning "%TEMP%\slfc_off exists: the driver stays inactive until you delete it." }
if (-not (Test-Path (Join-Path $env:TEMP 'slp_driver_disabled')) -and
    (Test-Path (Join-Path $env:LOCALAPPDATA 'Programs\SteamLinkPyrowave\driver\slp'))) {
    Write-Warning 'Steam Link Pyrowave is installed and enabled: this driver stays inactive while Pyrowave runs. To test, create %TEMP%\slp_driver_disabled (turns Pyrowave off; delete it to turn Pyrowave back on).'
}
Write-Host ''
Write-Host 'Installed.' -ForegroundColor Green
Write-Host "Log: $env:LOCALAPPDATA\SteamLinkFullColour\logs\slfc.log"
