#!/bin/bash
set -euo pipefail
here="$(dirname "$(readlink -f "$0")")"
# a partial appimage extraction can leave empty files. a version probe needs none of them.
if [[ $# -ne 1 || "$1" != --version ]]; then
    for file in usr/sdk/sdk.json usr/share/wiicompiled/releases.json; do
        [[ -s "$here/$file" ]] && continue
        message="WiiCompiled setup files are incomplete. Check free space in the temporary folder and download setup again."
        printf 'error: %s\n' "$message" >&2
        for arg in "$@"; do
            [[ "$arg" == --progress-json ]] || continue
            printf '{"type":"result","success":false,"error":"%s"}\n' "$message"
            break
        done
        exit 1
    done
fi
exec "$here/usr/bin/wiicompiled-setup" "$@"
