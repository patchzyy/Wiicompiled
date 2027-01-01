#!/usr/bin/env bash
# Tests a finished Linux or macOS SDK on its own platform, and uses it the way WiiWizard does: the
# toolchain moves to another folder than the rest, and a made-up game is translated, built and
# started. Runs with the bash of macOS. On Linux, a computer without any compiler proves the most.
set -euo pipefail
export LC_ALL=C

fail() { echo "test-sdk.sh: error: $*" >&2; exit 1; }
[[ $# -eq 2 ]] || { echo "Usage: test-sdk.sh WiiCompiled-SDK-<rid>.zip NEW_WORK_DIR" >&2; exit 2; }

script_dir=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
zip=$1 work=$2
[[ -f "$zip" ]] || fail "no such file: $zip"
[[ ! -e "$work" ]] || fail "$work already exists"
mkdir -p "$work"
work=$(cd "$work" && pwd)

rid=${zip##*WiiCompiled-SDK-}
rid=${rid%.zip}
tools="clang clang++ ld.lld llvm-ar llvm-ranlib cmake ninja"
licenses="LLVM-LICENSE.txt glibc-copyright.txt GCC-libraries-copyright.txt Linux-headers-copyright.txt Ubuntu-packages.txt"
case "$rid" in
    linux-x64) host=Linux-x86_64 cpu_flag=-DMKW_X86_CPU_PROFILE=v3 ;;
    linux-arm64) host=Linux-aarch64 cpu_flag=-DMKW_ARM_CPU=armv8-a ;;
    osx-arm64) host=Darwin-arm64 cpu_flag=-DMKW_ARM_CPU=apple-m1 tools="cmake ninja" licenses="" ;;
    osx-x64) host=Darwin-x86_64 cpu_flag=-DMKW_X86_CPU_PROFILE=v2 tools="cmake ninja" licenses="" ;;
    *) fail "not the name of a Linux or macOS SDK: $zip" ;;
esac
[[ "$(uname -s)-$(uname -m)" == "$host" ]] || fail "the $rid SDK can only be tested on $host"

echo "Checking the files..."
unzip -Z1 "$zip" > "$work/names"
if grep -nE '[\\:]|(^|/)(/|$)|[. ](/|$)|\.(dol|rel|rso|rvz|iso|wbfs)$' "$work/names"; then
    fail "WiiWizard refuses these names, or they belong to a game"
fi
tr '[:upper:]' '[:lower:]' < "$work/names" | sort | uniq -d > "$work/same-names"
[[ ! -s "$work/same-names" ]] || fail "names that only differ in case: $(cat "$work/same-names")"
unzip -Z "$zip" > "$work/list"
if grep '^l' "$work/list"; then fail "the SDK has symbolic links"; fi

# moved_from and moved_to also show that nothing remembers where it was first
moved_from="$work/first é"
moved_to="$work/other place é"
mkdir "$moved_from"
unzip -q "$zip" -d "$moved_from/sdk"
mv "$moved_from/sdk/Launcher/artifacts/toolchain" "$moved_from/toolchain"
for file in sdk-info.json netplay-build.txt translator/cli/Translator.Cli runtime/CMakeLists.txt \
    runtime/src/games/RMC/game.json aurora-main/CMakeLists.txt aurora-main/include/aurora/aurora.h \
    translator/src/Translator.Core/NewGame/Signatures.jsonl \
    Launcher/artifacts/native-prebuilt/native_prebuilt.cmake Launcher/artifacts/native-prebuilt/provenance.json \
    Launcher/artifacts/native-prebuilt/lib/libmkw_runtime.a; do
    [[ -s "$moved_from/sdk/$file" ]] || fail "the SDK has no $file"
done
for file in WiiCompiled-LICENSE.txt THIRD-PARTY-NOTICES.md Aurora-LICENSE.txt CMake/LICENSE.rst Ninja-LICENSE.txt $licenses; do
    [[ -s "$moved_from/sdk/licenses/$file" ]] || fail "the SDK has no licenses/$file"
done
grep -qE "\"rid\"[[:space:]]*:[[:space:]]*\"$rid\"" "$moved_from/sdk/sdk-info.json" || fail "sdk-info.json is for another platform"
for tool in $tools; do
    [[ -x "$moved_from/toolchain/bin/$tool" ]] || fail "toolchain/bin/$tool is missing or not executable"
done

# fails when a program needs more than the oldest system WiiWizard supports has.
check_program() {
    local newest
    if [[ "$host" == Darwin-* ]]; then
        codesign --verify --verbose "$1"
        lipo "$1" -verify_arch "${host#Darwin-}"
        return
    fi
    newest=$({ grep -aoE 'GLIBC_2\.[0-9]+' "$1" || true; } | sort -Vu | tail -n 1)
    [[ "$(printf '%s\n' "$newest" GLIBC_2.38 | sort -V | tail -n 1)" == GLIBC_2.38 ]] || fail "$1 needs $newest"
}
check_program "$moved_from/sdk/translator/cli/Translator.Cli"
for tool in $tools; do check_program "$moved_from/toolchain/bin/$tool"; done

start_game() {
    local output
    output=$("$1" --version) || fail "$1 does not start"
    echo "$output"
    [[ "$output" == WiiCompiled* ]] || fail "$1 did not print its version"
}

make_disc() {
    # $1 = folder, $2 = game id
    local words=() index=0 offset value word i
    mkdir -p "$1/sys"
    { printf '%s' "$2"; head -c 26 /dev/zero; printf 'SDK test'; head -c 56 /dev/zero; } > "$1/sys/boot.bin"
    while read -r offset value _; do
        [[ "$offset" != '#'* ]] || continue
        index=$((16#$offset / 4))
        words[index]=$value
    done < "$script_dir/test-game.txt"
    # the last line of the file is also the last word
    for ((i = 0; i <= index; i++)); do
        word=${words[i]:-00000000}
        printf "\\x${word:0:2}\\x${word:2:2}\\x${word:4:2}\\x${word:6:2}"
    done > "$1/sys/main.dol"
}

build_game() {
    # $1 = folder with the sdk and toolchain, $2 = game id. leaves the game in $1/$2/native/play.
    local sdk="$1/sdk" toolchain="$1/toolchain" workspace="$1/$2" bin="$1/toolchain/bin" platform folder libraries
    echo "Building $2..."
    mkdir -p "$workspace/translator/src/Translator.Core/NewGame"
    cp -R "$sdk/runtime" "$sdk/aurora-main" "$workspace/"
    cp "$sdk/translator/src/Translator.Core/NewGame/Signatures.jsonl" "$workspace/translator/src/Translator.Core/NewGame/"
    for folder in "$workspace/runtime/src/games"/*; do
        [[ "${folder##*/}" == "${2:0:3}" ]] || rm -rf "$folder"
    done
    make_disc "$work/disc-$2" "$2"

    if [[ "$host" == Darwin-* ]]; then
        platform=(-DCMAKE_C_COMPILER=/usr/bin/clang -DCMAKE_CXX_COMPILER=/usr/bin/clang++
            -DCMAKE_OSX_ARCHITECTURES="${host#Darwin-}" -DCMAKE_OSX_DEPLOYMENT_TARGET=12.0
            -DCMAKE_OSX_SYSROOT="$(xcrun --sdk macosx --show-sdk-path)" -DAURORA_SDL3_PROVIDER=vendor)
    else
        platform=(-DCMAKE_C_COMPILER="$bin/clang" -DCMAKE_CXX_COMPILER="$bin/clang++"
            -DCMAKE_AR="$bin/llvm-ar" -DCMAKE_RANLIB="$bin/llvm-ranlib" -DCMAKE_LINKER="$bin/ld.lld"
            -DCMAKE_SYSROOT="$toolchain/sysroot"
            "-DCMAKE_EXE_LINKER_FLAGS=-fuse-ld=lld -static-libstdc++ -static-libgcc")
    fi
    (
        cd "$workspace"
        "$sdk/translator/cli/Translator.Cli" new-game "$work/disc-$2" --name local
        "$sdk/translator/cli/Translator.Cli" translate --project projects/local/recomp.yml
        "$bin/cmake" -S runtime -B native -G Ninja -DCMAKE_BUILD_TYPE=Release "${platform[@]}" \
            -DMKW_BUILD_PLATFORM_TESTS=OFF -DMKW_TRANSLATED_COMPILE_JOBS=2 -DMKW_PLAY_FOLDER=ON \
            "$cpu_flag" -DMKW_REQUIRE_PREBUILT_RUNTIME=ON \
            -DMKW_NATIVE_PREBUILT_DIR="$sdk/Launcher/artifacts/native-prebuilt" -DCMAKE_MAKE_PROGRAM="$bin/ninja"
        "$bin/cmake" --build native --target WiiCompiled --parallel "$(getconf _NPROCESSORS_ONLN)"
    )

    local game="$workspace/native/play/WiiCompiled"
    check_program "$game"
    if [[ "$host" == Darwin-* ]]; then
        xcrun vtool -show-build "$game" | grep -E 'minos 12\.0$' || fail "the game is not for macOS 12.0"
        libraries=$(otool -L "$game" | sed 1d | { grep -vE '^[[:space:]]+(/usr/lib/|/System/Library/)' || true; })
    else
        libraries=$(ldd "$game" | { grep -vE 'linux-vdso\.so|/?ld-linux|lib(c|m|mvec|dl|rt|pthread)\.so' || true; })
    fi
    [[ -z "$libraries" ]] || fail "the game needs libraries that not every computer has: $libraries"
    start_game "$game"
}

# TES has no folder in runtime/src/games, so this is a game like most
build_game "$moved_from" TEST01

echo "Moving everything..."
mv "$moved_from" "$moved_to"
start_game "$moved_to/TEST01/native/play/WiiCompiled"
# this one also links the archive of its own game folder
build_game "$moved_to" RMCT01
echo "test-sdk.sh: the $rid SDK works"
