#!/usr/bin/env bash
# the finished AppDir has to answer without a disc, a compiler or network access.
set -euo pipefail

launcher=$(cd "$(dirname "$0")" && pwd)
app=$(realpath "${1:-"$launcher/artifacts/appimage-build/AppDir"}")
scratch=$(mktemp -d)
trap 'rm -rf "$scratch"' EXIT
export XDG_DATA_HOME="$scratch/user data"
mkdir -p "$scratch/App Dir/usr/bin"
install -m 755 "$launcher/AppRun.sh" "$scratch/App Dir/AppRun"
ln -s "$app/usr/bin/wiicompiled-setup" "$scratch/App Dir/usr/bin/wiicompiled-setup"

# a version probe must succeed even if the files were only partly extracted
version=$("$app/AppRun" --version)
[[ -n "$version" && "$("$scratch/App Dir/AppRun" --version)" == "$version" && ! -e "$XDG_DATA_HOME" ]]

status=0
result=$("$scratch/App Dir/AppRun" install --progress-json 2>"$scratch/error") || status=$?
[[ $status == 1 && ! -e "$XDG_DATA_HOME" ]]
python3 -c 'import json, sys
event = json.load(sys.stdin)
assert event["type"] == "result" and event["success"] is False and "incomplete" in event["error"]' <<< "$result"

# every file of the sdk is there and its tools start
"$app/AppRun" verify-payload

"$app/AppRun" check-products --progress-json > "$scratch/products"
python3 -c 'import json, sys
products, result = map(json.loads, open(sys.argv[1], encoding="utf-8"))
assert products["type"] == "products" and products["setupVersion"] == sys.argv[2]
assert products["base"]["status"] == products["retroRewind"]["status"] == "absent"
assert result["type"] == "result" and result["success"] is True' "$scratch/products" "$version"
