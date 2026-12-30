#!/bin/bash
# Build the FFmpeg package's C (docs/design.md §4): FFmpeg itself, LGPL-only and
# shared, then the glue that loads it at run time.
#
# `rae` runs this for a program that uses the package, once per version of it, with
# RAE_PACKAGE_INSTALL (where the result goes) and RAE_PACKAGE_CACHE (its folder for the rest).
#
#   1. Fetches the one pinned FFmpeg release below into the cache (never into this
#      repository) and refuses it unless its SHA-256 is the pinned one.
#   2. Configures it LGPL-only (--disable-gpl --disable-nonfree), shared, without its
#      programs, docs or any library it would find on the machine (--disable-autodetect),
#      with an explicit list of decoders, encoders, demuxers, muxers, parsers and
#      bitstream filters; refuses the result if its config.h says GPL or nonfree.
#   3. Builds and installs it into $RAE_PACKAGE_INSTALL/ffmpeg: libavcodec, libavformat and
#      libavutil as dylibs (.so on Linux, .dll on Windows). Its prefix is a neutral /ffmpeg
#      (installed there under DESTDIR), so no path of the machine that built it is inside
#      them, and on macOS
#      each names the others by @loader_path: they load from any one folder, the package's
#      build or an app's Contents/Frameworks, and a user can put their own build in their
#      place (the LGPL's condition, legal/NOTICE.md).
#   4. Compiles native/rae_ffmpeg_glue.c (which loads libavcodec and libavutil at run time:
#      a program links no FFmpeg) into lib/libraeffmpeg.a, and puts the LGPL text, the
#      notice, the configure line and the source's address and hash in legal/.
#   5. Writes BUNDLE: the files a program that ships must carry, one per line, each a path
#      in $RAE_PACKAGE_INSTALL then where it goes in a macOS app (tools/bundleFfmpeg.sh), or on
#      Windows beside the program.
#
# macOS first (Linux builds the same way, untested). Windows builds with MSYS2's CLANG64 and
# its nasm, and has FFmpeg's H.264 and HEVC decoders too, on the graphics card through D3D11,
# and encodes them with NVIDIA's encoder (its MIT headers pinned below) or Windows' own, and AAC
# (docs/design.md §1: Windows is FFmpeg only). Never iOS: an LGPL library inside an App Store
# app is not what this package offers (docs/design.md §4).
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
INSTALL="$RAE_PACKAGE_INSTALL"
CACHE="${RAE_PACKAGE_CACHE:-$INSTALL.cache}"
# Windows: tar and make take the C: of a path like C:/Users for something else
if command -v cygpath > /dev/null; then
  INSTALL="$(cygpath -u "$INSTALL")"
  CACHE="$(cygpath -u "$CACHE")"
fi

VERSION="9.1"
SHA256="1a4d394ae63d190a526cd052eb4415c156b5c5e2df37efab41a7de0b8fde2433"
URL="https://ffmpeg.org/releases/ffmpeg-$VERSION.tar.xz"
# Windows only: NVIDIA's headers for the encoder in its driver, as FFmpeg packs them (MIT)
NVIDIA_VERSION="12.1.14.0"
NVIDIA_SHA256="62b30ab37e4e9be0d0c5b37b8fee4b094e38e570984d56e1135a6b6c2c164c9f"
NVIDIA_URL="https://github.com/FFmpeg/nv-codec-headers/releases/download/n$NVIDIA_VERSION/nv-codec-headers-$NVIDIA_VERSION.tar.gz"
# What it can decode, encode, read and write; nothing else is built
COMPONENTS=(
  --enable-decoder=dnxhd,prores,vp8,vp9,ffv1
  --enable-encoder=dnxhd,ffv1
  --enable-demuxer=mov,matroska,mxf
  --enable-muxer=mov,matroska
  --enable-parser=dnxhd,vp8,vp9
  --enable-bsf=vp9_superframe_split
  --enable-protocol=file
)

case "$(uname -s)" in
  Darwin) libraryEnding="dylib" ;;
  Linux) libraryEnding="so" ;;
  MINGW*|MSYS*|CLANG*|UCRT*)
    libraryEnding="dll"
    if ! command -v nasm > /dev/null; then
      echo "ffmpeg: FFmpeg's fast code needs nasm: pacman -S mingw-w64-clang-x86_64-nasm" >&2
      exit 1
    fi
    ;;
  *) echo "ffmpeg: this package builds on macOS and Windows (and Linux), not on $(uname -s)" >&2; exit 1 ;;
esac
start=$(date +%s)
mkdir -p "$CACHE"
# Fetches $1 into $2 unless it is there, and refuses it unless its SHA-256 is $3
fetch() {
  local got
  if [ ! -f "$2" ]; then
    echo "ffmpeg: fetching $1"
    curl -fL --retry 3 --max-time 600 -o "$2.part" "$1"
    mv "$2.part" "$2"
  fi
  if command -v shasum > /dev/null; then
    got="$(shasum -a 256 "$2" | cut -d' ' -f1)"
  else
    got="$(sha256sum "$2" | cut -d' ' -f1)"
  fi
  if [ "$got" != "$3" ]; then
    rm -f "$2"
    echo "ffmpeg: $1 has SHA-256 $got, not the pinned $3; refused" >&2
    exit 1
  fi
}
tarball="$CACHE/ffmpeg-$VERSION.tar.xz"
fetch "$URL" "$tarball" "$SHA256"

source="$CACHE/source"
rm -rf "$source"
mkdir -p "$source"
tar -xf "$tarball" -C "$source"
cd "$source/ffmpeg-$VERSION"

rm -rf "${INSTALL:?}"
mkdir -p "$INSTALL/include" "$INSTALL/lib" "$INSTALL/legal"
CONFIGURE=(
  --prefix=/ffmpeg
  --disable-gpl --disable-nonfree
  --enable-shared --disable-static
  --disable-programs --disable-doc
  --disable-autodetect --disable-everything --disable-network
  --disable-avdevice --disable-avfilter --disable-swscale --disable-swresample
  "${COMPONENTS[@]}"
)
if [ "$libraryEnding" = dylib ]; then
  CONFIGURE+=(--install-name-dir=@loader_path)
elif [ "$libraryEnding" = dll ]; then
  nvidiaTarball="$CACHE/nv-codec-headers-$NVIDIA_VERSION.tar.gz"
  fetch "$NVIDIA_URL" "$nvidiaTarball" "$NVIDIA_SHA256"
  tar -xf "$nvidiaTarball" -C "$source"
  nvidia="$source/nv-codec-headers-$NVIDIA_VERSION"
  # the notice its license asks for, from the header itself
  sed -n '1,/\*\//p' "$nvidia/include/ffnvcodec/nvEncodeAPI.h" > "$INSTALL/legal/NVIDIA-HEADERS"
  # FFmpeg's configure asks pkg-config for these headers, and for nothing else here: this
  # answers it, on a machine with or without a pkg-config
  cat > "$source/pkg-config" << ANSWER
#!/bin/sh
case "\$*" in
  --version) echo 1.0 ;;
  *ffnvcodec*) case "\$*" in *--cflags*) echo "-I../nv-codec-headers-$NVIDIA_VERSION/include" ;; esac ;;
  *) exit 1 ;;
esac
ANSWER
  chmod +x "$source/pkg-config"
  CONFIGURE+=(
    --target-os=mingw64 --arch=x86_64 --cc=clang --ar=llvm-ar --nm=llvm-nm --ranlib=llvm-ranlib
    --enable-w32threads --enable-d3d11va
    --enable-decoder=h264,hevc
    --pkg-config=../pkg-config --enable-ffnvcodec --enable-nvenc --enable-mediafoundation
    --enable-encoder=h264_nvenc,hevc_nvenc,h264_mf,hevc_mf,aac
    # FFmpeg compiles the d3d11va2 code only when d3d11va is asked for too
    --enable-hwaccel=h264_d3d11va,hevc_d3d11va,h264_d3d11va2,hevc_d3d11va2
  )
fi
echo "ffmpeg: configuring $VERSION (LGPL only)"
./configure "${CONFIGURE[@]}" > "$CACHE/configure.log" 2>&1 || {
  tail -20 "$CACHE/configure.log" >&2
  exit 1
}
if grep -q "#define CONFIG_GPL 1\|#define CONFIG_NONFREE 1" config.h; then
  echo "ffmpeg: the configured build would be GPL or nonfree; refused" >&2
  exit 1
fi
jobs="$(sysctl -n hw.ncpu 2>/dev/null || nproc 2>/dev/null || echo 4)"
echo "ffmpeg: building with $jobs jobs"
make -j"$jobs" > "$CACHE/make.log" 2>&1 || { tail -20 "$CACHE/make.log" >&2; exit 1; }
make install DESTDIR="$INSTALL" > "$CACHE/install.log" 2>&1 || { tail -20 "$CACHE/install.log" >&2; exit 1; }

cp COPYING.LGPLv2.1 "$INSTALL/legal/COPYING.LGPLv2.1"
cp "$HERE/../legal/NOTICE.md" "$INSTALL/legal/NOTICE.md"
printf '%s\n' "${CONFIGURE[@]}" > "$INSTALL/legal/CONFIGURE"
printf 'FFmpeg %s\n%s\nSHA-256 %s\n' "$VERSION" "$URL" "$SHA256" > "$INSTALL/legal/SOURCE"

cp "$HERE/rae_ffmpeg.h" "$INSTALL/include/"
objs="$(mktemp -d)"
libraryFolder="$INSTALL/ffmpeg/lib"
if [ "$libraryEnding" = dll ]; then
  libraryFolder="$(cygpath -m "$INSTALL/ffmpeg/bin")"
fi
cc -O2 -DNDEBUG -I"$HERE" -I"$INSTALL/ffmpeg/include" \
  -DRAE_FFMPEG_LIBRARY_DIR="\"$libraryFolder\"" -DRAE_FFMPEG_LIBRARY_ENDING="\"$libraryEnding\"" \
  -c "$HERE/rae_ffmpeg_glue.c" -o "$objs/rae_ffmpeg_glue.o"
ar rcs "$INSTALL/lib/libraeffmpeg.a" "$objs"/*.o
rm -rf "${objs:?}" "$source"

# What a shipped program carries (the LGPL's conditions, legal/NOTICE.md): the two
# libraries the glue loads, as files (not links), and legal/
avcodecMajor="$(sed -n 's/^#define LIBAVCODEC_VERSION_MAJOR *//p' "$INSTALL/ffmpeg/include/libavcodec/version_major.h")"
avutilMajor="$(sed -n 's/^#define LIBAVUTIL_VERSION_MAJOR *//p' "$INSTALL/ffmpeg/include/libavutil/version.h")"
fromFolder="ffmpeg/lib"
toFolder="Contents/Frameworks/"
toLegal="Contents/Resources/legal/ffmpeg"
if [ "$libraryEnding" = dylib ]; then
  avcodecFile="libavcodec.$avcodecMajor.dylib"
  avutilFile="libavutil.$avutilMajor.dylib"
elif [ "$libraryEnding" = dll ]; then
  avcodecFile="avcodec-$avcodecMajor.dll"
  avutilFile="avutil-$avutilMajor.dll"
  fromFolder="ffmpeg/bin"
  toFolder=""
  toLegal="legal/ffmpeg"
else
  avcodecFile="libavcodec.so.$avcodecMajor"
  avutilFile="libavutil.so.$avutilMajor"
fi
{
  echo "$fromFolder/$avutilFile $toFolder$avutilFile"
  echo "$fromFolder/$avcodecFile $toFolder$avcodecFile"
  for file in NOTICE.md COPYING.LGPLv2.1 CONFIGURE SOURCE NVIDIA-HEADERS; do
    if [ -f "$INSTALL/legal/$file" ]; then
      echo "legal/$file $toLegal/$file"
    fi
  done
} > "$INSTALL/BUNDLE"
end=$(date +%s)
echo "ffmpeg: FFmpeg $VERSION built into $INSTALL in $((end - start)) s"
