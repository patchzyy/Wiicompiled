#!/usr/bin/env bash
set -euo pipefail

launcher=$(cd "$(dirname "$0")" && pwd)
source "$launcher/build-cache.sh"
cmake_bin=cmake
translator() { dotnet "$launcher/../translator/src/Translator.Cli/bin/Release/net8.0/Translator.Cli.dll" "$@"; }

scratch=$(mktemp -d)
trap 'rm -rf "$scratch"' EXIT
pul="$scratch/"$'path\nwith\\escapes'"/Binaries/Code.pul"
mkdir -p "$(dirname "$pul")"
printf 'test' > "$pul"
[[ "$(mkw_sha256 "$pul")" == "$(mkw_sha256 < "$pul")" ]]

workspace="$scratch/work space"
directory="$workspace/projects/another game"
mkdir -p "$directory" "$workspace/Assets"
dd if=/dev/zero of="$workspace/Assets/main.dol" bs=256 count=1 2>/dev/null
touch "$directory/MAP.txt"
cat > "$directory/recomp.yml" <<YAML
game_id: TEST01
dol_sha256: $(mkw_sha256 "$workspace/Assets/main.dol")
YAML
mkw_resolve_project "$workspace"
[[ "$project" == "$directory/recomp.yml" && "$game_id" == TEST01 && "$region" == T ]]
[[ -z "$rel_sha" && -z "$mod_root" && -z "$payload_uri" ]]

printf 'rels:\n' >> "$directory/recomp.yml"
for name in first second; do
    printf '%s' "$name" > "$workspace/Assets/$name.rel"
    cat >> "$directory/recomp.yml" <<YAML
  - path: $name.rel
    sha256: $(mkw_sha256 "$workspace/Assets/$name.rel")
YAML
done
mkw_resolve_project "$workspace"
printf 'changed' > "$workspace/Assets/second.rel"
if mkw_resolve_project "$workspace" 2>/dev/null; then
    echo 'accepted a mismatched second REL' >&2
    exit 1
fi

mkw_resolve_project "$launcher/.." RMCP01
[[ "$project" == */projects/mkwii/recomp.yml && "$region" == P && -n "$rel_sha" ]]
[[ -n "$mod_root" && -n "$mod_out" && "$(mkw_retro_wfc_payload_file)" == binary/payload.RMCPD00.bin ]]
