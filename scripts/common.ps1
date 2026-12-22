# Shared by the build scripts (dot-source it): finds Visual Studio and runs
# commands in its environment, on an ARM64 or an x64 build machine.
$ErrorActionPreference = 'Stop'
$RepoRoot = Split-Path $PSScriptRoot -Parent

$vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
$vsPath = if (Test-Path $vswhere) { & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.ARM64EC -property installationPath }
if (-not $vsPath) { throw 'Visual Studio (or Build Tools) with the ARM64EC C++ tools was not found' }
$VcVars = Join-Path $vsPath 'VC\Auxiliary\Build\vcvarsall.bat'

# vcvarsall argument for code that runs on <target>, from the build machine's own architecture.
$hostArch = (Get-ItemProperty 'HKLM:\SYSTEM\CurrentControlSet\Control\Session Manager\Environment').PROCESSOR_ARCHITECTURE
function Get-VcArch([ValidateSet('arm64', 'x64')] [string]$Target) {
    if ($hostArch -eq 'ARM64') { if ($Target -eq 'arm64') { 'arm64' } else { 'arm64_amd64' } }
    else { if ($Target -eq 'arm64') { 'x64_arm64' } else { 'x64' } }
}

# WDK user-mode DDI headers (d3d10umddi.h) and the SDK headers of the same
# version, fetched by setup.ps1.
function Get-DdiInclude {
    $wdk = Join-Path $RepoRoot 'deps\wdk'; $sdk = Join-Path $RepoRoot 'deps\sdk'
    if (-not (Test-Path "$wdk\um\d3d10umddi.h") -or -not (Test-Path "$sdk\um\windows.h")) { throw 'headers missing: run setup.ps1 first' }
    "/I`"$wdk\um`" /I`"$wdk\shared`" /I`"$sdk\um`" /I`"$sdk\shared`" /I`"$wdk\km`""
}

# Runs $Cmd with the compilers for <target> (arm64 also builds ARM64EC with /arm64EC).
function Invoke-Vc([ValidateSet('arm64', 'x64')] [string]$Target, [string]$Cmd) {
    # vcvarsall writes harmless noise to stderr; keep everything on stdout.
    $text = cmd /c "`"$VcVars`" $(Get-VcArch $Target) >nul 2>&1 && $Cmd 2>&1"
    $text | ForEach-Object { Write-Host $_ }
    if ($LASTEXITCODE -ne 0) { throw "build failed: $Cmd" }
}
