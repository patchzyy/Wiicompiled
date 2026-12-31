#!/usr/bin/env bash
set -euo pipefail

launcher=$(cd "$(dirname "$0")" && pwd)
setup=${1:-"$launcher/artifacts/appimage-build/AppDir/usr/bin/wiicompiled-setup"}
scratch=$(mktemp -d)
trap 'rm -rf "$scratch"' EXIT
app="$scratch/App Dir"
export XDG_DATA_HOME="$scratch/user data"
cache="$XDG_DATA_HOME/WiiCompiled/workspace"
mkdir -p "$app/usr/bin" "$app/workspace/Launcher"
install -m 755 "$launcher/AppRun.sh" "$app/AppRun"
ln -s "$(realpath "$setup")" "$app/usr/bin/wiicompiled-setup"
printf 'test\n' > "$app/workspace/.bundle-version"
: > "$app/workspace/Launcher/build-cache.sh"

# a version probe must succeed even if the workspace was only partly extracted
version=$("$setup" --version)
[[ -n "$version" && "$("$app/AppRun" --version)" == "$version" && ! -e "$cache" ]]

status=0
result=$("$app/AppRun" install --progress-json 2>"$scratch/error") || status=$?
[[ $status == 1 && ! -e "$cache/.bundle-version" ]]
python3 -c 'import json,sys
event = json.load(sys.stdin)
assert event["type"] == "result" and event["success"] is False and "incomplete" in event["error"]' <<< "$result"

# self-test exercises the packaged runtime's hashing without a disc or network access
cp "$launcher/build-cache.sh" "$app/workspace/Launcher/"
"$app/AppRun" self-test
[[ -f "$cache/.bundle-version" && -L "$cache/toolchain" && -L "$cache/native-prebuilt" ]]
