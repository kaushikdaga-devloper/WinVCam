#Requires -RunAsAdministrator

param(
    [string]$BuildDirectory
)

$ErrorActionPreference = 'Stop'
$sourceDll = $null
if (-not [string]::IsNullOrWhiteSpace($BuildDirectory)) {
    $buildPathInput = $BuildDirectory
    if (-not [System.IO.Path]::IsPathRooted($buildPathInput)) {
        $buildPathInput = Join-Path $PSScriptRoot $buildPathInput
    }
    $buildPath = (Resolve-Path -LiteralPath $buildPathInput).Path
    $sourceDll = Join-Path $buildPath 'bin\VCamSource.dll'
}
else {
    $packagedDll = Join-Path (Split-Path -Parent $PSScriptRoot) 'VCamSource.dll'
    if (Test-Path -LiteralPath $packagedDll -PathType Leaf) {
        $sourceDll = $packagedDll
    }
    else {
        $buildPath = (Resolve-Path -LiteralPath (Join-Path $PSScriptRoot '..\build')).Path
        $sourceDll = Join-Path $buildPath 'bin\VCamSource.dll'
    }
}
$installDirectory = Join-Path $env:ProgramData 'WinVCam'
$installedDll = Join-Path $installDirectory 'VCamSource.dll'
$regsvr32 = Join-Path $env:WINDIR 'System32\regsvr32.exe'

if (-not (Test-Path -LiteralPath $sourceDll -PathType Leaf)) {
    throw "VCamSource.dll was not found at '$sourceDll'. Build the x64 VCamSource target first."
}

New-Item -ItemType Directory -Path $installDirectory -Force | Out-Null
& icacls.exe $installDirectory /grant 'Users:(OI)(CI)M' 'NT AUTHORITY\LOCAL SERVICE:(OI)(CI)M' /T /C
if ($LASTEXITCODE -ne 0) {
    throw "Failed to grant WinVCam directory permissions with exit code $LASTEXITCODE."
}

Copy-Item -LiteralPath $sourceDll -Destination $installedDll -Force

& $regsvr32 /s $installedDll
if ($LASTEXITCODE -ne 0) {
    throw "regsvr32 registration failed with exit code $LASTEXITCODE."
}
