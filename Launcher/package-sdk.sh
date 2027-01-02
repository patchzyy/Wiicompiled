#!/usr/bin/env bash
set -euo pipefail

launcher=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
[[ ${1:-} == linux-x64 && $(uname -sm) == "Linux x86_64" ]] || {
    echo "Usage: package-sdk.sh linux-x64 [--version VERSION] [--build-dir DIR] [--stage-dir DIR] [--output-dir DIR] [--kinds-dir DIR] [--parallel N]" >&2
    exit 2
}
shift
build="$launcher/artifacts/sdk-build/linux-x64"
stage="$launcher/artifacts/sdk/linux-x64"
output="$launcher/dist"
parallel=$(nproc)
options=()
while (( $# )); do
    [[ $# -ge 2 && -n "$2" && "$2" != --* ]] || { echo "missing value for $1" >&2; exit 2; }
    case "$1" in
        --build-dir) build=$2 ;;
        --stage-dir) stage=$2 ;;
        --output-dir) output=$2 ;;
        --parallel) parallel=$2 ;;
        --version|--kinds-dir) options+=("$1" "$2") ;;
        *) echo "unknown option $1" >&2; exit 2 ;;
    esac
    shift 2
done

gcc=/usr/lib/gcc/x86_64-linux-gnu/13
[[ "$(getconf GNU_LIBC_VERSION)" == "glibc 2.39" && -f "$gcc/libstdc++.a" ]] || {
    echo "Package on Ubuntu 24.04 with libstdc++-13-dev." >&2
    exit 1
}
bash "$launcher/prepare-portable-tools.sh" --arch x86_64
source "$launcher/download-verified.sh"
download_verified "$launcher/artifacts/downloads/LLVM-22.1.8-LICENSE.TXT" \
    "https://raw.githubusercontent.com/llvm/llvm-project/llvmorg-22.1.8/LICENSE.TXT" \
    8d85c1057d742e597985c7d4e6320b015a9139385cff4cbae06ffc0ebe89afee
bin="$launcher/artifacts/portable-tools/toolchain-x86_64/bin"
export PATH="$bin:$PATH"
# keep __DATE__ and __TIME__ stable across SDK releases
export SOURCE_DATE_EPOCH=946684800
for cpu in v2 v3; do
    cmake -S "$launcher/../runtime" -B "$build/$cpu" -G Ninja \
        -DCMAKE_BUILD_TYPE=Release -DCMAKE_C_COMPILER="$bin/clang" -DCMAKE_CXX_COMPILER="$bin/clang++" \
        -DCMAKE_ASM_COMPILER="$bin/clang" -DCMAKE_MAKE_PROGRAM="$bin/ninja" \
        -DCMAKE_C_FLAGS="--gcc-install-dir=$gcc" -DCMAKE_CXX_FLAGS="--gcc-install-dir=$gcc" \
        -DCMAKE_EXE_LINKER_FLAGS=-fuse-ld=lld -DMKW_X86_CPU_PROFILE="$cpu" \
        -DMKW_BUILD_PRODUCTS=OFF -DMKW_BUILD_PLATFORM_TESTS=OFF -DMKW_BUILD_SDK=ON \
        -DBUILD_SHARED_LIBS=OFF -DAURORA_SDL3_PROVIDER=vendor -DCMAKE_DISABLE_FIND_PACKAGE_absl=ON \
        -DCMAKE_DISABLE_FIND_PACKAGE_PNG=ON -DCMAKE_DISABLE_FIND_PACKAGE_Freetype=ON \
        -DZLIB_USE_STATIC_LIBS=ON -DUSE_STATIC_MBEDTLS_LIBRARY=ON -DUSE_SHARED_MBEDTLS_LIBRARY=OFF \
        -DFT_DISABLE_BZIP2=ON -DCMAKE_POLICY_DEFAULT_CMP0168=NEW
    cmake --build "$build/$cpu" --target mkw_sdk --parallel "$parallel"
done
python3 "$launcher/package_sdk.py" --build "$build" --stage "$stage" --llvm "$bin" --cmake "$bin/cmake" \
    --output "$output/WiiCompiled-SDK-linux-x64.zip" "${options[@]}"
