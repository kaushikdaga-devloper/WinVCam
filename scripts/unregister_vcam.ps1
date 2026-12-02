#Requires -RunAsAdministrator

$ErrorActionPreference = 'Stop'
$installedDll = Join-Path $env:ProgramData 'WinVCam\VCamSource.dll'
$regsvr32 = Join-Path $env:WINDIR 'System32\regsvr32.exe'

if (-not (Test-Path -LiteralPath $installedDll -PathType Leaf)) {
    throw "VCamSource.dll was not found at '$installedDll'."
}

& $regsvr32 /u /s $installedDll
if ($LASTEXITCODE -ne 0) {
    throw "regsvr32 unregistration failed with exit code $LASTEXITCODE."
}

Remove-Item -LiteralPath $installedDll
