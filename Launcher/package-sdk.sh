#!/usr/bin/env bash
# runs with the bash of macOS too
set -euo pipefail

launcher=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
rid=${1:-}
case "$rid" in
    linux-x64) host="Linux x86_64" cpus="v2 v3" ;;
    linux-arm64) host="Linux aarch64" cpus=arm64 ;;
    osx-arm64) host="Darwin arm64" cpus=arm64 ;;
    *) host="" ;;
esac
[[ -n "$host" && $(uname -sm) == "$host" ]] || {
    echo "Usage: package-sdk.sh {linux-x64|linux-arm64|osx-arm64} [--version VERSION] [--build-dir DIR] [--stage-dir DIR] [--output-dir DIR] [--parallel N]" >&2
    echo "Every SDK has to be made on its own kind of computer." >&2
    exit 2
}
shift
build="$launcher/artifacts/sdk-build/$rid"
stage="$launcher/artifacts/sdk/$rid"
output="$launcher/dist"
parallel=$(getconf _NPROCESSORS_ONLN)
options=()
while (( $# )); do
    [[ $# -ge 2 && -n "$2" && "$2" != --* ]] || { echo "missing value for $1" >&2; exit 2; }
    case "$1" in
        --build-dir) build=$2 ;;
        --stage-dir) stage=$2 ;;
        --output-dir) output=$2 ;;
        --parallel) parallel=$2 ;;
        --version) options+=("$1" "$2") ;;
        *) echo "unknown option $1" >&2; exit 2 ;;
    esac
    shift 2
done

# what the compiler and linker of each system need
if [[ "$rid" == osx-arm64 ]]; then
    bash "$launcher/prepare-macos-tools.sh"
    bin="$launcher/artifacts/portable-tools/toolchain-macos/bin"
    cc=/usr/bin/clang cxx=/usr/bin/clang++
    # homebrew's libraries are for this macos only and no player has them
    platform=(-DCMAKE_OSX_ARCHITECTURES=arm64 -DCMAKE_OSX_DEPLOYMENT_TARGET=12.0
        -DCMAKE_OSX_SYSROOT="$(xcrun --sdk macosx --show-sdk-path)"
        -DCMAKE_EXE_LINKER_FLAGS="-fuse-ld=lld --ld-path=$bin/ld64.lld"
        "-DCMAKE_IGNORE_PREFIX_PATH=/opt/homebrew;/usr/local" -DPython3_EXECUTABLE="$(command -v python3)"
        -DMKW_ARM_CPU=apple-m1 -DFASTGEN_ARM_CPU=apple-m1)
    # apple's ar and ranlib write the time otherwise
    export ZERO_AR_DATE=1
else
    arch=${host#Linux }
    gcc=/usr/lib/gcc/$arch-linux-gnu/13
    [[ "$(getconf GNU_LIBC_VERSION)" == "glibc 2.39" && -f "$gcc/libstdc++.a" ]] || {
        echo "Package on Ubuntu 24.04 with libstdc++-13-dev." >&2
        exit 1
    }
    bash "$launcher/prepare-portable-tools.sh" --arch "$arch"
    bin="$launcher/artifacts/portable-tools/toolchain-$arch/bin"
    cc="$bin/clang" cxx="$bin/clang++"
    platform=(-DCMAKE_C_FLAGS="--gcc-install-dir=$gcc" -DCMAKE_CXX_FLAGS="--gcc-install-dir=$gcc"
        -DCMAKE_EXE_LINKER_FLAGS=-fuse-ld=lld)
    if [[ "$rid" == linux-arm64 ]]; then platform+=(-DMKW_ARM_CPU=armv8-a -DFASTGEN_ARM_CPU=armv8-a); fi
fi
source "$launcher/download-verified.sh"
download_verified "$launcher/artifacts/downloads/LLVM-22.1.8-LICENSE.TXT" \
    "https://raw.githubusercontent.com/llvm/llvm-project/llvmorg-22.1.8/LICENSE.TXT" \
    8d85c1057d742e597985c7d4e6320b015a9139385cff4cbae06ffc0ebe89afee
export PATH="$bin:$PATH"
# keep __DATE__ and __TIME__ stable across SDK releases
export SOURCE_DATE_EPOCH=946684800
for cpu in $cpus; do
    level=()
    if [[ "$cpu" != arm64 ]]; then level=(-DMKW_X86_CPU_PROFILE="$cpu"); fi
    # bash 3 refuses an empty array without the +
    cmake -S "$launcher/../runtime" -B "$build/$cpu" -G Ninja \
        -DCMAKE_BUILD_TYPE=Release -DCMAKE_C_COMPILER="$cc" -DCMAKE_CXX_COMPILER="$cxx" \
        -DCMAKE_ASM_COMPILER="$cc" -DCMAKE_MAKE_PROGRAM="$bin/ninja" \
        "${platform[@]}" ${level[@]+"${level[@]}"} \
        -DMKW_BUILD_PLATFORM_TESTS=OFF -DMKW_BUILD_SDK=ON \
        -DBUILD_SHARED_LIBS=OFF -DAURORA_SDL3_PROVIDER=vendor -DCMAKE_DISABLE_FIND_PACKAGE_absl=ON \
        -DCMAKE_DISABLE_FIND_PACKAGE_PNG=ON -DCMAKE_DISABLE_FIND_PACKAGE_Freetype=ON \
        -DZLIB_USE_STATIC_LIBS=ON -DUSE_STATIC_MBEDTLS_LIBRARY=ON -DUSE_SHARED_MBEDTLS_LIBRARY=OFF \
        -DFT_DISABLE_BZIP2=ON -DCMAKE_POLICY_DEFAULT_CMP0168=NEW
    cmake --build "$build/$cpu" --target mkw_sdk --parallel "$parallel"
done
python3 "$launcher/package_sdk.py" --build "$build" --stage "$stage" --llvm "$bin" --cmake "$bin/cmake" \
    --output "$output/WiiCompiled-SDK-$rid.zip" ${options[@]+"${options[@]}"}
