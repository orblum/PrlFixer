# Third-party notices

PrlFixer-setup.exe contains PrlFixerDecoder.dll, which includes the following
third-party software.

## FFmpeg 5.1.6

- Parts used: libavcodec (H.264 decoder only) and libavutil, statically linked.
- License: GNU Lesser General Public License, version 2.1 or later.
  The full text ships next to this file as `COPYING.LGPLv2.1`
  (also in the source tree: `hwdec/third_party/ffmpeg/COPYING.LGPLv2.1`).
- Copyright: the FFmpeg developers, see https://ffmpeg.org.
- Source code: the unmodified FFmpeg 5.1.6 release is in this repository at
  `hwdec/third_party/ffmpeg/`, and at https://ffmpeg.org/releases/ffmpeg-5.1.6.tar.gz.
- Build: `scripts/build_ffmpeg.ps1` (MSVC, ARM64EC). Configure options:

  ```
  --toolchain=msvc --target-os=win64 --arch=aarch64 --enable-cross-compile
  --extra-cflags=-arm64EC --extra-ldflags=-machine:arm64ec --disable-asm
  --enable-static --disable-shared --disable-debug --disable-autodetect
  --enable-w32threads --disable-programs --disable-doc --disable-network
  --disable-avdevice --disable-avformat --disable-avfilter --disable-swscale
  --disable-swresample --disable-postproc --disable-everything --enable-decoder=h264
  ```

- Relinking: you may rebuild PrlFixerDecoder.dll against a modified FFmpeg with
  this repository's scripts (`scripts/setup.ps1`, then `scripts/build.ps1`; replace the
  sources in `hwdec/third_party/ffmpeg/` first).
