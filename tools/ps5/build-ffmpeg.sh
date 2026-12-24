#!/usr/bin/env bash
# Cross-builds the FFmpeg libraries RPCS3 links (avformat, avcodec, avutil, swscale, swresample) for the PS5.
#
# RPCS3 normally takes prebuilt FFmpeg libraries from its ffmpeg-core submodule (3rdparty/ffmpeg); there are none
# for the PS5. This builds the same FFmpeg release (8.1.1, the version of 3rdparty/ffmpeg/include) with the same
# component set as ffmpeg-core's vcpkg recipe (3rdparty/ffmpeg/ffmpeg.patch): decoders, parsers, demuxers,
# muxers and encoders RPCS3 uses, no network, nothing autodetected. x86 assembly is off because no assembler
# (nasm) is part of the toolchain; the C and inline-assembly paths remain.
# PS5SX3 TB23: and the AC3 decoder and parser, which RPCS3's set lacks: the launcher plays a PS3 game-start sound in AC3 with
# its game boot screen (the person's own gameboot.ac3, or a firmware's gameboot_stereo.ac3: rpcs3/ps5/launcher/ps5_gameboot_sound.cpp).
#
#   tools/ps5/build-ffmpeg.sh <prefix>
#   tools/ps5/build-ffmpeg.sh --host <prefix>    the same libraries for Linux x86-64, for the host harness
#                                                (tools/ps5/host/, RPCS3_PS5_HOST)
#
# Environment: PS5_PAYLOAD_SDK, PS5_LLVM_DIR (see buildfiles/ps5/PS5Toolchain.cmake), and optionally
# PS5_FFMPEG_SRC, an FFmpeg n8.1.1 checkout; without it the tag is cloned from GitHub. --host needs PS5_LLVM_DIR
# only (its clang builds the host libraries).
set -euo pipefail

ffmpeg_tag=n8.1.1
ffmpeg_commit=239f2c733de417201d7ad3b3b8b0d9b63285b2b1
ffmpeg_url=https://github.com/FFmpeg/FFmpeg.git

host=0
if [[ ${1:-} == --host ]]; then
    host=1
    shift
fi
[[ $# -eq 1 ]] || { echo "usage: $0 [--host] <prefix>" >&2; exit 2; }
prefix=$(mkdir -p -- "$1" && cd -- "$1" && pwd)
repo=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/../.." && pwd)
(( host )) || : "${PS5_PAYLOAD_SDK:?PS5_PAYLOAD_SDK is not set}"
: "${PS5_LLVM_DIR:?PS5_LLVM_DIR is not set}"
export PS5_LIBCXX_DIR=${PS5_LIBCXX_DIR:-none}

work=$(mktemp -d)
trap 'rm -rf -- "$work"' EXIT

src=${PS5_FFMPEG_SRC:-}
if [[ -z $src ]]; then
    echo "==> [ffmpeg] cloning FFmpeg $ffmpeg_tag" >&2
    git clone -q --depth 1 --branch "$ffmpeg_tag" "$ffmpeg_url" "$work/src"
    src=$work/src
fi
have=$(git -C "$src" rev-parse HEAD 2>/dev/null || echo unknown)
[[ $have == "$ffmpeg_commit" ]] || { echo "FFmpeg source is $have, expected $ffmpeg_commit ($ffmpeg_tag)" >&2; exit 2; }

bin="$repo/buildfiles/ps5/bin"
if (( host )); then
    target=(--cc="$PS5_LLVM_DIR/bin/clang" --cxx="$PS5_LLVM_DIR/bin/clang++" --ld="$PS5_LLVM_DIR/bin/clang")
    what="Linux x86-64 (the host harness)"
else
    target=(--enable-cross-compile --target-os=freebsd --arch=x86_64
        --cc="$bin/ps5-clang" --cxx="$bin/ps5-clang++" --ld="$bin/ps5-clang")
    what="x86_64-sie-ps5"
fi
options=(
    --prefix="$prefix"
    "${target[@]}"
    --ar="$PS5_LLVM_DIR/bin/llvm-ar" --ranlib="$PS5_LLVM_DIR/bin/llvm-ranlib"
    --nm="$PS5_LLVM_DIR/bin/llvm-nm" --strip="$PS5_LLVM_DIR/bin/llvm-strip"
    --pkg-config=false
    --enable-static --disable-shared --enable-pic
    --disable-programs --disable-doc --disable-debug
    --disable-avdevice --disable-avfilter
    --disable-x86asm --enable-runtime-cpudetect
    --disable-autodetect --enable-pthreads
    --extra-cflags="-ffunction-sections -fdata-sections"
    # The component set of RPCS3's ffmpeg-core recipe (3rdparty/ffmpeg/ffmpeg.patch).
    --disable-everything --disable-network
    --enable-decoder=aac --enable-decoder=aac_latm --enable-decoder=atrac3 --enable-decoder=atrac3p
    --enable-decoder=atrac9 --enable-decoder=mp3 --enable-decoder=pcm_s16le --enable-decoder=pcm_s8
    --enable-decoder=mov --enable-decoder=h264 --enable-decoder=mpeg4 --enable-decoder=mpeg2video
    --enable-decoder=mjpeg --enable-decoder=mjpegb
    --enable-decoder=ac3 --enable-parser=ac3
    --enable-encoder=pcm_s16le --enable-encoder=mp3 --enable-encoder=ac3 --enable-encoder=aac
    --enable-encoder=ffv1 --enable-encoder=mpeg4 --enable-encoder=mjpeg --enable-encoder=h264
    --enable-muxer=avi --enable-muxer=h264 --enable-muxer=mjpeg --enable-muxer=mp4
    --enable-demuxer=h264 --enable-demuxer=m4v --enable-demuxer=mp3 --enable-demuxer=mpegvideo
    --enable-demuxer=mpegps --enable-demuxer=mjpeg --enable-demuxer=mov --enable-demuxer=avi
    --enable-demuxer=aac --enable-demuxer=pmp --enable-demuxer=oma --enable-demuxer=pcm_s16le
    --enable-demuxer=pcm_s8 --enable-demuxer=wav
    --enable-parser=h264 --enable-parser=mpeg4video --enable-parser=mpegaudio --enable-parser=mpegvideo
    --enable-parser=mjpeg --enable-parser=aac --enable-parser=aac_latm
    --enable-protocol=file
    --enable-bsf=mjpeg2jpeg
)

mkdir -p "$work/build"
echo "==> [ffmpeg] configuring FFmpeg $ffmpeg_tag for $what" >&2
(cd "$work/build" && "$src/configure" "${options[@]}") >"$work/configure.log" 2>&1 || {
    tail -n 30 "$work/configure.log" >&2
    [[ -f $work/build/ffbuild/config.log ]] && tail -n 40 "$work/build/ffbuild/config.log" >&2
    exit 1
}
echo "==> [ffmpeg] building" >&2
make -C "$work/build" -j"$(nproc)" >"$work/build.log" 2>&1 || {
    grep -E "error:" "$work/build.log" | head -n 40 >&2
    cp "$work/build.log" "$prefix/build-failed.log"
    exit 1
}
make -C "$work/build" install >/dev/null
printf '%s %s\n' "$ffmpeg_tag" "$ffmpeg_commit" >"$prefix/.ps5-ffmpeg-version"
echo "==> [ffmpeg] installed FFmpeg $ffmpeg_tag for $what in $prefix" >&2
