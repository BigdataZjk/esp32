#!/bin/zsh
set -euo pipefail
cd "${0:A:h}"

tools_root="$(cd ../.. && pwd)/.build"
developer="${XIAOZHI_XCODE_DEVELOPER:-/Applications/Xcode.app/Contents/Developer}"
toolchain="$developer/Toolchains/XcodeDefault.xctoolchain/usr/bin"
sdk="$developer/Platforms/iPhoneOS.platform/Developer/SDKs/iPhoneOS.sdk"
make_tool="${XIAOZHI_MAKE:-/Library/Developer/CommandLineTools/usr/bin/make}"
[[ -x "$make_tool" ]] || make_tool="$(command -v make)"
version=1.6.1
archive="$tools_root/opus-$version.tar.gz"
source_dir="$tools_root/opus-$version"
install_dir="$tools_root/iphone-opus"
checksum=6ffcb593207be92584df15b32466ed64bbec99109f007c82205f0194572411a1

mkdir -p "$tools_root"
if [[ ! -f "$archive" ]] || ! print -r -- "$checksum  $archive" | shasum -a 256 -c --status; then
    curl --fail --location --connect-timeout 10 --max-time 600 --retry 2 \
        "https://downloads.xiph.org/releases/opus/opus-$version.tar.gz" -o "$archive.part"
    print -r -- "$checksum  $archive.part" | shasum -a 256 -c --status
    mv "$archive.part" "$archive"
fi
if [[ ! -f "$source_dir/CMakeLists.txt" ]]; then
    tar -xzf "$archive" -C "$tools_root"
fi

cmake -S "$source_dir" -B "$tools_root/iphone-opus-build" \
    -DCMAKE_SYSTEM_NAME=iOS -DCMAKE_OSX_ARCHITECTURES=arm64 -DCMAKE_OSX_SYSROOT="$sdk" \
    -DCMAKE_OSX_DEPLOYMENT_TARGET=26.0 -DCMAKE_C_COMPILER="$toolchain/clang" \
    -DCMAKE_MAKE_PROGRAM="$make_tool" \
    -DCMAKE_AR="$toolchain/ar" -DCMAKE_RANLIB="$toolchain/ranlib" \
    -DCMAKE_TRY_COMPILE_TARGET_TYPE=STATIC_LIBRARY -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_INSTALL_PREFIX="$install_dir" -DCMAKE_INSTALL_LIBDIR=lib \
    -DOPUS_BUILD_TESTING=OFF -DOPUS_BUILD_PROGRAMS=OFF
cmake --build "$tools_root/iphone-opus-build" --parallel 6
cmake --install "$tools_root/iphone-opus-build"
