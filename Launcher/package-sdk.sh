#!/usr/bin/env bash
# Makes WiiCompiled-SDK-<rid>.zip for Linux or macOS, which has everything WiiWizard needs to build
# games. Package-Sdk.ps1 makes the one for Windows. Run it on the platform the SDK is for, from a
# checkout with its submodules. Linux needs Ubuntu 24.04, macOS a newer bash than its own.
set -euo pipefail

fail() { echo "package-sdk.sh: error: $*" >&2; exit 1; }
usage="Usage: package-sdk.sh {linux-x64|linux-arm64|osx-arm64|osx-x64} [--version VERSION] [--output-dir DIR]"

script_dir=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
workspace=$(cd "$script_dir/.." && pwd)
rid=${1:-}
[[ $# -eq 0 ]] || shift
version=""
output_dir="$script_dir/dist"
while [[ $# -gt 0 ]]; do
    [[ $# -ge 2 && -n "$2" && "$2" != --* ]] || fail "$1 requires a value. $usage"
    case "$1" in
        --version) version=$2 ;;
        --output-dir) output_dir=$2 ;;
        *) fail "unknown argument: $1. $usage" ;;
    esac
    shift 2
done

case "$rid" in
    linux-x64) host=Linux-x86_64 arch=x86_64 cpu_profile=v3 ;;
    linux-arm64) host=Linux-aarch64 arch=aarch64 cpu_profile=armv8-a ;;
    osx-arm64) host=Darwin-arm64 arch=aarch64 cpu_profile=apple-m1 ;;
    osx-x64) host=Darwin-x86_64 arch=x86_64 cpu_profile=v2 ;;
    *) fail "$usage" ;;
esac
[[ "$(uname -s)-$(uname -m)" == "$host" ]] || fail "the $rid SDK has to be made on $host"
(( BASH_VERSINFO[0] >= 5 )) || fail "needs bash 5 or newer. Install it with brew install bash."

# the archives are compiled with this machine's headers, which also has those of x11 and wayland. a
# newer glibc or libstdc++ than the one in the sdk's sysroot could need functions that one does not have.
gcc_install_dir="/usr/lib/gcc/$arch-linux-gnu/13"
if [[ "$host" == Linux-* ]]; then
    [[ "$(getconf GNU_LIBC_VERSION)" == "glibc 2.39" && -f "$gcc_install_dir/libstdc++.a" ]] ||
        fail "the Linux SDKs have to be made on Ubuntu 24.04 with libstdc++-13-dev"
fi

stage="$script_dir/artifacts/sdk-$rid"
toolchain="$stage/Launcher/artifacts/toolchain"
native_prebuilt="$stage/Launcher/artifacts/native-prebuilt"
rm -rf "$stage"
mkdir -p "$stage/translator/cli" "$stage/Launcher/artifacts" "$output_dir"
output="$(cd "$output_dir" && pwd)/WiiCompiled-SDK-$rid.zip"

echo "Preparing the toolchain..."
"$BASH" "$script_dir/prepare-sdk-toolchain.sh" "$rid" "$toolchain" "$stage/licenses"

echo "Building the precompiled runtime and libraries..."
harvest="$script_dir/artifacts/native-prebuilt-sdk-$rid"
harvest_args=(--arch "$arch" --cpu-profile "$cpu_profile" --output-dir "$harvest" --stage-dir "build/sdk-$rid")
if [[ "$host" == Linux-* ]]; then
    harvest_args+=(--gcc-install-dir "$gcc_install_dir")
else
    harvest_args+=(--toolchain-dir "$toolchain")
fi
"$BASH" "$script_dir/Prepare-NativePrebuilt.sh" "${harvest_args[@]}"
cp -RL "$harvest" "$native_prebuilt"

echo "Publishing the translator..."
# the same options as the AppImage and Setup.pkg use
publish_args=(-p:WiiCompiledAppImage=true -p:RuntimeFrameworkVersion=10.0.16 -p:PublishReadyToRun=true)
[[ "$host" == Linux-* ]] || publish_args=(-p:DebugType=None)
published="$script_dir/artifacts/sdk-translator-$rid"
rm -rf "$published"
dotnet publish "$workspace/translator/src/Translator.Cli" -c Release -r "$rid" --self-contained \
    -p:PublishSingleFile=true "${publish_args[@]}" -o "$published"
cp "$published/Translator.Cli" "$stage/translator/cli/"
chmod +x "$stage/translator/cli/Translator.Cli"

echo "Copying the sources..."
copy_sources() {
    # $1 = git checkout, $2 = destination, rest = which files
    local checkout=$1 destination=$2
    shift 2
    mkdir -p "$destination"
    # without COPYFILE_DISABLE, tar on macos adds a file for everything with extended attributes
    git -C "$checkout" ls-files -z --cached --others --exclude-standard -- "$@" |
        COPYFILE_DISABLE=1 tar -C "$checkout" --null -T - -cf - | tar -C "$destination" -xf -
}
copy_sources "$workspace" "$stage" runtime ':(exclude)runtime/src/games' \
    translator/src/Translator.Core/NewGame/Signatures.jsonl
copy_sources "$workspace/aurora-main" "$stage/aurora-main" . ':(exclude).github'
"$toolchain/bin/cmake" -DACTION=stage -DOUTPUT_DIR="$stage/runtime/src/games" \
    -P "$workspace/runtime/cmake/GameFolders.cmake"
cp "$workspace/LICENSE" "$stage/licenses/WiiCompiled-LICENSE.txt"
cp "$workspace/THIRD-PARTY-NOTICES.md" "$stage/licenses/"
cp "$workspace/aurora-main/LICENSE" "$stage/licenses/Aurora-LICENSE.txt"

"$toolchain/bin/cmake" -DRID="$rid" -DTOOLCHAIN_DIR="$toolchain" -DNATIVE_PREBUILT_DIR="$native_prebuilt" \
    -DOUTPUT_DIR="$stage" ${version:+"-DSDK_VERSION=$version"} -P "$script_dir/SdkInfo.cmake"

echo "Packaging..."
# the commit's time makes changed files newer than those of the SDK before it
python3 - "$stage" "$output" "$(git -C "$workspace" log -1 --format=%ct)" <<'PY'
import hashlib, os, re, shutil, stat, sys, time, zipfile

stage, output, commit_time = sys.argv[1:]
date = time.gmtime(int(commit_time))[:6]
# WiiWizard refuses these names, and a game's files never belong in an SDK.
refused = re.compile(r"[\\:\x00-\x1f]|[. ](/|$)|\.(dol|rel|rso|rvz|iso|wbfs)$", re.IGNORECASE)
paths = []
for folder, folders, files in os.walk(stage):
    paths += [os.path.join(folder, name) for name in files]
    paths += [os.path.join(folder, name) for name in folders if os.path.islink(os.path.join(folder, name))]

names = set()
size = 0
if os.path.exists(output):
    os.remove(output)
with zipfile.ZipFile(output, "w") as archive:
    for path in sorted(paths):
        name = os.path.relpath(path, stage)
        mode = os.lstat(path).st_mode
        if not stat.S_ISREG(mode):
            sys.exit(f"an SDK cannot have links: {name}")
        if refused.search(name) or name.lower() in names:
            sys.exit(f"an SDK cannot have a file with this name: {name}")
        names.add(name.lower())
        size += os.path.getsize(path)
        # unpacking gives the files these permissions, so every program can start
        entry = zipfile.ZipInfo(name, date)
        entry.create_system = 3
        entry.external_attr = (stat.S_IFREG | (0o755 if mode & stat.S_IXUSR else 0o644)) << 16
        entry.compress_type = zipfile.ZIP_DEFLATED
        entry.file_size = os.path.getsize(path)
        with open(path, "rb") as source, archive.open(entry, "w") as target:
            shutil.copyfileobj(source, target, 1 << 20)

digest = hashlib.sha256()
with open(output, "rb") as file:
    while block := file.read(1 << 20):
        digest.update(block)
print(f"{output} sizeBytes={size} sha256={digest.hexdigest()}")
PY
