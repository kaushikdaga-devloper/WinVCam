[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)]
    [string]$ReleaseFolder
)

$ErrorActionPreference = 'Stop'
$repositoryRoot = $null
$currentDirectory = $PSScriptRoot
while ($currentDirectory) {
    if (Test-Path -LiteralPath (Join-Path $currentDirectory 'CMakeLists.txt') -PathType Leaf) {
        $repositoryRoot = $currentDirectory
        break
    }
    $parentDirectory = Split-Path -Parent $currentDirectory
    if (-not $parentDirectory -or $parentDirectory -eq $currentDirectory) {
        break
    }
    $currentDirectory = $parentDirectory
}
if (-not $repositoryRoot) {
    $repositoryRoot = (Resolve-Path -LiteralPath (Join-Path $PSScriptRoot '..')).Path
}
$releasePathInput = $ReleaseFolder
if (-not [System.IO.Path]::IsPathRooted($releasePathInput)) {
    $releasePathInput = Join-Path $repositoryRoot $releasePathInput
}
$releaseRoot = (Resolve-Path -LiteralPath $releasePathInput).Path

$binaryDirectories = @(
    (Join-Path $releaseRoot 'build\bin'),
    (Join-Path $releaseRoot 'bin'),
    $releaseRoot
)
$binaryDirectory = $null
foreach ($candidate in $binaryDirectories) {
    if ((Test-Path -LiteralPath (Join-Path $candidate 'WinVCam.exe') -PathType Leaf) -and
        (Test-Path -LiteralPath (Join-Path $candidate 'VCamSource.dll') -PathType Leaf)) {
        $binaryDirectory = $candidate
        break
    }
}
if (-not $binaryDirectory) {
    throw "WinVCam.exe and VCamSource.dll were not found in '$releaseRoot'."
}

$requiredRuntimeFamilies = @('avcodec', 'avformat', 'avutil', 'swscale', 'swresample')
$runtimeDlls = @()
foreach ($family in $requiredRuntimeFamilies) {
    $familyDlls = @(Get-ChildItem -LiteralPath $binaryDirectory -Filter "$family-*.dll" -File)
    if ($familyDlls.Count -eq 0) {
        throw "The release is missing the required $family runtime DLL."
    }
    $runtimeDlls += $familyDlls
}

$scriptDirectories = @(
    (Join-Path $releaseRoot 'scripts'),
    (Join-Path $repositoryRoot 'scripts')
)
$scriptDirectory = $null
foreach ($candidate in $scriptDirectories) {
    if ((Test-Path -LiteralPath (Join-Path $candidate 'register_vcam.ps1') -PathType Leaf) -and
        (Test-Path -LiteralPath (Join-Path $candidate 'unregister_vcam.ps1') -PathType Leaf)) {
        $scriptDirectory = $candidate
        break
    }
}
if (-not $scriptDirectory) {
    throw 'register_vcam.ps1 and unregister_vcam.ps1 were not found.'
}

$packageDirectory = Join-Path $repositoryRoot 'dist\WinVCam'
$packageScriptsDirectory = Join-Path $packageDirectory 'scripts'
New-Item -ItemType Directory -Path $packageDirectory -Force | Out-Null
New-Item -ItemType Directory -Path $packageScriptsDirectory -Force | Out-Null

Copy-Item -LiteralPath (Join-Path $binaryDirectory 'WinVCam.exe') -Destination $packageDirectory -Force
Copy-Item -LiteralPath (Join-Path $binaryDirectory 'VCamSource.dll') -Destination $packageDirectory -Force
foreach ($runtimeDll in $runtimeDlls) {
    Copy-Item -LiteralPath $runtimeDll.FullName -Destination $packageDirectory -Force
}
Copy-Item -LiteralPath (Join-Path $scriptDirectory 'register_vcam.ps1') `
    -Destination $packageScriptsDirectory -Force
Copy-Item -LiteralPath (Join-Path $scriptDirectory 'unregister_vcam.ps1') `
    -Destination $packageScriptsDirectory -Force

$ytDlpCandidates = @(
    (Join-Path $releaseRoot 'yt-dlp.exe'),
    (Join-Path $releaseRoot 'assets\yt-dlp.exe'),
    (Join-Path $repositoryRoot 'assets\yt-dlp.exe'),
    (Join-Path $releaseRoot '..\..\assets\yt-dlp.exe')
)
$ytDlpPath = $null
foreach ($candidate in $ytDlpCandidates) {
    if (Test-Path -LiteralPath $candidate -PathType Leaf) {
        $ytDlpPath = (Resolve-Path -LiteralPath $candidate).Path
        break
    }
}
if ($ytDlpPath) {
    $packageAssetsDirectory = Join-Path $packageDirectory 'assets'
    New-Item -ItemType Directory -Path $packageAssetsDirectory -Force | Out-Null
    Copy-Item -LiteralPath $ytDlpPath -Destination (Join-Path $packageAssetsDirectory 'yt-dlp.exe') -Force
}

$desktopDirectory = [System.Environment]::GetFolderPath([System.Environment+SpecialFolder]::DesktopDirectory)
$shortcutPath = Join-Path $desktopDirectory 'WinVCam.lnk'
$executablePath = Join-Path $packageDirectory 'WinVCam.exe'
$shell = New-Object -ComObject WScript.Shell
$shortcut = $shell.CreateShortcut($shortcutPath)
$shortcut.TargetPath = $executablePath
$shortcut.WorkingDirectory = $packageDirectory
$shortcut.IconLocation = "$executablePath,0"
$shortcut.Description = 'Start WinVCam'
$shortcut.Save()

Write-Output "Release package created at '$packageDirectory'."
Write-Output "Desktop shortcut created at '$shortcutPath'."
if (-not $ytDlpPath) {
    Write-Output 'yt-dlp.exe was not found; Media Link will request it at runtime.'
}
