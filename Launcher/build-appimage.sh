#!/usr/bin/env bash
# Packages Launcher/WiiCompiled.Setup.Linux and a staged SDK (see package-sdk.sh) as one AppImage, so
# Wheel Wizard can download and run a single file. It needs nothing installed: the setup, the translator
# and the builder are self-contained, and the SDK brings its own compiler backend and linker.
# An AppImage is mounted read-only. Everything a build writes goes to the user's data folder.
set -euo pipefail

script_dir=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
workspace=$(cd "$script_dir/.." && pwd)
sdk_dir="$script_dir/artifacts/sdk/linux-x64"
output_dir="$script_dir/dist"
appimagetool=""

# A value-taking option must not swallow a missing, empty, or option-like value (issue #274).
require_value() {
    if [[ $# -lt 2 || -z "$2" ]]; then
        echo "build-appimage.sh: $1 requires a value" >&2
        exit 1
    fi
    if [[ "$2" == --* || "$2" == -h ]]; then
        echo "build-appimage.sh: $1 requires a value; \"$2\" looks like another option" >&2
        exit 1
    fi
}

while [[ $# -gt 0 ]]; do
    case "$1" in
        --sdk-dir) require_value "$@"; sdk_dir=$2; shift 2 ;;
        --output-dir) require_value "$@"; output_dir=$2; shift 2 ;;
        --appimagetool) require_value "$@"; appimagetool=$2; shift 2 ;;
        -h|--help)
            echo "Usage: build-appimage.sh [--sdk-dir DIR] [--output-dir DIR] [--appimagetool PATH]"
            exit 0
            ;;
        *) echo "build-appimage.sh: unknown argument: $1" >&2; exit 1 ;;
    esac
done

fail() { echo "build-appimage.sh: $1" >&2; exit 1; }
[[ "$(uname -sm)" == "Linux x86_64" ]] || fail "requires x86-64 Linux"
[[ -s "$sdk_dir/sdk.json" ]] || fail "no SDK in $sdk_dir; run package-sdk.sh linux-x64 first"

build="$script_dir/artifacts/appimage-build"
appdir="$build/AppDir"
rm -rf "$appdir" "$build/publish"
mkdir -p "$appdir/usr/bin" "$appdir/usr/share/wiicompiled"

echo "Publishing the installer..."
# it needs the openssl 4 fallback added in .net 10.0.15 on hosts such as fedora 45
dotnet publish "$script_dir/WiiCompiled.Setup.Linux" -c Release -r linux-x64 \
    -p:WiiCompiledAppImage=true -p:RuntimeFrameworkVersion=10.0.16 \
    --self-contained -p:PublishSingleFile=true -p:EnableCompressionInSingleFile=true \
    -o "$build/publish"
install -m 755 "$build/publish/WiiCompiled.Setup.Linux" "$appdir/usr/bin/wiicompiled-setup"

echo "Staging the SDK..."
cp -a "$sdk_dir" "$appdir/usr/sdk"
# only the files this setup was made for, without the paths of this machine
for name in mkwii mkwii-ntsc-j mkwii-ntsc-u; do
    "$sdk_dir/tools/translator" project-info --project "$workspace/projects/$name/recomp.yml" | tr -d '\n'
    echo
done | python3 -c 'import json, sys
releases = []
for line in sys.stdin:
    info = json.loads(line)
    (rel,) = info["rels"]
    if rel["path"].replace("\\", "/").rsplit("/", 1)[-1] != "StaticR.rel":
        sys.exit("Mario Kart Wii needs StaticR.rel")
    releases.append({"gameId": info["gameId"], "region": info["region"],
                     "dolSha256": info["dol"]["sha256"], "relSha256": rel["sha256"]})
json.dump(releases, sys.stdout, indent=2)' > "$appdir/usr/share/wiicompiled/releases.json"

echo "Writing AppRun, the desktop entry and the icon..."
install -m 755 "$script_dir/AppRun.sh" "$appdir/AppRun"
cat > "$appdir/wiicompiled-setup.desktop" <<'DESKTOP'
[Desktop Entry]
Type=Application
Name=WiiCompiled Setup
Comment=Translate, compile, and launch Mario Kart Wii natively on Linux
Exec=AppRun
Icon=wiicompiled-setup
Categories=Game;
Terminal=true
DESKTOP
cp "$sdk_dir/resources/WiiCompiled.png" "$appdir/wiicompiled-setup.png"
bash "$script_dir/Test-AppRun.sh" "$appdir"

if [[ -z "$appimagetool" ]]; then
    appimagetool="$script_dir/artifacts/appimagetool-x86_64"
    if [[ ! -x "$appimagetool" ]]; then
        echo "Downloading appimagetool..."
        curl -fsSL "https://github.com/AppImage/appimagetool/releases/download/continuous/appimagetool-x86_64.AppImage" \
            -o "$appimagetool.part"
        chmod +x "$appimagetool.part"
        mv "$appimagetool.part" "$appimagetool"
    fi
fi

mkdir -p "$output_dir"
output="$output_dir/WiiCompiled-Setup-x86_64.AppImage"
echo "Packaging..."
# AppRun is a script, so appimagetool can't tell the architecture from it.
ARCH=x86_64 "$appimagetool" "$appdir" "$output"
echo "Built: $output"
