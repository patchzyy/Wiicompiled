#!/usr/bin/env bash
set -euo pipefail

launcher=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
source "$launcher/build-cache.sh"
scratch=$(mktemp -d)
trap 'rm -rf "$scratch"' EXIT
cd "$scratch"
build="$scratch/native build"

cat > CMakeLists.txt <<'CMAKE'
cmake_minimum_required(VERSION 3.16)
project(pch_test LANGUAGES CXX)
add_library(shared STATIC shared.cpp)
target_precompile_headers(shared PRIVATE fixture.h)
add_executable(consumer main.cpp)
target_precompile_headers(consumer REUSE_FROM shared)
target_link_libraries(consumer PRIVATE shared)
CMAKE
echo '#define VALUE 1' > fixture.h
touch -d @1000000000 fixture.h
echo 'int value() { return VALUE; }' > shared.cpp
echo 'int value(); int main() { return value() != VALUE; }' > main.cpp
cmake -S . -B "$build" -G Ninja -DCMAKE_CXX_COMPILER=clang++
args=(--target consumer --parallel 2)
mkw_build_linux cmake "$build" "${args[@]}"

# a package update changes the header without making it newer than the pch.
echo '#define VALUE 2' > fixture.h
touch -d @1000000100 fixture.h
echo 'int value(); int main() { return value() != 2 || VALUE != 2; }' > main.cpp
mkw_build_linux cmake "$build" "${args[@]}" | tee build.log
grep -Fq 'has been modified since the precompiled header' build.log
"$build/consumer"

# unrelated failures leave the cache alone and keep the original exit status.
fail_build() { echo 'fatal error: missing file' >&2; return 23; }
status=0
mkw_build_linux fail_build "$build" > failure.log 2>&1 || status=$?
[[ "$status" == 23 && -f "$build/CMakeFiles/shared.dir/cmake_pch.hxx.pch" ]]
[[ $(<failure.log) == 'fatal error: missing file' ]]

# a persistent failure must stop after the second attempt.
fail_pch() {
    echo 'fatal error: file has been modified since the precompiled header' >&2
    return 17
}
mkw_build_linux fail_pch "$build" > repeated.log 2>&1 || status=$?
[[ "$status" == 17 && $(grep -c 'fatal error:' repeated.log) == 2 ]]
