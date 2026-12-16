#!/bin/sh
# FFmpeg with only what Bink movies need (Bink video, Bink audio, the Bink demuxer, file access), as static
# libraries: libavformat, libavcodec, libavutil. LGPL build.
#   tools/build_ffmpeg.sh <ffmpeg source> <install dir> [android ndk]
# With an NDK: arm64 Android (API 29) for the APK; without: the host (tests).
set -e
SRC=$(cd "$1" && pwd)
OUT=$(mkdir -p "$2" && cd "$2" && pwd)
NDK=$3
BUILD=$OUT/build
rm -rf "$BUILD" && mkdir -p "$BUILD" && cd "$BUILD"
COMMON="--prefix=$OUT --disable-everything --disable-programs --disable-doc --disable-network --disable-autodetect
  --disable-avdevice --disable-swresample --disable-swscale --disable-postproc --disable-avfilter --disable-debug
  --enable-static --disable-shared --enable-pic
  --enable-decoder=bink --enable-decoder=binkaudio_rdft --enable-decoder=binkaudio_dct
  --enable-demuxer=bink --enable-protocol=file"
if [ -n "$NDK" ]; then
  TC=$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin
  "$SRC/configure" $COMMON --target-os=android --arch=aarch64 --enable-cross-compile \
    --cc="$TC/aarch64-linux-android29-clang" --cxx="$TC/aarch64-linux-android29-clang++" \
    --ar="$TC/llvm-ar" --ranlib="$TC/llvm-ranlib" --nm="$TC/llvm-nm" --strip="$TC/llvm-strip" \
    --extra-cflags="-O2 -fPIC" > configure.log
else
  "$SRC/configure" $COMMON --disable-x86asm > configure.log
fi
make -j"$(nproc)" > make.log 2>&1 || { tail -40 make.log; exit 1; }
make install > /dev/null
ls -la "$OUT/lib"
