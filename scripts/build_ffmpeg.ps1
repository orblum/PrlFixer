# Builds hwdec\third_party\ffmpeg (FFmpeg 5.1.6, LGPL) as ARM64EC static libraries
# with only the H.264 decoder, into hwdec\out\ffmpeg-arm64ec\install.
# Needs Visual Studio and MSYS2 (bash, make, diffutils; see setup.ps1).
param([string]$Msys = 'C:\msys64')
. (Join-Path $PSScriptRoot 'common.ps1')
$src = Join-Path $RepoRoot 'hwdec\third_party\ffmpeg'
$build = Join-Path $RepoRoot 'hwdec\out\ffmpeg-arm64ec'
New-Item -ItemType Directory -Force $build | Out-Null

$configure = @(
    '--toolchain=msvc --target-os=win64 --arch=aarch64 --enable-cross-compile',
    '--extra-cflags=-arm64EC --extra-ldflags=-machine:arm64ec --disable-asm',
    '--enable-static --disable-shared --disable-debug --disable-autodetect --enable-w32threads',
    '--disable-programs --disable-doc --disable-network',
    '--disable-avdevice --disable-avformat --disable-avfilter --disable-swscale --disable-swresample --disable-postproc',
    '--disable-everything --enable-decoder=h264'
) -join ' '
# configure has no option for the archiver; lib.exe must be told the machine.
$make = "make -j8 ARFLAGS='-nologo -machine:arm64ec'"

# MSYS2 has its own link.exe (coreutils); put MSVC's tools first.
$sh = @"
set -e
export PATH="`$(dirname "`$(which cl)"):`$PATH"
cd "`$(cygpath -u '$build')"
"`$(cygpath -u '$src')/configure" --prefix="`$PWD/install" $configure > configure.out 2>&1 || { tail -30 configure.out; exit 1; }
$make > make.out 2>&1 || { grep -n -i -A3 'error' make.out | head -40; exit 1; }
$make install > install.out 2>&1
echo FFMPEG_OK
"@
[IO.File]::WriteAllText("$build\run.sh", $sh.Replace("`r`n", "`n"))
$env:MSYS2_PATH_TYPE = 'inherit'; $env:MSYSTEM = 'MSYS'
Invoke-Vc arm64 "`"$Msys\usr\bin\bash.exe`" -l `"$build\run.sh`""
