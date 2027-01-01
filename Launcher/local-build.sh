#!/usr/bin/env bash
# Linux build automation: translate -> emit build shards -> configure -> compile -> publish.
#
# This is the native-Linux counterpart to Launcher/LocalBuild.ps1. It is a from-scratch parallel
# implementation, not a port of NativeBuildFlags.ps1: that file's canonical flags exist only for
# the Windows/mingw toolchain's offline pinned dependencies, which this script does not use.
# Without --native-prebuilt-dir, aurora is built from source, letting its own CMake auto-detect
# Vulkan + vendor SDL3/Dawn via FetchContent - the same configuration already verified working by
# hand. With it, aurora is not compiled at all - see Launcher/Prepare-NativePrebuilt.sh, which
# harvests exactly that package (the Linux counterpart to Prepare-NativePrebuilt.ps1).
set -euo pipefail

# ---------------------------------------------------------------------------
# Helpers
# ---------------------------------------------------------------------------

log_step() {
    # $1 = machine-readable step id, $2 = human sentence. Mirrors LocalBuild.ps1's
    # Write-MkwBuildStep: the id is a stable marker a future installer could parse from the log,
    # the sentence is for the human reading the terminal.
    printf 'MKWCBUILD:STEP:%s %s\n' "$1" "$2"
}

fail() {
    echo "local-build.sh: error: $*" >&2
    exit 1
}

assert_file() {
    [[ -f "$1" ]] || fail "$2 is missing: $1"
}

assert_dir() {
    [[ -d "$1" ]] || fail "$2 is missing: $1"
}

require_command() {
    command -v "$1" >/dev/null 2>&1 || fail "required tool '$1' was not found on PATH (override with --$2)"
}

sha256_of() {
    mkw_sha256 "$1"
}

# ---------------------------------------------------------------------------
# Argument parsing
# ---------------------------------------------------------------------------

script_dir=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
# shellcheck source=build-cache.sh
source "$script_dir/build-cache.sh"
workspace=$(cd "$script_dir/.." && pwd)
profile=base
output_dir=""
base_output_dir=""
retro_rewind_package_dir=""
retro_wfc_offline_dir=""
skip_retro_wfc_payload=0
force_clean_build=0
parallel_override=0
cc_override=""
cxx_override=""
cmake_override=""
ninja_override=""
dotnet_override=""
translator_dll_override=""
translator_bin_override=""
fuse_ld_override=""
native_prebuilt_dir=""
sysroot=""
setup_version=""
x86_cpu_profile=auto

usage() {
    cat <<'EOF'
Usage: local-build.sh --output-dir DIR [options]

  --workspace DIR                 Repository root (default: this script's parent directory)
  --profile {base|retro-rewind|both}   Build profile (default: base)
  --output-dir DIR                Where the built product is published (required)
  --base-output-dir DIR           Second output directory; required with --profile both
  --retro-rewind-package-dir DIR  Retro Rewind source tree (default: PulsarPacks/completed/RetroRewind/RetroRewind6)
  --retro-wfc-offline-dir DIR     Offline Retro-WFC payload directory
  --skip-retro-wfc-payload        Build Retro Rewind without a Retro-WFC payload
  --force-clean-build             Discard every translation/build cache first
  --parallel N                    Pin translator threads, translated-shard job pool, and Ninja parallelism to N
  --cc PATH / --cxx PATH          C/C++ compiler (default: cc/c++ on PATH)
  --fuse-ld NAME_OR_PATH          Linker passed to clang as -fuse-ld=NAME_OR_PATH (default: clang's own default linker)
  --cmake PATH / --ninja PATH     Build tools (default: on PATH)
  --dotnet PATH                   dotnet executable (default: on PATH)
  --translator-dll PATH           Pre-built Translator.Cli.dll (skips building the translator; still needs --dotnet to run it)
  --translator-bin PATH           Self-contained Translator.Cli executable (skips building AND needs no dotnet at all)
  --native-prebuilt-dir DIR       Precompiled aurora/third-party package (see Prepare-NativePrebuilt.sh);
                                   skips compiling aurora-main from source entirely
  --sysroot PATH                   Passed to CMake as -DCMAKE_SYSROOT: where the compiler resolves
                                   standard headers/startup files
  --setup-version VERSION          Version recorded in the runtime log (default: <Version> in
                                   Launcher/Directory.Build.props when present)
  --x86-cpu-profile {auto|v2|v3}   x86-64 instruction set to build for (default: auto, v3 when
                                   this machine supports it)
EOF
}

# Same guard as Prepare-NativePrebuilt.sh: a value-taking option must not swallow a missing,
# empty, or option-like value (issue #274).
require_value() {
    if [[ $# -lt 2 || -z "$2" ]]; then
        fail "$1 requires a value"
    fi
    if [[ "$2" == --* || "$2" == -h ]]; then
        fail "$1 requires a value; \"$2\" looks like another option"
    fi
}

while [[ $# -gt 0 ]]; do
    case "$1" in
        --workspace) require_value "$@"; workspace=$(cd "$2" && pwd); shift 2 ;;
        --profile) require_value "$@"; profile=$2; shift 2 ;;
        --output-dir) require_value "$@"; output_dir=$2; shift 2 ;;
        --base-output-dir) require_value "$@"; base_output_dir=$2; shift 2 ;;
        --retro-rewind-package-dir) require_value "$@"; retro_rewind_package_dir=$2; shift 2 ;;
        --retro-wfc-offline-dir) require_value "$@"; retro_wfc_offline_dir=$2; shift 2 ;;
        --skip-retro-wfc-payload) skip_retro_wfc_payload=1; shift ;;
        --force-clean-build) force_clean_build=1; shift ;;
        --parallel) require_value "$@"; parallel_override=$2; shift 2 ;;
        --cc) require_value "$@"; cc_override=$2; shift 2 ;;
        --cxx) require_value "$@"; cxx_override=$2; shift 2 ;;
        --fuse-ld) require_value "$@"; fuse_ld_override=$2; shift 2 ;;
        --cmake) require_value "$@"; cmake_override=$2; shift 2 ;;
        --ninja) require_value "$@"; ninja_override=$2; shift 2 ;;
        --dotnet) require_value "$@"; dotnet_override=$2; shift 2 ;;
        --translator-dll) require_value "$@"; translator_dll_override=$2; shift 2 ;;
        --translator-bin) require_value "$@"; translator_bin_override=$2; shift 2 ;;
        --native-prebuilt-dir) require_value "$@"; native_prebuilt_dir=$2; shift 2 ;;
        --sysroot) require_value "$@"; sysroot=$2; shift 2 ;;
        --setup-version) require_value "$@"; setup_version=$2; shift 2 ;;
        --x86-cpu-profile) require_value "$@"; x86_cpu_profile=$2; shift 2 ;;
        -h|--help) usage; exit 0 ;;
        *) fail "unknown argument: $1" ;;
    esac
done

if [[ -z "$setup_version" && -f "$workspace/Launcher/Directory.Build.props" ]]; then
    setup_version=$(sed -nE 's/.*<Version>([^<]+)<\/Version>.*/\1/p' "$workspace/Launcher/Directory.Build.props" | head -n 1)
fi
[[ "$setup_version" =~ ^[0-9A-Za-z.+-]*$ ]] || fail "--setup-version contains unsupported characters"

[[ -n "$output_dir" ]] || { usage; fail "--output-dir is required"; }
case "$profile" in
    base|retro-rewind|both) ;;
    *) fail "--profile must be base, retro-rewind, or both" ;;
esac
case "$x86_cpu_profile" in
    auto|v2|v3) ;;
    *) fail "--x86-cpu-profile must be auto, v2, or v3" ;;
esac

builds_retro=0
[[ "$profile" == "retro-rewind" || "$profile" == "both" ]] && builds_retro=1
has_offline_retro_wfc=0
[[ -n "$retro_wfc_offline_dir" ]] && has_offline_retro_wfc=1

if [[ "$builds_retro" -eq 0 ]]; then
    if [[ "$has_offline_retro_wfc" -eq 1 || "$skip_retro_wfc_payload" -eq 1 ]]; then
        fail "Retro-WFC payload options are valid only for a Retro Rewind build."
    fi
    if [[ -n "$retro_rewind_package_dir" ]]; then
        fail "--retro-rewind-package-dir is valid only for a Retro Rewind build."
    fi
else
    if [[ "$has_offline_retro_wfc" -eq "$skip_retro_wfc_payload" ]]; then
        fail "Choose exactly one Retro-WFC mode: --retro-wfc-offline-dir or --skip-retro-wfc-payload."
    fi
fi
if [[ "$profile" == "both" && -z "$base_output_dir" ]]; then
    fail "--base-output-dir is required with --profile both; --output-dir receives the Retro Rewind product."
fi
if [[ "$profile" != "both" && -n "$base_output_dir" ]]; then
    fail "--base-output-dir is valid only with --profile both."
fi

# ---------------------------------------------------------------------------
# Tool resolution and prerequisite checks
# ---------------------------------------------------------------------------

dotnet_bin=${dotnet_override:-dotnet}
cmake_bin=${cmake_override:-cmake}
ninja_bin=${ninja_override:-ninja}
cc_bin=${cc_override:-clang}
cxx_bin=${cxx_override:-clang++}

# A self-contained --translator-bin needs no dotnet at all (it bundles its own runtime); dotnet is
# only required when the translator has to be built from source or run as a plain .dll.
if [[ -z "$translator_bin_override" ]]; then
    require_command "$dotnet_bin" dotnet
fi
require_command "$cmake_bin" cmake
require_command "$ninja_bin" ninja
require_command "$cc_bin" cc
require_command "$cxx_bin" cxx

if [[ -n "$native_prebuilt_dir" ]]; then
    assert_file "$native_prebuilt_dir/native_prebuilt.cmake" "Native prebuilt package"
    assert_file "$native_prebuilt_dir/provenance.json" "Native prebuilt provenance"
    native_prebuilt_dir=$(cd "$native_prebuilt_dir" && pwd)
    assert_file "$workspace/aurora-main/CMakeLists.txt" "Aurora source tree"
    aurora_fingerprint=$(mkw_fingerprint_tree "$workspace/aurora-main" extern build)
    "$cmake_bin" "-DAURORA_FINGERPRINT=$aurora_fingerprint" "-DPROVENANCE_FILE=$native_prebuilt_dir/provenance.json" \
        -P "$script_dir/../runtime/cmake/AuroraFingerprint.cmake"
fi

host_supports_x86_64_v3() {
    local macros macro
    macros=$("$cc_bin" -march=native -dM -E -x c /dev/null 2>/dev/null) || return 1
    for macro in __AVX__ __AVX2__ __BMI__ __BMI2__ __F16C__ __FMA__ __LZCNT__ __MOVBE__; do
        grep -q "^#define $macro " <<<"$macros" || return 1
    done
}

if [[ "$x86_cpu_profile" == "auto" ]]; then
    x86_cpu_profile=v3
    if [[ "$(uname -m)" == "x86_64" ]] && ! host_supports_x86_64_v3; then
        x86_cpu_profile=v2
        echo "MKWCBUILD: This CPU does not support x86-64-v3; building for x86-64-v2"
    fi
fi

assets=$workspace/Assets
generated=$workspace/generated
functions=$generated/functions
base_metadata=$generated/base_translation_output.json
base_manifest_dir=$workspace/build/base
base_manifest=$base_manifest_dir/mkwii_base_manifest.json
shards=$generated/build_shards
build=$workspace/native-build
translation_provenance=$generated/translation-provenance.json
# Per-step skip records (translator --provenance-file); same layout as LocalBuild.ps1. They live
# under generated/, so --force-clean-build discards them with everything else.
step_provenance_dir=$generated/step-provenance
toolchain_provenance=$build/toolchain-provenance.json
retro_root=${retro_rewind_package_dir:-$workspace/PulsarPacks/completed/RetroRewind/RetroRewind6}

assert_file "$assets/main.dol" "Extracted main.dol (see translator/README.md - owning the game is required)"
assert_file "$assets/StaticR.rel" "Extracted StaticR.rel (see translator/README.md - owning the game is required)"
# The translation project is the one pinned to the extracted main.dol, which decides the region.
project=$(mkw_resolve_project "$workspace" "$assets") || fail "the extracted game cannot be translated"
region=$(mkw_project_pin "$project" region)
[[ -n "$region" ]] || fail "Could not find the region of $project"

# The AppImage bundles Clang, but Linux startup objects and the C/C++ link runtimes
# still come from the host. Check them before the expensive translation so a missing
# development package produces a useful error instead of CMake's generic exit 1.
link_probe_dir=$(mktemp -d)
link_probe_flags=()
[[ -z "$sysroot" ]] || link_probe_flags+=(--sysroot="$sysroot")
[[ -z "$fuse_ld_override" ]] || link_probe_flags+=(-fuse-ld="$fuse_ld_override")
printf 'int main(void) { return 0; }\n' > "$link_probe_dir/probe.c"
cat > "$link_probe_dir/probe.cpp" <<'EOF'
#include <vector>
int main() { std::vector<int> values{1}; return values.front() - 1; }
EOF
if ! "$cc_bin" "${link_probe_flags[@]}" "$link_probe_dir/probe.c" -o "$link_probe_dir/probe-c" > "$link_probe_dir/error" 2>&1; then
    cat "$link_probe_dir/error" >&2
    rm -rf "$link_probe_dir"
    fail "The C compiler cannot link a test program. Linux needs C development files (glibc startup objects and a compiler runtime) in addition to bundled Clang. Install your distribution's development packages, or on SteamOS run WiiCompiled through the Wheel Wizard Flatpak."
fi
# Immutable distros such as Bazzite ship the libstdc++ runtime without its headers, so the bundled
# toolchain carries a header set to fall back to (see prepare-portable-tools.sh).
stdcxx_compile_flags=()
stdcxx_link_flags=()
if ! "$cxx_bin" "${link_probe_flags[@]}" "$link_probe_dir/probe.cpp" -o "$link_probe_dir/probe-cxx" > "$link_probe_dir/error" 2>&1; then
    bundled_stdcxx=""
    [[ "$cxx_bin" != */* ]] || bundled_stdcxx=$(dirname "$(dirname "$cxx_bin")")/libstdc++
    if [[ -n "$bundled_stdcxx" && -f "$bundled_stdcxx/lib/libstdc++.so" ]]; then
        stdcxx_compile_flags=(-stdlib++-isystem "$bundled_stdcxx/include/c++" -stdlib++-isystem "$bundled_stdcxx/include/target")
        stdcxx_link_flags=(-L"$bundled_stdcxx/lib")
    fi
    if [[ ${#stdcxx_compile_flags[@]} -eq 0 ]] || ! "$cxx_bin" "${link_probe_flags[@]}" "${stdcxx_compile_flags[@]}" \
            "${stdcxx_link_flags[@]}" "$link_probe_dir/probe.cpp" -o "$link_probe_dir/probe-cxx" >> "$link_probe_dir/error" 2>&1; then
        cat "$link_probe_dir/error" >&2
        rm -rf "$link_probe_dir"
        fail "The C++ compiler cannot link a test program. Install your distribution's C++ development packages, or on SteamOS run WiiCompiled through the Wheel Wizard Flatpak."
    fi
    echo "MKWCBUILD: This system has no C++ development headers; using the bundled libstdc++ headers"
fi
rm -rf "$link_probe_dir"

# Literal line matching against the manifest's fixed shape, not a YAML dependency - the same
# approach NativeBuildFlags.ps1's Get-MkwProjectPins uses on Windows, kept here only for the one
# field this script actually needs from the manifest.
entry_point=$(awk '
    /^translation:/ { in_translation = 1 }
    in_translation && /^[[:space:]]*-[[:space:]]*0[xX][0-9a-fA-F]+[[:space:]]*$/ {
        gsub(/^[[:space:]]*-[[:space:]]*/, ""); gsub(/[[:space:]]*$/, ""); print; exit
    }
' "$project")
[[ -n "$entry_point" ]] || fail "Could not find a translation entry point in $project"

translator_bin=$translator_bin_override
translator_dll=$translator_dll_override
if [[ -n "$translator_bin" ]]; then
    assert_file "$translator_bin" "Translator.Cli executable"
    translator() { "$translator_bin" "$@"; }
else
    if [[ -z "$translator_dll" ]]; then
        translator_dll=$workspace/translator/src/Translator.Cli/bin/Release/net8.0/Translator.Cli.dll
        log_step build-translator "Building the translator"
        "$dotnet_bin" build "$workspace/translator/src/Translator.Cli/Translator.Cli.csproj" -c Release
    fi
    assert_file "$translator_dll" "Translator.Cli.dll"
    translator() { "$dotnet_bin" "$translator_dll" "$@"; }
fi

# ---------------------------------------------------------------------------
# Parallelism: three independent knobs, same reasoning as LocalBuild.ps1 -
# translator_threads (translation's own worker threads), translated_jobs (the real RAM guard,
# capping concurrent compiles of memory-hungry translated TUs via Ninja's MKW_TRANSLATED_COMPILE_JOBS
# pool), global_jobs (Ninja's overall parallelism). --parallel pins all three.
# ---------------------------------------------------------------------------

cpu_count=$(nproc)
mem_gib=$(( $(awk '/^MemTotal:/{print $2}' /proc/meminfo) / 1024 / 1024 ))
(( mem_gib < 1 )) && mem_gib=1

if (( parallel_override > 0 )); then
    translator_threads=$parallel_override
    translated_jobs=$parallel_override
    global_jobs=$parallel_override
else
    translator_threads=$(( cpu_count < 16 ? cpu_count : 16 ))
    (( translator_threads < 1 )) && translator_threads=1
    mem_based_cap=$(( mem_gib / 2 ))
    (( mem_based_cap < 1 )) && mem_based_cap=1
    translated_jobs=$(( cpu_count < mem_based_cap ? cpu_count : mem_based_cap ))
    (( translated_jobs < 1 )) && translated_jobs=1
    global_jobs=$(( translated_jobs > cpu_count ? translated_jobs : cpu_count ))
fi

# ---------------------------------------------------------------------------
# Translation cache: this script is the only owner of the reuse decision. The identity (see
# build-cache.sh) covers the game inputs, project, native registrations, translator and this script,
# matching the Windows installer's translation identity.
# ---------------------------------------------------------------------------

if (( force_clean_build )); then
    log_step force-clean "A clean build was requested; discarding every translation and build cache"
    rm -rf "$generated" "$base_manifest_dir" "$build"
fi

translator_identity_input=${translator_bin:-$(dirname "$translator_dll")}
translation_fingerprint=$(mkw_translation_identity "$workspace" "$translator_identity_input" "$script_dir/local-build.sh")
reuse_base=0
if [[ "$(mkw_read_identity "$translation_provenance" TranslationFingerprint)" == "$translation_fingerprint" \
      && -f "$base_metadata" && -f "$base_manifest" ]]; then
    reuse_base=1
fi

if (( builds_retro )); then
    # The translator discovers the mod through the project file's workspace-relative profile
    # paths, and both the base and mod leg block leaf inlining at every address the profile
    # patches - so the selected Code.pul must sit at the profile's mod_root before either leg runs.
    source_pul=$retro_root/Binaries/Code.pul
    assert_file "$source_pul" "Retro Rewind Code.pul"
    staged_binaries=$workspace/PulsarPacks/completed/RetroRewind/RetroRewind6/Binaries
    mkdir -p "$staged_binaries"
    staged_pul=$staged_binaries/Code.pul
    if [[ "$(cd "$(dirname "$source_pul")" && pwd)/$(basename "$source_pul")" != "$(cd "$(dirname "$staged_pul")" && pwd)/$(basename "$staged_pul")" ]]; then
        cp -f "$source_pul" "$staged_pul"
    fi
fi

# The payload patches base functions too, so every step that weighs the mod's patches gets it.
retro_wfc_args=()
if (( builds_retro )) && (( ! skip_retro_wfc_payload )); then
    payload_file=$(mkw_retro_wfc_payload_file "$project") || fail "$project pins no Retro-WFC payload"
    offline_payload=$retro_wfc_offline_dir/$payload_file
    assert_file "$offline_payload" "Offline Retro-WFC shared payload"
    retro_wfc_args=(--retro-wfc-payload "$offline_payload")
fi

if (( reuse_base )) && (( builds_retro )); then
    # A base tree that never saw this Code.pul and payload would silently bake vanilla code into the
    # modded product - check-base-mod-awareness fails closed (anything but exit 0 forces a retranslation).
    retro_code_pul=$retro_root/Binaries/Code.pul
    assert_file "$retro_code_pul" "Retro Rewind Code.pul"
    if ! translator check-base-mod-awareness --project "$project" --profile retro-rewind \
        --translation-output-metadata "$base_metadata" --code-pul "$retro_code_pul" ${retro_wfc_args[@]+"${retro_wfc_args[@]}"}; then
        log_step retranslate-base "The base translation is stale; retranslating the base game for the new mod patches"
        reuse_base=0
    fi
fi

# A fresh base-only translation writes the build shards in the same process, from the sources it
# just emitted. Reused bases and Retro Rewind builds (whose shards also need translate-mod's
# output) keep the separate emit-build-shards step below.
fuse_build_shards=0
if (( ! reuse_base )) && (( ! builds_retro )); then
    fuse_build_shards=1
fi

if (( reuse_base )); then
    log_step reuse-base-translation "Reusing the completed base translation"
else
    rm -f "$translation_provenance" "$step_provenance_dir/emit-build-shards.json"
    mkdir -p "$generated" "$base_manifest_dir"

    translate_args=(translate-recursive "$entry_point" --project "$project"
        --outdir "$functions" --output-metadata "$base_metadata"
        --production-source-bundle "$generated/base_translation_sources.bin"
        --no-function-files --prune-stale --threads "$translator_threads" ${retro_wfc_args[@]+"${retro_wfc_args[@]}"})
    if (( fuse_build_shards )); then
        translate_args+=(--emit-build-shards "$shards" --native-source-dir "$workspace/runtime/src")
    fi
    log_step translate-base "Translating the user-owned base game"
    translator "${translate_args[@]}"

    log_step emit-base-manifest "Creating the local base translation manifest"
    translator emit-base-manifest --project "$project" --out "$base_manifest_dir" \
        --functions-dir "$functions" --translation-output-metadata "$base_metadata" --region "$region"

    mkw_write_identity "$translation_provenance" TranslationFingerprint "$translation_fingerprint"
fi

mkdir -p "$step_provenance_dir"

if (( builds_retro )); then
    code_pul=$retro_root/Binaries/Code.pul
    assert_file "$code_pul" "Retro Rewind Code.pul"
    retro_out=$workspace/build/mods/retro_rewind_full_cpp
    translate_mod_args=(translate-mod --project "$project" --profile retro-rewind
        --base-manifest "$base_manifest" --base-translation-output-metadata "$base_metadata"
        --code-pul "$code_pul" --mod-root "$retro_root" --mod-name "Retro Rewind"
        --region "$region" --out "$retro_out" --prefer-cached-inputs --emit-cpp
        --threads "$translator_threads"
        --provenance-file "$step_provenance_dir/translate-mod.json")
    if (( skip_retro_wfc_payload )); then
        translate_mod_args+=(--skip-retro-wfc)
    else
        translate_mod_args+=(${retro_wfc_args[@]+"${retro_wfc_args[@]}"})
    fi
    log_step translate-mod "Translating the selected Retro Rewind Code.pul"
    translator "${translate_mod_args[@]}"
fi

log_step generate-data-init "Generating local game data initialization"
translator generate-data-init --project "$project" --provenance-file "$step_provenance_dir/generate-data-init.json"

if (( fuse_build_shards )); then
    log_step emit-build-shards "Local native build shards were prepared during translation"
else
    shard_args=(emit-build-shards --project "$project" --base-metadata "$base_metadata"
        --base-functions-dir "$functions" --native-source-dir "$workspace/runtime/src" --out "$shards"
        --provenance-file "$step_provenance_dir/emit-build-shards.json")
    if (( builds_retro )); then
        retro_out=$workspace/build/mods/retro_rewind_full_cpp
        shard_args+=(--resolved-profile "$retro_out/resolved_dispatch_profile.json"
            --retro-cpp-dir "$retro_out/cpp")
    fi
    log_step emit-build-shards "Preparing local native build shards"
    translator "${shard_args[@]}"
fi

# ---------------------------------------------------------------------------
# Native configure + build. Deliberately not passing -DAURORA_DAWN_PROVIDER=package or
# -DFETCHCONTENT_FULLY_DISCONNECTED=ON: those exist for the Windows prebuilt-package/offline-
# dependencies workflow this script does not build. aurora's own CMake auto-detects Linux and
# picks Vulkan + vendors SDL3/Dawn via FetchContent, exactly as already verified working by hand.
# ---------------------------------------------------------------------------

keep_native_build=0
stale_reason=""
if [[ -f "$build/CMakeCache.txt" ]]; then
    expected_home=$workspace/runtime
    cache_home=$(grep '^CMAKE_HOME_DIRECTORY:INTERNAL=' "$build/CMakeCache.txt" | cut -d= -f2- || true)
    if [[ -n "$cache_home" && "$(cd "$cache_home" 2>/dev/null && pwd)" == "$expected_home" ]]; then
        keep_native_build=1
        # CMake auto-detects and caches auxiliary tool paths (CMAKE_AR/RANLIB/LINKER/ASM_COMPILER
        # and their per-language *_AR/*_RANLIB variants) only once, the first time a language's
        # compiler is checked - unlike CMAKE_C_COMPILER/CMAKE_CXX_COMPILER, which get overwritten by
        # the -D flags below on every configure, these are never refreshed on a plain reconfigure.
        # An AppImage's own AppRun works around this at the source by keeping --cc/--cxx/--cmake/
        # --ninja pointed at a stable symlink it re-targets at the current mount every launch
        # (see build-appimage.sh), so the *path string* CMake caches never actually changes run to
        # run - but this check stays as a general fallback for any tool path that goes stale some
        # other way (a moved/removed system toolchain, a relocated portable-tools directory, etc):
        # any :FILEPATH= cache entry whose recorded path no longer exists means this cache belongs
        # to a toolchain location that's gone - not just a workspace/path mismatch.
        while IFS= read -r tool_path; do
            [[ -n "$tool_path" ]] || continue
            # CMake's own sentinel for "this optional tool was legitimately never found" (e.g.
            # clang-scan-deps, not required here) - not a path at all, and not a sign of anything
            # stale. Without this exclusion, every configure wiped the cache unconditionally.
            [[ "$tool_path" != *-NOTFOUND ]] || continue
            if [[ ! -e "$tool_path" ]]; then
                keep_native_build=0
                stale_reason=" (cached tool path no longer exists: $tool_path)"
                break
            fi
        done < <(grep -o ':FILEPATH=.*' "$build/CMakeCache.txt" | sed 's/^:FILEPATH=//')
    fi
fi
# The AppImage keeps tool paths stable across updates, so a changed compiler is only visible here.
toolchain_fingerprint=$(mkw_toolchain_identity "$workspace" "$cc_bin" "$cxx_bin" "$cmake_bin" "$ninja_bin")
if [[ "$keep_native_build" -eq 1 && \
      "$(mkw_read_identity "$toolchain_provenance" ToolchainFingerprint)" != "$toolchain_fingerprint" ]]; then
    keep_native_build=0
    stale_reason=" (the toolchain or a pinned dependency changed)"
fi
if [[ -d "$build" && "$keep_native_build" -eq 0 ]]; then
    echo "MKWCBUILD: The native build cache does not belong to this workspace path or toolchain; rebuilding from scratch$stale_reason"
    rm -rf "$build"
elif [[ "$keep_native_build" -eq 1 ]]; then
    echo "MKWCBUILD: Reusing the incremental native build directory"
fi

configure_args=(-S "$workspace/runtime" -B "$build" -G Ninja
    -DCMAKE_BUILD_TYPE=Release
    -DCMAKE_C_COMPILER="$cc_bin" -DCMAKE_CXX_COMPILER="$cxx_bin"
    -DCMAKE_MAKE_PROGRAM="$ninja_bin"
    -DMKW_TRANSLATED_COMPILE_JOBS="$translated_jobs"
    -DMKW_SETUP_VERSION="$setup_version"
    -DMKW_X86_CPU_PROFILE="$x86_cpu_profile"
    -DMKW_BUILD_PLATFORM_TESTS=OFF)
# CMAKE_C_COMPILER/CXX_COMPILER stay stable across AppImage runs on their own (they're exactly
# what's passed via -D above, and AppRun points --cc/--cxx at a symlink it re-targets at the
# current mount every launch - see build-appimage.sh). CMAKE_AR/RANLIB/LINKER/ASM_COMPILER do NOT
# inherit that stability just because $cc_bin does: verified directly that even with a stable
# --cc symlink, CMake's own auto-detection of these still resolved to the *real*, ephemeral mount
# path underneath (clang's own driver locates its sibling llvm-ar/ld.lld tools by resolving its own
# invoked path, symlinks included, rather than trusting the symlink CMake invoked it through) -
# each subsequent run's differing command line then made Ninja rebuild every object from scratch
# even though nothing had actually changed. Deriving these from $cc_bin (itself already stable)
# and re-passing them explicitly every configure keeps them pinned to the same stable value too.
if [[ "$cc_bin" == */* ]]; then
    toolchain_bin=$(dirname "$cc_bin")
    [[ -x "$toolchain_bin/llvm-ar" ]] && configure_args+=(-DCMAKE_AR="$toolchain_bin/llvm-ar" -DCMAKE_ASM_COMPILER_AR="$toolchain_bin/llvm-ar" -DCMAKE_C_COMPILER_AR="$toolchain_bin/llvm-ar" -DCMAKE_CXX_COMPILER_AR="$toolchain_bin/llvm-ar")
    [[ -x "$toolchain_bin/llvm-ranlib" ]] && configure_args+=(-DCMAKE_RANLIB="$toolchain_bin/llvm-ranlib" -DCMAKE_ASM_COMPILER_RANLIB="$toolchain_bin/llvm-ranlib" -DCMAKE_C_COMPILER_RANLIB="$toolchain_bin/llvm-ranlib" -DCMAKE_CXX_COMPILER_RANLIB="$toolchain_bin/llvm-ranlib")
    [[ -x "$toolchain_bin/ld.lld" ]] && configure_args+=(-DCMAKE_LINKER="$toolchain_bin/ld.lld")
    configure_args+=(-DCMAKE_ASM_COMPILER="$cc_bin")
fi
# CMAKE_CXX_FLAGS and CMAKE_EXE_LINKER_FLAGS are strings that CMake pastes into shell commands.
exe_linker_flags=""
if [[ ${#stdcxx_compile_flags[@]} -gt 0 ]]; then
    printf -v cxx_flags '%q ' "${stdcxx_compile_flags[@]}"
    configure_args+=(-DCMAKE_CXX_FLAGS="${CXXFLAGS:+$CXXFLAGS }${cxx_flags% }")
    printf -v link_flags '%q ' "${stdcxx_link_flags[@]}"
    exe_linker_flags="${LDFLAGS:+$LDFLAGS }$link_flags"
elif [[ -f "$build/CMakeCache.txt" ]] && grep -q '^CMAKE_CXX_FLAGS:.*-stdlib++-isystem' "$build/CMakeCache.txt"; then
    # The system has its own headers now, so drop the cached fallback flags.
    configure_args+=(-UCMAKE_CXX_FLAGS)
    [[ -n "$fuse_ld_override" ]] || configure_args+=(-UCMAKE_EXE_LINKER_FLAGS)
fi
if [[ -n "$fuse_ld_override" ]]; then
    printf -v fuse_ld_quoted '%q' "$fuse_ld_override"
    exe_linker_flags+="-fuse-ld=$fuse_ld_quoted"
fi
[[ -z "$exe_linker_flags" ]] || configure_args+=(-DCMAKE_EXE_LINKER_FLAGS="${exe_linker_flags% }")
if [[ -n "$native_prebuilt_dir" ]]; then
    configure_args+=(-DMKW_NATIVE_PREBUILT_DIR="$native_prebuilt_dir" -DMKW_AURORA_DIR="$workspace/aurora-main")
else
    configure_args+=(-UMKW_NATIVE_PREBUILT_DIR)
fi
if [[ -n "$sysroot" ]]; then
    configure_args+=(-DCMAKE_SYSROOT="$sysroot")
else
    # Explicitly clear any cached CMAKE_SYSROOT from a prior configure so an
    # incremental build that transitions from one sysroot to none does not
    # silently keep the stale cached path.
    configure_args+=(-UCMAKE_SYSROOT)
fi

log_step configure-native "Configuring the native toolchain"
"$cmake_bin" "${configure_args[@]}"
mkw_write_identity "$toolchain_provenance" ToolchainFingerprint "$toolchain_fingerprint"

case "$profile" in
    base) targets=(WiiCompiled) ;;
    retro-rewind) targets=(RetroRewind) ;;
    both) targets=(WiiCompiled RetroRewind) ;;
esac
build_args=(--build "$build")
for target in "${targets[@]}"; do build_args+=(--target "$target"); done
build_args+=(--parallel "$global_jobs")
log_step compile "Compiling ${targets[*]} locally"
"$cmake_bin" "${build_args[@]}"

# ---------------------------------------------------------------------------
# Publish: the Linux build statically links SDL3/Dawn/etc (verified this session), so unlike
# LocalBuild.ps1's DLL-copying dance there is nothing to copy beside the binary except the
# runtime's own first-run assets.
# ---------------------------------------------------------------------------

dol_sha=$(sha256_of "$assets/main.dol")
rel_sha=$(sha256_of "$assets/StaticR.rel")
compiler_version=$("$cxx_bin" --version | head -1)

publish_built_product() {
    local target=$1 destination=$2 provenance_profile=$3
    mkdir -p "$destination"
    local exe=$build/$target
    assert_file "$exe" "Locally compiled game executable"
    cp -f "$exe" "$destination/$target"
    # cp -f keeps an existing destination's mode.
    chmod 755 "$destination/$target"
    # cacert.pem is the TLS root bundle the mbed TLS path looks up beside the executable
    # (runtime/src/hle/net/network_ssl.cpp); without it HTTPS fails at runtime.
    for name in dsp_coef.bin initial_pipeline_cache.db cacert.pem; do
        [[ -f "$build/$name" ]] && cp -f "$build/$name" "$destination/"
    done
    # The build only copies the bundle when the executable relinks.
    [[ -f "$destination/cacert.pem" ]] || cp -f "$workspace/runtime/assets/certs/cacert.pem" "$destination/"
    [[ -d "$build/wii_bootstrap" ]] && cp -rf "$build/wii_bootstrap" "$destination/"

    local is_retro=0 code_pul_sha=null
    if [[ "$provenance_profile" == "retro-rewind" ]]; then
        is_retro=1
        code_pul_sha=\"$(sha256_of "$retro_root/Binaries/Code.pul")\"
    fi
    local built_utc
    built_utc=$(date -u +%Y-%m-%dT%H:%M:%SZ)
    cat > "$destination/local-build.json" <<JSON
{
  "SchemaVersion": 1,
  "Profile": "$provenance_profile",
  "BuiltUtc": "$built_utc",
  "DolSha256": "$dol_sha",
  "RelSha256": "$rel_sha",
  "CodePulSha256": $code_pul_sha,
  "Compiler": "$compiler_version"
}
JSON
}

case "$profile" in
    both)
        publish_built_product WiiCompiled "$base_output_dir" base
        publish_built_product RetroRewind "$output_dir" retro-rewind
        ;;
    retro-rewind)
        publish_built_product RetroRewind "$output_dir" retro-rewind
        ;;
    base)
        publish_built_product WiiCompiled "$output_dir" base
        ;;
esac

echo "MKWCBUILD:OUTPUT=$output_dir"
