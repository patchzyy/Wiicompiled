#!/usr/bin/env bash
# Copies the packaged build workspace into a writable per-user location, or refreshes its source
# inputs before building. Shared by setup.command (Setup.pkg) and the
# wiicompiled-setup entry point (WiiCompiled-Setup-macos.run).
set -euo pipefail

[[ $# -eq 2 ]] || { printf 'Usage: sync-workspace.command PACKAGED-WORKSPACE USER-WORKSPACE\n' >&2; exit 1; }
workspace_source=$1; workspace=$2

printf 'Preparing the local build workspace...\n'
# shellcheck source=../build-cache.sh
source "$workspace_source/Launcher/build-cache.sh"

if [[ ! -d "$workspace" ]]; then
    /usr/bin/ditto "$workspace_source" "$workspace"
    mkw_sync_record_state "$workspace_source" "$workspace" aurora-main projects runtime Launcher || true
else
    # A repair must restore missing packaged inputs even when the version has not changed.
    # Assets, the user's Retro Rewind package and native build caches live outside these trees.
    mkw_sync_tree "$workspace_source" "$workspace" aurora-main projects runtime Launcher
    if [[ ! -f "$workspace/.bundle-version" || "$(<"$workspace_source/.bundle-version")" != "$(<"$workspace/.bundle-version")" ]]; then
        rm -rf "$workspace/translator"
        /usr/bin/ditto "$workspace_source/.bundle-version" "$workspace/.bundle-version"
    fi
fi
