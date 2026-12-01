#!/usr/bin/env bash
# Exercise dependency packaging and interrupted app replacement.
set -euo pipefail

[[ $(uname -s) == Darwin ]] || { printf 'This test requires macOS.\n' >&2; exit 1; }
script_dir=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
temp_root=$(cd "${TMPDIR:-/tmp}" && pwd)
test_root=$(mktemp -d "$temp_root/wiicompiled-publish-test.XXXXXX")
[[ "$test_root" == "$temp_root"/wiicompiled-publish-test.* ]] || exit 1
trap 'rm -rf "$test_root"' EXIT

build_dir="$test_root/build with spaces"
output_dir="$test_root/output with spaces"
mkdir -p "$build_dir/A/b" "$build_dir/A/c" "$build_dir/wii_bootstrap" "$output_dir"
cat > "$test_root/c.c" <<'EOF'
int value_c(void) { return 7; }
EOF
cat > "$test_root/b.c" <<'EOF'
extern int value_c(void);
int value_b(void) { return 2 * value_c(); }
EOF
cat > "$test_root/a.c" <<'EOF'
extern int value_b(void);
int value_a(void) { return 1 + value_b(); }
EOF
cat > "$test_root/main.c" <<'EOF'
#include <stdio.h>
extern int value_a(void);
int main(void) { printf("%d\n", value_a()); return 0; }
EOF

clang -dynamiclib "$test_root/c.c" -o "$build_dir/A/c/libC.dylib" \
    -Wl,-headerpad_max_install_names -Wl,-install_name,@rpath/libC.dylib
clang -dynamiclib "$test_root/b.c" -o "$build_dir/A/b/libB.dylib" \
    -L "$build_dir/A/c" -lC \
    -Wl,-headerpad_max_install_names -Wl,-install_name,@rpath/libB.dylib
clang -dynamiclib "$test_root/a.c" -o "$build_dir/A/libA.dylib" \
    -L "$build_dir/A/b" -lB \
    -Wl,-headerpad_max_install_names -Wl,-install_name,@rpath/libA.dylib \
    -Wl,-rpath,@loader_path/b -Wl,-rpath,@loader_path/c
clang "$test_root/main.c" -o "$build_dir/WiiCompiled" \
    -L "$build_dir/A" -lA \
    -Wl,-headerpad_max_install_names -Wl,-rpath,@executable_path/A

# B has no rpaths: its C dependency must inherit A's loader-relative path.
[[ $("$build_dir/WiiCompiled") == 15 ]]
for asset in dsp_coef.bin initial_pipeline_cache.db cacert.pem; do
    : > "$build_dir/$asset"
done
printf 'previous\n' > "$build_dir/cacert.pem"
bash "$script_dir/publish-app.command" --build-dir "$build_dir" \
    --product WiiCompiled --output-dir "$output_dir" --architecture "$(uname -m)" > "$test_root/publish.log"
grep -Fx "MKWCBUILD:APP=$output_dir/WiiCompiled.app" "$test_root/publish.log"
for name in libA.dylib libB.dylib libC.dylib; do
    [[ -f "$output_dir/WiiCompiled.app/Contents/Frameworks/$name" ]]
done

# Intercept verification and the commit boundary without changing the publisher.
export REAL_CODESIGN
REAL_CODESIGN=$(command -v codesign)
mkdir "$test_root/tools"
cat > "$test_root/tools/codesign" <<'EOF'
#!/usr/bin/env bash
set -euo pipefail
if [[ "$1" == --verify ]]; then
    "$REAL_CODESIGN" "$@"
    case "${PUBLISH_TEST_MODE:-}" in
        verify-fail) exit 1 ;;
        verify-kill) kill -KILL "$PPID"; exit 1 ;;
        commit-*)
            app=${!#}
            helper="$(dirname "$app")/publish-rename"
            mv "$helper" "$helper.real"
            cat > "$helper" <<'COMMIT'
#!/usr/bin/env bash
set -euo pipefail
case "$PUBLISH_TEST_MODE" in
    commit-fail) exit 1 ;;
    commit-kill-before) kill -KILL "$PPID"; exit 1 ;;
esac
"$0.real" "$@"
kill -KILL "$PPID"
COMMIT
            chmod +x "$helper"
            ;;
    esac
else
    exec "$REAL_CODESIGN" "$@"
fi
EOF
chmod +x "$test_root/tools/codesign"
publish() {
    PATH="$test_root/tools:$PATH" PUBLISH_TEST_MODE="$1" \
        bash "$script_dir/publish-app.command" --build-dir "$build_dir" \
        --product WiiCompiled --output-dir "${2:-$output_dir}" --architecture "$(uname -m)"
}
assert_no_result() {
    if grep -q '^MKWCBUILD:APP=' "$test_root/publish.log"; then
        printf 'Failed publication reported an app path.\n' >&2
        exit 1
    fi
}
assert_app() {
    [[ $(cat "$output_dir/WiiCompiled.app/Contents/Resources/cacert.pem") == "$1" ]]
    [[ $("$output_dir/WiiCompiled.app/Contents/MacOS/WiiCompiled") == 15 ]]
    "$REAL_CODESIGN" --verify --deep --strict "$output_dir/WiiCompiled.app"
    [[ $(cat "$output_dir/local-build.json") == 'shared record sentinel' ]]
    [[ $(cat "$output_dir/RetroRewind.app/sentinel") == sibling ]]
}
printf 'shared record sentinel\n' > "$output_dir/local-build.json"
mkdir "$output_dir/RetroRewind.app"
printf 'sibling\n' > "$output_dir/RetroRewind.app/sentinel"
printf 'replacement\n' > "$build_dir/cacert.pem"
for mode in verify-fail verify-kill commit-fail commit-kill-before; do
    if publish "$mode" > "$test_root/publish.log" 2>&1; then
        printf 'Expected publication failure: %s\n' "$mode" >&2
        exit 1
    fi
    assert_no_result
    assert_app previous

    # A failed first publication must not expose a partial app either.
    if publish "$mode" "$test_root/empty output" > "$test_root/publish.log" 2>&1; then exit 1; fi
    [[ ! -e "$test_root/empty output/WiiCompiled.app" ]]
    assert_no_result
done

# Death after the syscall leaves the complete replacement at the final path.
if publish commit-kill-after > "$test_root/publish.log" 2>&1; then exit 1; fi
assert_no_result
assert_app replacement

stage="$output_dir/.WiiCompiled.publish/stage"
[[ -d "$stage" ]]
# A competing process must leave the current owner's stage intact.
(
    exec 7>>"$output_dir/.WiiCompiled.publish/lock"
    /usr/bin/perl -Mstrict -MFcntl=:flock -e 'open(my $lock, ">&=7") or die "open: $!"; flock($lock, LOCK_EX | LOCK_NB) or die "flock: $!";'
    touch "$stage/active"
    if publish normal 7>&- > "$test_root/publish.log" 2>&1; then exit 1; fi
    grep -Fq 'Another publisher' "$test_root/publish.log"
    [[ -f "$stage/active" ]]
)
printf 'retry\n' > "$build_dir/cacert.pem"
publish normal > "$test_root/publish.log"
grep -Fx "MKWCBUILD:APP=$output_dir/WiiCompiled.app" "$test_root/publish.log"
assert_app retry
[[ ! -e "$stage" ]]
publish normal "$test_root/empty output" > "$test_root/publish.log"
grep -Fx "MKWCBUILD:APP=$test_root/empty output/WiiCompiled.app" "$test_root/publish.log"
[[ ! -e "$test_root/empty output/.WiiCompiled.publish/stage" ]]
"$REAL_CODESIGN" --verify --deep --strict "$test_root/empty output/WiiCompiled.app"
[[ $(cat "$test_root/empty output/WiiCompiled.app/Contents/Resources/cacert.pem") == retry ]]

# Remove access to the original paths and relocate the app before executing.
mv "$build_dir" "$test_root/hidden build"
mkdir "$test_root/relocated app"
mv "$output_dir/WiiCompiled.app" "$test_root/relocated app/WiiCompiled.app"
[[ $("$test_root/relocated app/WiiCompiled.app/Contents/MacOS/WiiCompiled") == 15 ]]
printf 'publish-app dependency-chain and atomic replacement tests passed\n'
