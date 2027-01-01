#!/usr/bin/env bash
# Makes the toolchain folder of a Linux or macOS SDK: the programs WiiWizard starts in bin/, and for
# Linux the headers and libraries of Ubuntu 24.04 in sysroot/, so a game builds the same on every
# distribution and runs with glibc 2.38 or newer. A Mac brings its own compiler. An SDK cannot have
# symbolic links, or names that only differ in case.
set -euo pipefail

script_dir=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
source "$script_dir/download-verified.sh"

usage="Usage: prepare-sdk-toolchain.sh {linux-x64|linux-arm64|osx-arm64|osx-x64} TOOLCHAIN_DIR LICENSES_DIR"
[[ $# -eq 3 ]] || { echo "$usage" >&2; exit 2; }
rid=$1 toolchain=$2 licenses=$3
downloads="$script_dir/artifacts/downloads"
work="$script_dir/artifacts/.sdk-toolchain"
rm -rf "$toolchain" "$licenses" "$work"
mkdir -p "$toolchain/bin" "$licenses" "$work" "$downloads"

# the programs themselves only come with a link to their license, or none at all.
add_cmake_licenses() {
    mkdir -p "$licenses/CMake"
    cp -R "$1/doc/cmake/LICENSE.rst" "$1/doc/cmake"/cm* "$licenses/CMake/"
}
add_ninja_license() {
    download_verified "$downloads/ninja-1.13.2-COPYING" \
        "https://raw.githubusercontent.com/ninja-build/ninja/v1.13.2/COPYING" \
        eb7e9ab9690124c5c9f42bdc81383d886a3dede26345b6ed15bbad7caf81f7ea
    cp "$downloads/ninja-1.13.2-COPYING" "$licenses/Ninja-LICENSE.txt"
}

prepare_macos() {
    local cmake=cmake-4.4.3-macos-universal tool
    download_verified "$downloads/$cmake.tar.gz" \
        "https://github.com/Kitware/CMake/releases/download/v4.4.3/$cmake.tar.gz" \
        0c5d65251c14cc884bfa16bdbed3c263ce5bffe2e21c0d0d00962cb0610464fa
    tar -xzf "$downloads/$cmake.tar.gz" -C "$work"
    cmake="$work/$cmake/CMake.app/Contents"
    cp "$cmake/bin/cmake" "$toolchain/bin/"
    mkdir -p "$toolchain/share/cmake-4.4"
    cp -R "$cmake/share/cmake-4.4/Modules" "$cmake/share/cmake-4.4/Templates" "$toolchain/share/cmake-4.4/"
    add_cmake_licenses "$cmake"

    download_verified "$downloads/ninja-1.13.2-mac.zip" \
        "https://github.com/ninja-build/ninja/releases/download/v1.13.2/ninja-mac.zip" \
        c99048673aa765960a99cf10c6ddb9f1fad506099ff0a0e137ad8960a88f321b
    unzip -oq "$downloads/ninja-1.13.2-mac.zip" -d "$toolchain/bin"
    chmod +x "$toolchain/bin/ninja"
    add_ninja_license

    for tool in cmake ninja; do
        codesign --verify "$toolchain/bin/$tool" 2>/dev/null || codesign --force --sign - "$toolchain/bin/$tool"
    done
}

# name, version, source package, sha256 for amd64 and for arm64
ubuntu_packages='
libc6 2.39-0ubuntu8.14 glibc d8a19cfaa7f524f8027ba84763c984c2ca1667cc73f22c8bf9b9f8160e1019b6 c19b04f568eb86e020b2f5e6726e4c6a28409855fbc0eacd9bdaa9e43be92c2c
libc6-dev 2.39-0ubuntu8.14 glibc 1ee6a7cef6d2ee9afb84dad70f68723ec749110503d0ea70485beec2d1487d54 eea9ddd3a14d97656893ff2c34116e7f9e0931b272eb92147f7d805b7d9b15da
linux-libc-dev 6.8.0-163.163 linux 6d0ad16587ae547de7a777b27e41ad0f90e981c36e6cf9b5b99da8714d032834 f9fcfa6fb2aad3197ddd741f58e0103abd2927433633e8016ad1548f0a1e6242
gcc-13-base 13.3.0-6ubuntu2~24.04.2 gcc-13 caa8801348b2db39a319bc4dcbe979aa1974b61de5a4cd7adc806501168917b6 0c97aa675e7583ec57ec03d2645a24835e31ba11dd433d8980836d9c4c552232
libgcc-13-dev 13.3.0-6ubuntu2~24.04.2 gcc-13 577669ab6c521d0b874575d0a680b716cbc8bbdcd03840551c61fe249a4b7b4c adca1bc1b7e050e438768a0d5c3c1ceee1823ae7d9ee2e1ec1ae98255a943eeb
libstdc++-13-dev 13.3.0-6ubuntu2~24.04.2 gcc-13 5e1ad07b7381a525c63f02bf0132ca4d57d496f1500812dbf0ef2d16ba584f59 f4c79e5cbc1885f6f92978a2b4e345f60d30bba2a8beebfd07cc582750ac9af4'

prepare_sysroot() {
    local multiarch=$1 deb_arch=$2 sysroot="$toolchain/sysroot" ubuntu="$work/ubuntu"
    local name version source amd64 arm64 deb lib gcc file
    mkdir -p "$ubuntu"
    {
        echo "toolchain/sysroot holds headers and libraries of these Ubuntu 24.04 packages:"
        echo
        while read -r name version source amd64 arm64; do
            [[ -n "$name" ]] || continue
            [[ "$deb_arch" == amd64 ]] || amd64=$arm64
            deb="${name}_${version}_$deb_arch.deb"
            download_verified "$downloads/$deb" \
                "https://launchpad.net/ubuntu/+archive/primary/+files/$deb" "$amd64" >&2
            ar p "$downloads/$deb" data.tar.zst | tar --zstd -x -C "$ubuntu"
            echo "$name $version, source: https://launchpad.net/ubuntu/+source/$source/$version"
        done <<< "$ubuntu_packages"
    } > "$licenses/Ubuntu-packages.txt"

    lib="usr/lib/$multiarch"
    gcc="usr/lib/gcc/$multiarch/13"
    mkdir -p "$sysroot/$lib" "$sysroot/$gcc"
    cp -R "$ubuntu/usr/include" "$sysroot/usr/"
    # these have names that only differ in case, and no game configures a firewall.
    rm -rf "$sysroot/usr/include/linux/netfilter" "$sysroot/usr/include/linux/netfilter_ipv4" \
        "$sysroot/usr/include/linux/netfilter_ipv6"
    # the .a files of dl, pthread, rt and util are empty, glibc has them built in.
    for file in crt1.o Scrt1.o crti.o crtn.o libc.so libc.so.6 libc_nonshared.a libm.so libm.so.6 \
        libmvec.so.1 libdl.a libpthread.a librt.a libutil.a; do
        cp "$ubuntu/$lib/$file" "$sysroot/$lib/"
    done
    cp "$ubuntu/$lib"/ld-linux-*.so.* "$sysroot/$lib/"
    # without libstdc++.so and libgcc_s.so a game can only link the static ones, which every
    # distribution can run.
    cp "$ubuntu/$gcc"/crt*.o "$sysroot/$gcc/"
    for file in libgcc.a libgcc_eh.a libatomic.a libstdc++.a libstdc++fs.a libstdc++exp.a; do
        cp "$ubuntu/$gcc/$file" "$sysroot/$gcc/"
    done
    # these two are linker scripts that name the files above by their place on ubuntu.
    sed -i -E 's@/[^ ]*/@@g' "$sysroot/$lib/libc.so" "$sysroot/$lib/libm.so"

    cp "$ubuntu/usr/share/doc/libc6-dev/copyright" "$licenses/glibc-copyright.txt"
    cp "$ubuntu/usr/share/doc/linux-libc-dev/copyright" "$licenses/Linux-headers-copyright.txt"
    cp "$ubuntu/usr/share/doc/gcc-13-base/copyright" "$licenses/GCC-libraries-copyright.txt"
    for file in GPL-2 GPL-3 LGPL-2.1; do
        cp -L "/usr/share/common-licenses/$file" "$licenses/$file.txt"
    done
}

prepare_linux() {
    local arch=$1 multiarch=$1-linux-gnu deb_arch=$2 portable cmake llvm_license="$downloads/LLVM-22.1.8-LICENSE.TXT"
    bash "$script_dir/prepare-portable-tools.sh" --arch "$arch"
    portable="$script_dir/artifacts/portable-tools/toolchain-$arch"
    cp "$portable/bin/cmake" "$portable/bin/ninja" "$portable/bin/llvm-ar" "$toolchain/bin/"
    cp "$portable/bin/clang-22" "$toolchain/bin/clang"
    cp "$portable/bin/lld" "$toolchain/bin/ld.lld"
    # both programs act on the name they are started with. a second copy instead of a link would
    # make the SDK 270 MB larger.
    printf '%s\n' '#!/bin/sh' 'exec "${0%/*}/clang" --driver-mode=g++ "$@"' > "$toolchain/bin/clang++"
    printf '%s\n' '#!/bin/sh' 'exec "${0%/*}/llvm-ar" s "$@"' > "$toolchain/bin/llvm-ranlib"
    chmod +x "$toolchain/bin/clang++" "$toolchain/bin/llvm-ranlib"
    cp -R "$portable/share" "$toolchain/"
    # only the headers and compiler-rt's own functions. sanitizers, fuzzers and flang are most of the size.
    mkdir -p "$toolchain/lib"
    cp -R "$portable/lib/clang" "$toolchain/lib/"
    rm -rf "$toolchain"/lib/clang/*/bin "$toolchain"/lib/clang/*/share
    find "$toolchain"/lib/clang/*/lib ! -type d ! -name '*clang_rt.builtins*' ! -name 'clang_rt.crt*' -delete

    cmake="cmake-$("$toolchain/bin/cmake" --version | sed -n 's/^cmake version //p')-linux-$arch"
    tar -xzf "$downloads/$cmake.tar.gz" -C "$work" "$cmake/doc/cmake"
    add_cmake_licenses "$work/$cmake"
    add_ninja_license
    download_verified "$llvm_license" \
        "https://raw.githubusercontent.com/llvm/llvm-project/llvmorg-22.1.8/LICENSE.TXT" \
        8d85c1057d742e597985c7d4e6320b015a9139385cff4cbae06ffc0ebe89afee
    cp "$llvm_license" "$licenses/LLVM-LICENSE.txt"

    prepare_sysroot "$multiarch" "$deb_arch"

    echo "prepare-sdk-toolchain.sh: testing the toolchain..."
    cat > "$work/test.cpp" <<'CPP'
#include <cmath>
#include <iostream>
#include <string>
#include <thread>
int main(int argc, char**) {
    std::string text;
    std::thread([&] { text = std::to_string(std::lround(std::sqrt(argc * 1764.0))); }).join();
    std::cout << text << std::endl;
}
CPP
    # the same command WiiWizard tries before its first build
    "$toolchain/bin/clang++" --sysroot="$toolchain/sysroot" -std=c++20 -fuse-ld=lld \
        -static-libstdc++ -static-libgcc "$work/test.cpp" -o "$work/test"
    [[ "$("$work/test")" == 42 ]] || { echo "prepare-sdk-toolchain.sh: the test program is broken" >&2; exit 1; }
}

case "$rid" in
    linux-x64) prepare_linux x86_64 amd64 ;;
    linux-arm64) prepare_linux aarch64 arm64 ;;
    osx-arm64|osx-x64) prepare_macos ;;
    *) echo "$usage" >&2; exit 2 ;;
esac
rm -rf "$work"
