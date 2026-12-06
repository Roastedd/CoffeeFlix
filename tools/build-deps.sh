#!/usr/bin/env bash
# Builds the third-party libraries CoffeeFlix needs that devkitPro doesn't ship
# as packages, and installs them into deps/install (picked up by the Makefile).
#
# Run inside the devkitpro/devkitppc container (or any shell with DEVKITPRO,
# DEVKITPPC and WUT_ROOT set).
#
#   tools/build-deps.sh                 # Wii U libraries -> deps/install
#   tools/build-deps.sh --host          # same libraries for the desktop preview -> deps/host
#   tools/build-deps.sh --host libsmb2  # only the listed libraries (ffmpeg, libsmb2, sdl2, libmocha)
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
DEPS="$ROOT/deps"
JOBS="${JOBS:-$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 4)}"
HOST=0
[ "${1:-}" = "--host" ] && { HOST=1; shift; }
ONLY="${*:-ffmpeg libsmb2 sdl2 libmocha}"

if [ $HOST = 1 ]; then
    PREFIX="$DEPS/host"
else
    PREFIX="$DEPS/install"
    : "${DEVKITPRO:?DEVKITPRO must be set}"
    : "${DEVKITPPC:=$DEVKITPRO/devkitPPC}"
    : "${WUT_ROOT:=$DEVKITPRO/wut}"
    export PATH="$DEVKITPPC/bin:$PATH"
fi

FFMPEG_REPO="https://github.com/GaryOderNichts/FFmpeg-wiiu.git"
FFMPEG_REV="24997bdb3e5a3bc666f05e1497b0c102390f9ae0"
# libsmb2 master after 6.2 (2024), which misses a year of PDU validation fixes.
LIBSMB2_REPO="https://github.com/sahlberg/libsmb2.git"
LIBSMB2_REV="557e837d3e00636b543f17ba1b9bdf872fa1644d"
# devkitPro's SDL 2.32.10, the version of their package (SDL2_image and SDL2_ttf are
# built against it), patched so the Wii U renderer converts YUV video on the GPU (and scales
# it bicubic for textures set to SDL_ScaleModeBest).
SDL2_REPO="https://github.com/devkitPro/SDL.git"
SDL2_REV="a8f1e43a4a9d70cbae397433e1a3dd40113679aa"
# libmocha (LGPL-3.0, wiiu-env's, the library Aroma's own tools use): raw reads of the console's USB device through
# the system's file server, with the Mocha payload that Aroma runs on. For a USB DVD drive the system keeps for itself.
LIBMOCHA_REPO="https://github.com/wiiu-env/libmocha.git"
LIBMOCHA_REV="50fefdf8307a875c63bdbdcf6c973779d4ddac92"

mkdir -p "$DEPS/src" "$PREFIX"

fetch() { # fetch <dir> <repo> <rev>
    local dir="$DEPS/src/$1"
    if [ ! -d "$dir/.git" ]; then
        git init -q "$dir"
        git -C "$dir" remote add origin "$2"
    fi
    if [ "$(git -C "$dir" rev-parse -q --verify HEAD 2>/dev/null)" != "$3" ]; then
        git -C "$dir" fetch -q --depth 1 origin "$3"
        git -C "$dir" checkout -q --force FETCH_HEAD
    fi
}

sha1() { if command -v sha1sum >/dev/null; then sha1sum; else shasum; fi; }  # macOS has only shasum

# A library is rebuilt when its revision, its build function or its patches change.
stamp_for() { # stamp_for <name> <rev>
    local patches="$(cat "$ROOT/tools/patches/$1"/*.patch 2>/dev/null | sha1 | cut -c1-12)"
    echo "$PREFIX/.$1-$2-$(declare -f "build_$1" | sha1 | cut -c1-12)-$patches"
}

# Applies tools/patches/<name>/*.patch on a pristine checkout.
apply_patches() { # apply_patches <name> <dir>
    git -C "$2" reset -q --hard
    git -C "$2" clean -fdxq   # out-of-tree builds need a pristine source dir
    local p
    for p in "$ROOT/tools/patches/$1"/*.patch; do
        [ -f "$p" ] || continue
        echo "$1: applying $(basename "$p")"
        git -C "$2" apply "$p"
    done
}

build_ffmpeg() {
    local stamp="$(stamp_for ffmpeg "$FFMPEG_REV")"
    [ -f "$stamp" ] && { echo "ffmpeg: up to date"; return; }

    fetch ffmpeg "$FFMPEG_REPO" "$FFMPEG_REV"
    local src="$DEPS/src/ffmpeg"
    apply_patches ffmpeg "$src"
    local build="$DEPS/build/ffmpeg-$([ $HOST = 1 ] && echo host || echo wiiu)"
    rm -rf "$build" && mkdir -p "$build" && cd "$build"

    local target video_decoders
    if [ $HOST = 1 ]; then
        target=(--disable-asm --extra-cflags="-O2")
        video_decoders=h264,hevc,vp8,vp9,mpeg4,mpeg1video,mpeg2video,mjpeg,png
    else
        local arch="-mcpu=750 -meabi -mhard-float"
        local opt="-O3 -fomit-frame-pointer -fno-math-errno -fno-trapping-math"
        target=(
            --enable-cross-compile
            --cross-prefix="$DEVKITPPC/bin/powerpc-eabi-"
            --arch=ppc --cpu=750 --target-os=none
            --extra-cflags="-D__WIIU__ $opt $arch -I$WUT_ROOT/include -I$DEVKITPRO/portlibs/wiiu/include -I$DEVKITPRO/portlibs/ppc/include"
            --extra-cxxflags="-D__WIIU__ $opt $arch"
            --extra-ldflags="-specs=$WUT_ROOT/share/wut.specs -L$WUT_ROOT/lib -L$DEVKITPRO/portlibs/wiiu/lib -L$DEVKITPRO/portlibs/ppc/lib"
            --extra-libs="-lmbedtls -lmbedx509 -lmbedcrypto -lz -lwut"
        )
        video_decoders=h264_wiiu,h264,hevc,vp8,vp9,mpeg4,mpeg1video,mpeg2video,mjpeg,png
        # The older formats of PC and phone collections, all native (LGPL) and standard-definition software decoders:
        # Windows Media (.wmv/.asf), DivX 3, H.263 (old phone .3gp), Flash video 1, Theora, RealVideo.
        video_decoders+=,wmv1,wmv2,wmv3,vc1,msmpeg4v1,msmpeg4v2,msmpeg4v3,h263,h263i,flv,theora,rv10,rv20,rv30,rv40
    fi

    "$src/configure" --prefix="$PREFIX" \
        "${target[@]}" \
        --disable-shared --enable-static \
        --disable-runtime-cpudetect \
        --disable-programs --disable-doc --disable-debug \
        --disable-avdevice --disable-avfilter --disable-postproc \
        --disable-everything \
        --enable-version3 \
        --enable-network --enable-mbedtls --enable-zlib \
        --disable-bzlib --disable-iconv --disable-lzma \
        --disable-securetransport --disable-xlib \
        --enable-decoder="$video_decoders" \
        --enable-decoder=aac,aac_latm,ac3,eac3,mp3,mp3float,mp2,flac,vorbis,opus,alac,wavpack \
        --enable-decoder=pcm_s16le,pcm_s16be,pcm_s24le,pcm_s32le,pcm_f32le,pcm_u8,pcm_dvd,dca \
        --enable-decoder=dvdsub \
        --enable-decoder=wmav1,wmav2,wmapro,amrnb,amrwb,ape,cook,mp1,adpcm_ima_wav,adpcm_ms,adpcm_ima_qt,pcm_alaw,pcm_mulaw,pcm_s24be,pcm_s8 \
        --enable-decoder=subrip,srt,ass,ssa,mov_text,webvtt \
        --enable-demuxer=mov,matroska,avi,flv,live_flv,mpegts,mpegps,mpegvideo,hls,h264,hevc,m4v \
        --enable-demuxer=mp3,aac,ac3,eac3,flac,ogg,wav,wv,image2 \
        --enable-demuxer=asf,rm,aiff,ape,amr,amrnb,amrwb,dts,dtshd \
        --enable-demuxer=srt,ass,webvtt,concat \
        --enable-parser=h264,hevc,vp8,vp9,mpeg4video,mpegvideo,aac,aac_latm,ac3,mpegaudio,flac,vorbis,opus,dca,dvdsub,h263,vc1,cook,vp3,rv30,rv40 \
        --enable-bsf=h264_mp4toannexb,hevc_mp4toannexb,aac_adtstoasc,extract_extradata \
        --enable-protocol=file,http,https,tcp,tls,hls,crypto,httpproxy,data,rtmp,rtmps

    make -j"$JOBS"
    make install
    rm -f "$PREFIX"/.ffmpeg-*
    touch "$stamp"
}

# SMB2/3 client for network shares. The Wii U CMake wrapper selects the
# library's CafeOS port.
build_libsmb2() {
    local stamp="$(stamp_for libsmb2 "$LIBSMB2_REV")"
    [ -f "$stamp" ] && { echo "libsmb2: up to date"; return; }

    local cmake opts=(
        -DCMAKE_BUILD_TYPE=Release -DBUILD_SHARED_LIBS=OFF -DENABLE_EXAMPLES=OFF
        -DENABLE_LIBKRB5=OFF -DENABLE_GSSAPI=OFF -DENABLE_LIBDCERPC=OFF
    )
    if [ $HOST = 1 ]; then
        cmake=cmake
        opts+=(-DCMAKE_POSITION_INDEPENDENT_CODE=ON)  # linked into a PIE
    else
        cmake="$DEVKITPRO/portlibs/wiiu/bin/powerpc-eabi-cmake"  # no PIC: elf2rpl rejects it
    fi
    fetch libsmb2 "$LIBSMB2_REPO" "$LIBSMB2_REV"
    local build="$DEPS/build/libsmb2-$([ $HOST = 1 ] && echo host || echo wiiu)"
    rm -rf "$build"
    "$cmake" -S "$DEPS/src/libsmb2" -B "$build" -DCMAKE_INSTALL_PREFIX="$PREFIX" "${opts[@]}"
    cmake --build "$build" -j"$JOBS"
    cmake --install "$build"
    rm -f "$PREFIX"/.libsmb2-*
    touch "$stamp"
}

# SDL2 with NV12 and IYUV textures in the Wii U renderer (bicubic ones for SDL_ScaleModeBest),
# and a 1280x720 GamePad copy of a window drawn at a 1080p TV's size. The Makefile searches
# deps/install before the portlibs, so this libSDL2.a replaces the package's.
build_sdl2() {
    [ $HOST = 1 ] && { echo "sdl2: the desktop build uses the system SDL2"; return; }
    local stamp="$(stamp_for sdl2 "$SDL2_REV")"
    [ -f "$stamp" ] && { echo "sdl2: up to date"; return; }

    fetch sdl2 "$SDL2_REPO" "$SDL2_REV"
    apply_patches sdl2 "$DEPS/src/sdl2"
    local build="$DEPS/build/sdl2-wiiu"
    rm -rf "$build"
    "$DEVKITPRO/portlibs/wiiu/bin/powerpc-eabi-cmake" -S "$DEPS/src/sdl2" -B "$build" \
        -DCMAKE_INSTALL_PREFIX="$PREFIX" -DCMAKE_BUILD_TYPE=Release
    cmake --build "$build" -j"$JOBS"
    cmake --install "$build"
    rm -f "$PREFIX"/.sdl2-*
    touch "$stamp"
}

build_libmocha() {
    [ $HOST = 1 ] && { echo "libmocha: Wii U only"; return; }
    local stamp="$(stamp_for libmocha "$LIBMOCHA_REV")"
    [ -f "$stamp" ] && { echo "libmocha: up to date"; return; }
    fetch libmocha "$LIBMOCHA_REPO" "$LIBMOCHA_REV"
    git -C "$DEPS/src/libmocha" clean -fdxq
    make -C "$DEPS/src/libmocha" -j"$JOBS" dist-bin
    tar -xjf "$DEPS/src/libmocha"/libmocha-*.tar.bz2 -C "$PREFIX"  # lib/libmocha.a, include/mocha
    rm -f "$PREFIX"/.libmocha-*
    touch "$stamp"
}

for lib in $ONLY; do
    declare -F "build_$lib" >/dev/null || { echo "Unknown library: $lib (ffmpeg, libsmb2, sdl2, libmocha)" >&2; exit 1; }
done
for lib in $ONLY; do "build_$lib"; done
echo "Dependencies installed to $PREFIX"
