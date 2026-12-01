#!/bin/bash
# Header of WiiCompiled-Setup-macos.run, the self-extracting setup that frontends such as Wheel Wizard
# download like the Linux AppImage. build-setup-pkg.command fills in the version and appends the
# Setup.app Resources as a gzipped tar after the marker line. The bundle is unpacked once per version
# into Application Support, then its wiicompiled-setup entry point runs from there.
set -euo pipefail
version='@VERSION@'
if [[ $# -eq 1 && $1 == --version ]]; then printf '%s\n' "$version"; exit 0; fi

# Keep this inode outside Setup and BuildWorkspace; never unlink it. Darwin's
# flock is shared by inherited descriptors and released when the last user exits.
mkdir -p "$HOME/Library/Application Support/WiiCompiled"
exec 9>>"$HOME/Library/Application Support/WiiCompiled/.setup.lock"
/usr/bin/perl -MFcntl=:flock -e '
    open(my $lock, ">&=9") or die "WiiCompiled setup: cannot open lock: $!\n";
    flock($lock, LOCK_EX | LOCK_NB) or do {
        print STDERR "WiiCompiled setup: another setup or game is running; try again when it exits.\n";
        if (@ARGV && $ARGV[0] eq "install" && grep { $_ eq "--progress-json" } @ARGV) {
            print qq({"type":"result","success":false,"error":"Another WiiCompiled setup or game is running. Close it and try again."}\n);
        }
        exit 75;
    };
' -- "$@"

# Earlier setup versions prune Setup without taking the lock. Keep their cache separate.
setup_root="$HOME/Library/Application Support/WiiCompiled/FrontendSetup"
bundle="$setup_root/$version"
mkdir -p "$setup_root"
# Reap interrupted extractions before allocating another staging directory.
for abandoned in "$setup_root"/.unpack.*; do
    [[ -e "$abandoned" || -L "$abandoned" ]] || continue
    rm -rf "$abandoned"
done
if [[ ! -x "$bundle/wiicompiled-setup" ]]; then
    staging=$(mktemp -d "$setup_root/.unpack.XXXXXX")
    trap 'rm -rf "$staging"' EXIT
    trap 'exit 129' HUP
    trap 'exit 130' INT
    trap 'exit 143' TERM
    payload_line=$(awk '/^__WIICOMPILED_PAYLOAD__$/ { print NR + 1; exit }' "$0")
    tail -n +"$payload_line" "$0" | /usr/bin/tar -xzf - -C "$staging" \
        || { printf 'WiiCompiled setup: could not unpack %s; the download may be incomplete\n' "$0" >&2; exit 1; }
    rm -rf "$bundle"
    mv "$staging" "$bundle"
    trap - EXIT HUP INT TERM
fi
# Only the current version is retained. The global lock also excludes standalone
# setup.command and stays open across exec, including while launch-* waits.
for cached in "$setup_root"/*; do
    [[ -e "$cached" || -L "$cached" ]] || continue
    [[ "$cached" != "$bundle" ]] || continue
    name=${cached##*/}
    if [[ "$name" =~ ^[0-9]+(\.[0-9]+){0,2}$ ]]; then
        rm -rf "$cached"
    fi
done
exec "$bundle/wiicompiled-setup" "$@"
__WIICOMPILED_PAYLOAD__
