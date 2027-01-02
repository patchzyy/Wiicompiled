# file digests for the scripts that build the SDK.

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
