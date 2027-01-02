# file and folder digests for the scripts that build the SDK.

if command -v sha256sum >/dev/null 2>&1; then
    mkw_sha256_cmd=(sha256sum)
else
    mkw_sha256_cmd=(shasum -a 256)
fi

mkw_sha256() {
    # with a newline or backslash in a filename, sha256sum prefixes the digest with a backslash.
    if (( $# == 1 )); then
        "${mkw_sha256_cmd[@]}" < "$1"
    else
        "${mkw_sha256_cmd[@]}" "$@"
    fi | awk '{print $1}'
}

# sorted relative paths followed by their file digests.
mkw_fingerprint_tree() (
    set -o pipefail
    cd -- "$1" || exit 1
    shift
    local args=(. -name .git -prune -o) dir record digest
    for dir in "$@"; do args+=(-path "./$dir" -prune -o); done
    find "${args[@]}" -type f -print0 | LC_ALL=C sort -z |
        if [[ ${mkw_sha256_cmd[0]} == sha256sum ]]; then
            xargs -0 -r sha256sum -z -- | while IFS= read -r -d '' record; do
                # sha256sum -z emits the digest, two spaces, then the ./ path.
                printf '%s %s\n' "${record:68}" "${record:0:64}"
            done
        else
            while IFS= read -r -d '' record; do
                digest=$(mkw_sha256 < "$record") || exit 1
                printf '%s %s\n' "${record#./}" "$digest"
            done
        fi | mkw_sha256
)
