#!/bin/bash
set -euo pipefail
HERE="$(dirname "$(readlink -f "$0")")"
# a version probe must not refresh the workspace or retarget a running build's links
if [[ $# -eq 1 && "$1" == --version ]]; then
    exec "$HERE/usr/bin/wiicompiled-setup" "$@"
fi

CACHE="${XDG_DATA_HOME:-$HOME/.local/share}/WiiCompiled/workspace"
mkdir -p "$CACHE"
if [ ! -f "$CACHE/.bundle-version" ] || \
   [ "$(cat "$HERE/workspace/.bundle-version")" != "$(cat "$CACHE/.bundle-version")" ]; then
    # a partial appimage extraction can leave an empty but readable helper
    if [[ ! -s "$HERE/workspace/.bundle-version" ]] ||
       ! source "$HERE/workspace/Launcher/build-cache.sh" || ! declare -F mkw_sync_tree >/dev/null; then
        message="WiiCompiled setup files are incomplete. Check free space in the temporary folder and download setup again."
        printf 'error: %s\n' "$message" >&2
        for arg in "$@"; do
            if [[ "$arg" == --progress-json ]]; then
                printf '{"type":"result","success":false,"error":"%s"}\n' "$message"
                break
            fi
        done
        exit 1
    fi
    mkw_sync_tree "$HERE/workspace" "$CACHE" runtime aurora-main projects Launcher >&2
    cp "$HERE/workspace/.bundle-version" "$CACHE/.bundle-version"
fi
# stable paths keep ninja from rebuilding when the appimage mount changes
[ -L "$CACHE/toolchain" ] || rm -rf "$CACHE/toolchain"
[ -L "$CACHE/native-prebuilt" ] || rm -rf "$CACHE/native-prebuilt"
ln -sfn "$HERE/usr/toolchain" "$CACHE/toolchain"
ln -sfn "$HERE/native-prebuilt" "$CACHE/native-prebuilt"
exec "$HERE/usr/bin/wiicompiled-setup" --workspace "$CACHE" \
    --translator-bin "$HERE/usr/bin/translator-cli" \
    --disc-tool-bin "$HERE/usr/bin/nodtool" \
    --cc "$CACHE/toolchain/bin/clang" \
    --cxx "$CACHE/toolchain/bin/clang++" \
    --fuse-ld lld \
    --cmake "$CACHE/toolchain/bin/cmake" \
    --ninja "$CACHE/toolchain/bin/ninja" \
    --native-prebuilt-dir "$CACHE/native-prebuilt" "$@"
