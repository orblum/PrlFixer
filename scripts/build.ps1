# Builds the whole project: FFmpeg -> PrlFixerDecoder.dll, PrlFixer.dll ->
# PrlFixer-setup.exe with both DLLs embedded. out\release\ then holds what is
# published: the installer and the license notices.
# First time: .\scripts\setup.ps1   Then: .\scripts\build.ps1 [-Msys C:\msys64]
param([string]$Msys = 'C:\msys64')
. (Join-Path $PSScriptRoot 'common.ps1')
$cl = '/nologo /O2 /EHsc /std:c++17 /W3 /DUNICODE /D_UNICODE /DWIN32_LEAN_AND_MEAN /DNOMINMAX'
$inc = Get-DdiInclude

# PrlFixerDecoder.dll (ARM64EC), with FFmpeg linked in statically.
$src = Join-Path $RepoRoot 'hwdec\src'
$out = Join-Path $RepoRoot 'hwdec\out'
New-Item -ItemType Directory -Force $out | Out-Null
$ff = Join-Path $out 'ffmpeg-arm64ec\install'
if (-not (Test-Path "$ff\lib\libavcodec.a")) { & (Join-Path $PSScriptRoot 'build_ffmpeg.ps1') -Msys $Msys }
Invoke-Vc arm64 "cl $cl /arm64EC $inc /I`"$ff\include`" /LD `"$src\umd_proxy.cpp`" `"$src\umd9_proxy.cpp`" `"$src\sw_decoder.cpp`" /Fo`"$out\\`" /Fe`"$out\PrlFixerDecoder.dll`" /link /MACHINE:ARM64EC /DEF:`"$src\PrlFixerDecoder.def`" user32.lib bcrypt.lib `"$ff\lib\libavcodec.a`" `"$ff\lib\libavutil.a`""
$decoder = "$out\PrlFixerDecoder.dll"

# PrlFixer.dll (ARM64EC).
$src = Join-Path $RepoRoot 'shaderfix\src'
$out = Join-Path $RepoRoot 'shaderfix\out\fixonly'
New-Item -ItemType Directory -Force $out | Out-Null
Invoke-Vc arm64 "cl $cl /arm64EC $inc /LD `"$src\fixonly.cpp`" /Fo`"$out\\`" /Fe`"$out\PrlFixer.dll`" /link /MACHINE:ARM64EC /DEF:`"$src\PrlFixer.def`""
$fixer = "$out\PrlFixer.dll"

# PrlFixer-setup.exe (ARM64); main.cpp reads resource ids 1 and 2.
$src = Join-Path $RepoRoot 'installer'
$out = Join-Path $RepoRoot 'out\installer'
New-Item -ItemType Directory -Force $out | Out-Null
[IO.File]::WriteAllText("$out\setup.rc", "1 RCDATA `"$($fixer.Replace('\', '\\'))`"`r`n2 RCDATA `"$($decoder.Replace('\', '\\'))`"`r`n")
Invoke-Vc arm64 "rc /nologo /fo `"$out\setup.res`" `"$out\setup.rc`""
Invoke-Vc arm64 "cl $cl `"$src\main.cpp`" `"$src\core.cpp`" `"$out\setup.res`" /Fo`"$out\\`" /Fe`"$out\PrlFixer-setup.exe`" /link advapi32.lib shell32.lib ole32.lib /MANIFEST:EMBED /MANIFESTUAC:`"level='requireAdministrator'`""

$release = Join-Path $RepoRoot 'out\release'
New-Item -ItemType Directory -Force $release | Out-Null
Copy-Item "$out\PrlFixer-setup.exe", (Join-Path $RepoRoot 'THIRD_PARTY_NOTICES.md'), (Join-Path $RepoRoot 'hwdec\third_party\ffmpeg\COPYING.LGPLv2.1') $release -Force
Write-Host "done -> $release"
