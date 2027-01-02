#!/usr/bin/env bash
# Prepares the pinned tools that package-sdk.sh builds the macOS SDK with. Apple's own compiler does
# the compiling. Only ld64.lld and its libLLVM.dylib go to players.
# prepare-portable-tools.sh is its Linux counterpart. Runs with the bash of macOS.
set -euo pipefail

script_dir=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
source "$script_dir/download-verified.sh"
[[ "$(uname -sm)" == "Darwin arm64" ]] || { echo "prepare-macos-tools.sh: needs a Mac with Apple Silicon" >&2; exit 1; }

toolchain="$script_dir/artifacts/portable-tools/toolchain-macos"
downloads="$script_dir/artifacts/downloads"
if [[ -x "$toolchain/bin/ld64.lld" ]]; then
    echo "prepare-macos-tools.sh: reusing existing tools at $toolchain"
    exit 0
fi
mkdir -p "$downloads" "$(dirname "$toolchain")"
work=$(mktemp -d "$(dirname "$toolchain")/.building-macos-XXXXXX")
trap 'rm -rf "$work"' EXIT
bin="$work/toolchain/bin"
mkdir -p "$bin" "$work/toolchain/share"

# lld: the one of llvm.org needs macos 14, the one that comes with rust runs on macos 11.
rust=rustc-1.101.0-aarch64-apple-darwin
download_verified "$downloads/$rust.tar.xz" "https://static.rust-lang.org/dist/$rust.tar.xz" \
    363255fc6383e76914f449499d3262fffa7cedbd1f3141f43a042656372ed1f4
lld="$rust/rustc/lib/rustlib/aarch64-apple-darwin/bin/rust-lld"
tar -xf "$downloads/$rust.tar.xz" -C "$work" "$lld" "$rust/rustc/lib/libLLVM.dylib"
# lld acts on the name it is started with
cp "$work/$lld" "$bin/ld64.lld"
cp "$work/$rust/rustc/lib/libLLVM.dylib" "$bin/"
install_name_tool -delete_rpath /Users/runner/work/rust/rust/build/aarch64-apple-darwin/llvm/lib \
    -change @rpath/libLLVM.dylib @loader_path/libLLVM.dylib "$bin/ld64.lld"

# llvm-nm, and compiler-rt for the few functions clang expects beside the system libraries.
llvm=LLVM-22.1.8-macOS-ARM64
download_verified "$downloads/$llvm.tar.xz" \
    "https://github.com/llvm/llvm-project/releases/download/llvmorg-22.1.8/$llvm.tar.xz" \
    f260f4f7c0d430828a81ae8a3826a1d63fc0963ec2459489308cc23b1f7eab4f
builtins="$llvm/lib/clang/22/lib/darwin/libclang_rt.osx.a"
tar -xf "$downloads/$llvm.tar.xz" -C "$work" "$llvm/bin/llvm-nm" "$builtins"
cp "$work/$llvm/bin/llvm-nm" "$bin/"
lipo "$work/$builtins" -thin arm64 -output "$bin/libclang_rt.osx.a"

cmake=cmake-4.3.3-macos-universal
download_verified "$downloads/$cmake.tar.gz" \
    "https://github.com/Kitware/CMake/releases/download/v4.3.3/$cmake.tar.gz" \
    5221a13450c7a0219a2a0d1b6c9085eb06489721fafd8488ccebc1584175d2fb
tar -xzf "$downloads/$cmake.tar.gz" -C "$work"
cp "$work/$cmake/CMake.app/Contents/bin/cmake" "$bin/"
cp -R "$work/$cmake/CMake.app/Contents/share/cmake-4.3" "$work/toolchain/share/"

download_verified "$downloads/ninja-1.13.2-mac.zip" \
    "https://github.com/ninja-build/ninja/releases/download/v1.13.2/ninja-mac.zip" \
    c99048673aa765960a99cf10c6ddb9f1fad506099ff0a0e137ad8960a88f321b
unzip -oq "$downloads/ninja-1.13.2-mac.zip" -d "$bin"
chmod +x "$bin"/{ld64.lld,llvm-nm,cmake,ninja}

# an arm64 program has to have a signature, and a change breaks the one it had
codesign --force --sign - "$bin/libLLVM.dylib" "$bin/ld64.lld"

echo "prepare-macos-tools.sh: testing the tools..."
cat > "$work/test.cpp" <<'CPP'
#include <cstdio>
#include <stdexcept>
int main() {
    try { throw std::runtime_error("works"); }
    catch (const std::exception& error) { std::puts(error.what()); }
}
CPP
/usr/bin/clang++ -std=c++20 -mmacosx-version-min=12.0 -fuse-ld=lld --ld-path="$bin/ld64.lld" "$work/test.cpp" -o "$work/test"
[[ "$("$work/test")" == works ]] || { echo "prepare-macos-tools.sh: the test program is broken" >&2; exit 1; }
"$bin/cmake" --version
"$bin/ninja" --version
"$bin/llvm-nm" --version > /dev/null

rm -rf "$toolchain"
mv "$work/toolchain" "$toolchain"
echo "prepare-macos-tools.sh: tools ready at $toolchain"
