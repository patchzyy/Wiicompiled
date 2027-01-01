# Sourced by prepare-portable-tools.sh and prepare-sdk-toolchain.sh. works with macos's bash 3.2.
source "$(dirname "${BASH_SOURCE[0]}")/build-cache.sh"

download_verified() {
    # $1 = destination path, $2 = URL, $3 = expected sha256
    local dest=$1 url=$2 expected=$3
    if [[ -f "$dest" ]] && [[ "$(mkw_sha256 "$dest")" == "$expected" ]]; then return; fi
    echo "$(basename "$0"): downloading $(basename "$dest")..."
    local tmp="$dest.partial"
    rm -f "$tmp"
    curl -fL --retry 3 --progress-bar -o "$tmp" "$url"
    local actual
    actual=$(mkw_sha256 "$tmp")
    if [[ "$actual" != "$expected" ]]; then
        echo "$(basename "$0"): $(basename "$dest") hash mismatch: expected $expected, got $actual" >&2
        rm -f "$tmp"
        exit 1
    fi
    mv "$tmp" "$dest"
}
