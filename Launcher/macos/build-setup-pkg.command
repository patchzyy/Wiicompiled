#!/usr/bin/env bash
# Maintainer release builder. It packages setup/source/tooling only -- never a
# translated executable, extracted DATA tree, disc image, or Retro Rewind data.
set -euo pipefail

fail() { printf 'build-setup-pkg.command: error: %s\n' "$*" >&2; exit 1; }
# Release payloads must not inherit Finder metadata, resource forks, or a
# downloaded-file quarantine bit from a maintainer's working volume.
copy_clean() { DITTONORSRC=1 ditto --norsrc --noqtn "$@"; }
usage() {
    cat <<'EOF'
Usage: build-setup-pkg.command --nodtool-arm64 PATH --nodtool-x86_64 PATH --translator-arm64 PATH --translator-x86_64 PATH --setup-arm64 PATH --setup-x86_64 PATH --cmake-root DIR --ninja-arm64 PATH --ninja-x86_64 PATH --output PKG [options]

Creates a game-code-free WiiCompiled Setup.pkg. The supplied tools must be
maintainer-verified, redistributable macOS artifacts for both arm64 and
x86_64. The setup package selects native tools for its host while the game is
compiled locally for that host architecture. CMake must be universal2. The
resulting pkg is unsigned unless
--installer-identity is supplied; releases should sign and notarize it with a
Developer ID Installer certificate.

  --workspace DIR             Repository root (default: script's grandparent)
  --version VERSION           Bundle/package version (default: project version, or 0.1.0)
  --installer-identity NAME   Developer ID Installer identity for productbuild
  --run-output FILE           Also write the same bundle as a self-extracting .run for frontends
EOF
}

script_dir=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
workspace=$(cd "$script_dir/../.." && pwd); nodtool_arm64=""; nodtool_x86_64=""; translator_arm64=""; translator_x86_64=""; setup_arm64=""; setup_x86_64=""; cmake_root=""; ninja_arm64=""; ninja_x86_64=""; output=""; version=0.1.0; identity=""; run_output=""
version_supplied=false
while (($#)); do
    case "$1" in
        --workspace) workspace=${2:-}; shift 2 ;;
        --nodtool-arm64) nodtool_arm64=${2:-}; shift 2 ;;
        --nodtool-x86_64) nodtool_x86_64=${2:-}; shift 2 ;;
        --translator-arm64) translator_arm64=${2:-}; shift 2 ;;
        --translator-x86_64) translator_x86_64=${2:-}; shift 2 ;;
        --setup-arm64) setup_arm64=${2:-}; shift 2 ;;
        --setup-x86_64) setup_x86_64=${2:-}; shift 2 ;;
        --cmake-root) cmake_root=${2:-}; shift 2 ;;
        --ninja-arm64) ninja_arm64=${2:-}; shift 2 ;;
        --ninja-x86_64) ninja_x86_64=${2:-}; shift 2 ;;
        --output) output=${2:-}; shift 2 ;;
        --version) version=${2:-}; version_supplied=true; shift 2 ;;
        --installer-identity) identity=${2:-}; shift 2 ;;
        --run-output) run_output=${2:-}; shift 2 ;;
        -h|--help) usage; exit 0 ;;
        *) fail "unknown option: $1" ;;
    esac
done
version=${version#v}
if [[ "$version_supplied" == false ]]; then
    local_csproj="$workspace/Launcher/Directory.Build.props"
    if [[ -f "$local_csproj" ]]; then
        detected=$(grep -m1 '<Version>' "$local_csproj" | sed -E 's/.*<Version>([^<]+)<\/Version>.*/\1/' || true)
        if [[ -n "$detected" ]]; then
            version="$detected"
        fi
    fi
fi
[[ "$version" =~ ^[0-9]+(\.[0-9]+){0,2}$ ]] || fail '--version must contain one to three period-separated integers'
IFS=. read -r version_major version_minor version_patch <<< "$version"
short_version="$version_major.${version_minor:-0}.${version_patch:-0}"
for tool in pkgbuild productbuild ditto codesign lipo; do command -v "$tool" >/dev/null || fail "required macOS tool unavailable: $tool"; done
for tool_path in "$nodtool_arm64" "$nodtool_x86_64" "$translator_arm64" "$translator_x86_64" "$setup_arm64" "$setup_x86_64" "$ninja_arm64" "$ninja_x86_64"; do [[ -x "$tool_path" ]] || fail 'each architecture-specific tool must name an executable'; done
[[ -x "$cmake_root/bin/cmake" ]] || fail '--cmake-root must contain bin/cmake'
require_arch() {
    local artifact=$1 arch=$2 label=$3
    lipo "$artifact" -verify_arch "$arch" >/dev/null 2>&1 || fail "$label must contain a $arch slice: $artifact"
}
require_arch "$nodtool_arm64" arm64 '--nodtool-arm64'; require_arch "$nodtool_x86_64" x86_64 '--nodtool-x86_64'
require_arch "$translator_arm64" arm64 '--translator-arm64'; require_arch "$translator_x86_64" x86_64 '--translator-x86_64'
require_arch "$setup_arm64" arm64 '--setup-arm64'; require_arch "$setup_x86_64" x86_64 '--setup-x86_64'
require_arch "$ninja_arm64" arm64 '--ninja-arm64'; require_arch "$ninja_x86_64" x86_64 '--ninja-x86_64'
lipo "$cmake_root/bin/cmake" -verify_arch arm64 x86_64 >/dev/null 2>&1 || fail '--cmake-root/bin/cmake must be universal2'

# Slice checks above prevent accidental cross-architecture packaging. Exercise
# each supplied executable as well: an incorrectly bundled runtime can have a
# valid Mach-O header but still fail before the setup app can use it. Apple
# Silicon maintainers validate Intel tools through Rosetta when it is present.
host_arch=$(uname -m)
run_for_arch() {
    local arch=$1 label=$2
    shift 2
    if [[ "$arch" == "$host_arch" ]]; then
        "$@" >/dev/null || fail "$label did not run successfully"
    elif [[ "$host_arch" == arm64 && "$arch" == x86_64 ]] && /usr/bin/arch -x86_64 /usr/bin/true >/dev/null 2>&1; then
        /usr/bin/arch -x86_64 "$@" >/dev/null || fail "$label did not run successfully under Rosetta"
    else
        # Intel hosts cannot execute arm64 binaries. The slice remains checked
        # above; CI or an Apple Silicon maintainer must execute that tool set.
        printf 'build-setup-pkg.command: warning: unable to execute %s on %s; architecture slice was verified, but run it in %s CI before release\n' \
            "$label" "$host_arch" "$arch" >&2
    fi
}
for arch in arm64 x86_64; do
    if [[ "$arch" == arm64 ]]; then
        nodtool=$nodtool_arm64; translator=$translator_arm64; setup=$setup_arm64; ninja=$ninja_arm64
    else
        nodtool=$nodtool_x86_64; translator=$translator_x86_64; setup=$setup_x86_64; ninja=$ninja_x86_64
    fi
    run_for_arch "$arch" "--nodtool-$arch" "$nodtool" --version
    run_for_arch "$arch" "--translator-$arch" "$translator" --help
    run_for_arch "$arch" "--setup-$arch" "$setup" --version
    run_for_arch "$arch" "--ninja-$arch" "$ninja" --version
done
run_for_arch "$host_arch" '--cmake-root/bin/cmake' "$cmake_root/bin/cmake" --version
workspace=$(cd "$workspace" && pwd); output=$(cd "$(dirname "$output")" && pwd)/$(basename "$output")
stage=$(mktemp -d "${TMPDIR:-/tmp}/wiicompiled-pkg.XXXXXX")
trap 'rm -rf "$stage"' EXIT
app="$stage/root/Applications/WiiCompiled Setup.app"
resources="$app/Contents/Resources"
mkdir -p "$app/Contents/MacOS" "$resources/tools"
cat > "$app/Contents/Info.plist" <<EOF
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0"><dict>
<key>CFBundleExecutable</key><string>WiiCompiledSetup</string>
<key>CFBundleIdentifier</key><string>org.wiicompiled.setup</string>
<key>CFBundleName</key><string>WiiCompiled Setup</string>
<key>CFBundlePackageType</key><string>APPL</string>
<key>CFBundleShortVersionString</key><string>$short_version</string>
<key>CFBundleVersion</key><string>$version</string>
<key>LSMinimumSystemVersion</key><string>12.0</string>
</dict></plist>
EOF
cat > "$app/Contents/MacOS/WiiCompiledSetup" <<'EOF'
#!/usr/bin/env bash
resources="$(cd "$(dirname "$0")/../Resources" && pwd)"

# Finder launches an app with no terminal attached. The setup work deliberately
# writes human-readable build progress to stdout, so run its .command entry
# point in Terminal instead of discarding that output behind an inert app icon.
exec /usr/bin/osascript - "$resources/setup.command" "$@" <<'APPLESCRIPT'
on run argv
    set commandLine to quoted form of (item 1 of argv)
    if (count of argv) > 1 then
        repeat with argumentIndex from 2 to (count of argv)
            set commandLine to commandLine & " " & quoted form of (item argumentIndex of argv)
        end repeat
    end if
    tell application "Terminal"
        activate
        do script commandLine
    end tell
end run
APPLESCRIPT
EOF
chmod +x "$app/Contents/MacOS/WiiCompiledSetup"
copy_clean "$script_dir/setup.command" "$resources/setup.command"; chmod +x "$resources/setup.command"
copy_clean "$script_dir/sync-workspace.command" "$resources/sync-workspace.command"; chmod +x "$resources/sync-workspace.command"
# Copy only the build inputs. This deliberately avoids a maintainer's ignored
# output directories, local disc extraction, and developer-only packaging.
mkdir -p "$resources/workspace/projects"
# No translator/ sources: setup.command and wiicompiled-setup both run the bundled Translator.Cli.
for source in aurora-main projects/mkwii projects/mkwii-ntsc-j projects/mkwii-ntsc-u runtime; do
    [[ -d "$workspace/$source" ]] || fail "required workspace directory is missing: $source"
    [[ "$source" != aurora-main || -f "$workspace/$source/CMakeLists.txt" ]] ||
        fail "aurora-main is empty; run git submodule update --init --recursive"
    copy_clean "$workspace/$source" "$resources/workspace/$source"
done
# other games' folders would only make a Mario Kart Wii installation look outdated.
"$cmake_root/bin/cmake" -DACTION=stage -DGAMES=RMC -DOUTPUT_DIR="$resources/workspace/runtime/src/games" \
    -P "$workspace/runtime/cmake/GameFolders.cmake" || fail 'the game folder could not be staged'
# Setup bundles contain materialized sources and must work without Git.
find "$resources/workspace" -name .git -prune -exec rm -rf {} +
# The translation identity (build-cache.sh) covers the runtime's native registrations through this
# index, so it is extracted from exactly the packaged runtime sources.
if [[ "$host_arch" == arm64 ]]; then host_translator=$translator_arm64; else host_translator=$translator_x86_64; fi
"$host_translator" emit-native-index --project "$resources/workspace/projects/mkwii/recomp.yml" \
    --native-source-dir "$resources/workspace/runtime/src" \
    --out "$resources/workspace/runtime/native-index.json" || fail 'the runtime native index could not be extracted'
[[ -f "$resources/workspace/runtime/native-index.json" ]] || fail 'the runtime native index was not written'
mkdir -p "$resources/workspace/Launcher/macos"
copy_clean "$workspace/Launcher/Directory.Build.props" "$resources/workspace/Launcher/Directory.Build.props"
copy_clean "$workspace/Launcher/local-build-macos.command" "$resources/workspace/Launcher/local-build-macos.command"
copy_clean "$workspace/Launcher/ProjectInfo.cmake" "$resources/workspace/Launcher/ProjectInfo.cmake"
copy_clean "$workspace/Launcher/build-cache.sh" "$resources/workspace/Launcher/build-cache.sh"
copy_clean "$workspace/Launcher/macos/extract-disc.command" "$resources/workspace/Launcher/macos/extract-disc.command"
copy_clean "$workspace/Launcher/macos/publish-app.command" "$resources/workspace/Launcher/macos/publish-app.command"
chmod +x "$resources/workspace/Launcher/local-build-macos.command" "$resources/workspace/Launcher/macos/"*.command
# setup.command uses this marker to update source inputs in an existing user
# workspace without replacing extracted game assets or Retro Rewind files.
printf '%s\n' "$version" > "$resources/workspace/.bundle-version"
# Content hashes and sizes of the packaged workspace (never mtimes), so sync-workspace.command only
# compares workspace files that may have changed. Written last, once the workspace is final.
# shellcheck source=../build-cache.sh
source "$script_dir/../build-cache.sh"
mkw_write_sync_manifest "$resources/workspace" || fail 'the workspace sync manifest could not be written'
mkdir -p "$resources/tools/cmake" "$resources/tools/arm64" "$resources/tools/x86_64"
copy_clean "$nodtool_arm64" "$resources/tools/arm64/nodtool"; chmod +x "$resources/tools/arm64/nodtool"
copy_clean "$nodtool_x86_64" "$resources/tools/x86_64/nodtool"; chmod +x "$resources/tools/x86_64/nodtool"
copy_clean "$translator_arm64" "$resources/tools/arm64/Translator.Cli"; chmod +x "$resources/tools/arm64/Translator.Cli"
copy_clean "$translator_x86_64" "$resources/tools/x86_64/Translator.Cli"; chmod +x "$resources/tools/x86_64/Translator.Cli"
copy_clean "$cmake_root" "$resources/tools/cmake"
# Only the command-line tools are used. Drop the cmake-gui app (its executable, Qt frameworks and
# plug-ins), the man pages and the HTML documentation. Every license stays: doc/cmake-*/LICENSE.rst,
# the doc/cmake-*/cm*/ third-party notices and share/cmake-*/Licenses are never touched.
rm -rf "$resources/tools/cmake/bin/cmake-gui" "$resources/tools/cmake/MacOS" \
    "$resources/tools/cmake/Frameworks" "$resources/tools/cmake/PlugIns" "$resources/tools/cmake/man"
for cmake_doc in "$resources/tools/cmake/doc"/cmake*; do
    [[ -d "$cmake_doc" ]] || continue
    for doc_entry in "$cmake_doc"/*; do
        [[ -e "$doc_entry" || -L "$doc_entry" ]] || continue
        case "${doc_entry##*/}" in
            LICENSE*|COPYING*|NOTICE*|Copyright*|cm*) ;;
            *) rm -rf "$doc_entry" ;;
        esac
    done
done
run_for_arch "$host_arch" 'the pruned bundled cmake' "$resources/tools/cmake/bin/cmake" --version
copy_clean "$ninja_arm64" "$resources/tools/arm64/ninja"; chmod +x "$resources/tools/arm64/ninja"
copy_clean "$ninja_x86_64" "$resources/tools/x86_64/ninja"; chmod +x "$resources/tools/x86_64/ninja"
copy_clean "$workspace/LICENSE" "$resources/LICENSE"
copy_clean "$workspace/THIRD-PARTY-NOTICES.md" "$resources/THIRD-PARTY-NOTICES.md"
codesign --force --deep --sign - "$app"
if [[ -n "$run_output" ]]; then
    # The same signed Resources plus the setup CLI and its wiicompiled-setup entry point, behind
    # setup-run-header.sh, so Wheel Wizard can download and run it without installing the pkg. Only
    # the .run carries the CLI; the pkg's own setup.command never uses it.
    run_output=$(cd "$(dirname "$run_output")" && pwd)/$(basename "$run_output")
    run_extra="$stage/run-extra"
    mkdir -p "$run_extra/tools/arm64" "$run_extra/tools/x86_64"
    copy_clean "$script_dir/wiicompiled-setup.command" "$run_extra/wiicompiled-setup"
    copy_clean "$setup_arm64" "$run_extra/tools/arm64/wiicompiled-setup"
    copy_clean "$setup_x86_64" "$run_extra/tools/x86_64/wiicompiled-setup"
    chmod +x "$run_extra/wiicompiled-setup" "$run_extra/tools/"*/wiicompiled-setup
    codesign --force --sign - "$run_extra/tools/"*/wiicompiled-setup
    sed "s/@VERSION@/$version/" "$script_dir/setup-run-header.sh" > "$stage/setup.run"
    COPYFILE_DISABLE=1 /usr/bin/tar -czf - -C "$resources" . -C "$run_extra" . >> "$stage/setup.run"
    chmod +x "$stage/setup.run"
    ditto "$stage/setup.run" "$run_output"
    printf 'Created self-extracting setup: %s\n' "$run_output"
fi
pkg="$stage/WiiCompiled-Setup-unsigned.pkg"
DITTONORSRC=1 COPYFILE_DISABLE=1 pkgbuild --root "$stage/root" --identifier org.wiicompiled.setup --version "$version" --install-location / "$pkg"
if [[ -n "$identity" ]]; then productbuild --sign "$identity" --package "$pkg" "$output"; else ditto "$pkg" "$output"; fi
printf 'Created game-code-free package: %s\n' "$output"
