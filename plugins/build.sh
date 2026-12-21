#!/usr/bin/env bash
#
# Build every plugin in this plugins/ directory that has its own build.sh or
# CMakeLists.txt. Mirrors the per-plugin build.sh style so flags route
# verbatim into each child build.
#
# Discovery rule (per-subdirectory, in order of preference):
#   1. <plugin>/build.sh         — invoked with the forwarded flags.
#   2. <plugin>/CMakeLists.txt   — configured + built directly via cmake.
#
# Directories without either are skipped silently (include/, src/, etc.).
#
# Usage:
#   ./build.sh                          # build every discoverable plugin
#   ./build.sh --clean                  # wipe each plugin's build dir first
#   ./build.sh --debug                  # CMAKE_BUILD_TYPE=Debug
#   ./build.sh --release                # CMAKE_BUILD_TYPE=Release (default)
#   ./build.sh --keep-going             # don't stop on the first failure
#   ./build.sh --only agent_receptacle  # build only this plugin (repeatable)
#   ./build.sh --skip llm_bridge      # skip this plugin    (repeatable)
#   ./build.sh --skip-tests             # don't compile or run plugin tests
#   ./build.sh --list                   # print discovered plugins and exit
set -euo pipefail

script_dir="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

cfg="Release"
clean_build=0
keep_going=0
list_only=0
run_tests=1
only_set=()
skip_set=()

# CMake option that gates each cmake-fallback plugin's test target. All
# in-tree plugins use the same BUILD_TESTING convention via their own option;
# the fallback passes CMake's standard BUILD_TESTING plus the known per-plugin
# names so tests are not compiled when skipped.
fallback_test_defs=(-DBUILD_TESTING=OFF -DRECEPT_BUILD_TESTS=OFF -DBRIDGE_BUILD_TESTS=OFF -DAGENT_BUILD_TESTS=OFF)

show_help() {
    sed -n '3,21p' "$0" | sed 's/^# *//'
    cat <<'EOF'

Options:
    --clean           Remove each plugin's build directory before configuring.
    --debug           Build with CMAKE_BUILD_TYPE=Debug.
    --release         Build with CMAKE_BUILD_TYPE=Release (default).
    --keep-going      Do not stop after the first plugin failure; report all
                      failures and exit non-zero at the end if any failed.
    --only NAME       Only build plugin NAME. Repeatable.
    --skip NAME       Skip plugin NAME. Repeatable.
    --skip-tests      Do not compile or run plugin tests.
    --list            Print the discovered plugin list (with their build
                      strategy) and exit without building.
    -h, --help        Show this help.

Examples:
    ./build.sh --clean
    ./build.sh --debug --only template
    ./build.sh --keep-going --skip llm_bridge
EOF
}

while [[ $# -gt 0 ]]; do
    case "$1" in
        --clean)        clean_build=1; shift ;;
        --debug)        cfg="Debug"; shift ;;
        --release)      cfg="Release"; shift ;;
        --keep-going)   keep_going=1; shift ;;
        --only)
            [[ $# -ge 2 ]] || { echo "missing value for --only" >&2; exit 1; }
            only_set+=("$2"); shift 2 ;;
        --skip)
            [[ $# -ge 2 ]] || { echo "missing value for --skip" >&2; exit 1; }
            skip_set+=("$2"); shift 2 ;;
        --skip-tests)   run_tests=0; shift ;;
        --list)         list_only=1; shift ;;
        -h|--help)      show_help; exit 0 ;;
        *)
            echo "unknown flag: $1" >&2
            exit 1 ;;
    esac
done

command -v cmake >/dev/null || { echo "cmake not found" >&2; exit 1; }
command -v ctest >/dev/null || { echo "ctest not found" >&2; exit 1; }

# Color helpers — only when stdout is a TTY.
if [[ -t 1 ]]; then
    C_BLUE=$'\033[1;34m'; C_GREEN=$'\033[1;32m'; C_RED=$'\033[1;31m'
    C_YELLOW=$'\033[1;33m'; C_RESET=$'\033[0m'
else
    C_BLUE=""; C_GREEN=""; C_RED=""; C_YELLOW=""; C_RESET=""
fi
say()  { printf '%s[plugins]%s %s\n' "${C_BLUE}"  "${C_RESET}" "$*"; }
ok()   { printf '%s[plugins]%s %s\n' "${C_GREEN}" "${C_RESET}" "$*"; }
warn() { printf '%s[plugins]%s %s\n' "${C_YELLOW}" "${C_RESET}" "$*" >&2; }
err()  { printf '%s[plugins]%s %s\n' "${C_RED}"   "${C_RESET}" "$*" >&2; }

contains() {
    local needle="$1"; shift
    local x
    for x in "$@"; do [[ "$x" == "$needle" ]] && return 0; done
    return 1
}

# Discover candidate plugins: direct subdirectories with build.sh or CMakeLists.txt.
discover() {
    local d name
    for d in "${script_dir}"/*/; do
        [[ -d "$d" ]] || continue
        name="$(basename "$d")"
        if [[ -f "$d/build.sh" ]]; then
            printf '%s\tscript\n' "$name"
        elif [[ -f "$d/CMakeLists.txt" ]]; then
            printf '%s\tcmake\n'  "$name"
        fi
    done | sort
}

# Snapshot the discovered list once so we can validate --only / --skip
# against the original set rather than the post-filter result (otherwise a
# typo in --only silently produces an empty selection).
discovered_plugins=()
discovered_strategies=()
while IFS=$'\t' read -r name strategy; do
    [[ -n "$name" ]] || continue
    discovered_plugins+=("$name")
    discovered_strategies+=("$strategy")
done < <(discover)

if (( ${#discovered_plugins[@]} == 0 )); then
    warn "no plugins discovered (no */build.sh and no */CMakeLists.txt under ${script_dir})"
    exit 0
fi

# Typo guard: every --only / --skip name must name a discovered plugin.
for want in "${only_set[@]:-}"; do
    [[ -n "$want" ]] || continue
    if ! contains "$want" "${discovered_plugins[@]}"; then
        err "--only ${want}: no such plugin (use --list to see candidates)"
        exit 1
    fi
done
for want in "${skip_set[@]:-}"; do
    [[ -n "$want" ]] || continue
    if ! contains "$want" "${discovered_plugins[@]}"; then
        err "--skip ${want}: no such plugin (use --list to see candidates)"
        exit 1
    fi
done

# Apply filters.
selected_plugins=()
selected_strategies=()
for i in "${!discovered_plugins[@]}"; do
    name="${discovered_plugins[$i]}"
    if (( ${#only_set[@]} > 0 )); then
        contains "$name" "${only_set[@]}" || continue
    fi
    if (( ${#skip_set[@]} > 0 )); then
        contains "$name" "${skip_set[@]}" && continue
    fi
    selected_plugins+=("$name")
    selected_strategies+=("${discovered_strategies[$i]}")
done

if (( list_only == 1 )); then
    say "discovered plugins:"
    for i in "${!selected_plugins[@]}"; do
        printf '    %-24s  %s\n' "${selected_plugins[$i]}" "${selected_strategies[$i]}"
    done
    exit 0
fi

if (( ${#selected_plugins[@]} == 0 )); then
    warn "no plugins selected after --skip filtering"
    exit 0
fi

# Forwarded flags for child build.sh invocations.
forwarded=()
[[ ${clean_build} -eq 1 ]] && forwarded+=(--clean)
# ${var,,} (Bash 4 lowercase substitution) isn't available on macOS's
# default Bash 3.2 — use tr for portability.
cfg_flag="--$(printf '%s' "${cfg}" | tr '[:upper:]' '[:lower:]')"
forwarded+=("${cfg_flag}")    # --release / --debug
[[ ${run_tests} -eq 0 ]] && forwarded+=(--skip-tests)

say "config=${cfg} clean=${clean_build} keep_going=${keep_going} tests=${run_tests} plugins=${#selected_plugins[@]}"

failed=()
succeeded=()

build_one() {
    local name="$1" strategy="$2"
    local plugin_dir="${script_dir}/${name}"
    say "→ ${name}  (${strategy})"

    if [[ "$strategy" == "script" ]]; then
        # Honour the plugin's own build.sh — it may do post-build steps
        # (install scripts, register hooks) that a bare cmake invocation
        # would skip.
        ( cd "${plugin_dir}" && ./build.sh "${forwarded[@]}" )
        return $?
    fi

    # cmake fallback: configure + build, then run ctest if the build tree
    # has any registered tests. Mirrors what the per-plugin build.sh would
    # have done by hand.
    local build_dir="${plugin_dir}/build"
    if [[ ${clean_build} -eq 1 && -d "${build_dir}" ]]; then
        rm -rf "${build_dir}"
    fi
    local configure_args=(-S "${plugin_dir}" -B "${build_dir}" -DCMAKE_BUILD_TYPE="${cfg}")
    # Shipped macOS binaries are universal: Apple silicon and Intel in one
    # file (the macOS 14 floor is in each CMakeLists.txt).
    if [[ "$(uname -s)" == "Darwin" ]]; then
        configure_args+=("-DCMAKE_OSX_ARCHITECTURES=arm64;x86_64")
    fi
    if [[ ${run_tests} -eq 0 ]]; then
        # A cmake-fallback plugin may gate tests on any of these names, so pass
        # the whole set; -Wno-unused-cli silences the ones a given plugin
        # (e.g. template, which has no tests) doesn't define.
        configure_args+=(-Wno-unused-cli "${fallback_test_defs[@]}")
    else
        # Say ON explicitly too: these are cached, so an earlier --skip-tests
        # run would otherwise keep tests switched off on this build tree.
        configure_args+=(-Wno-unused-cli -DBUILD_TESTING=ON)
    fi
    # Explicit returns: build_one runs as an `if` condition, where `set -e`
    # is off (subshell included), so a failed step would otherwise go on and
    # be reported as built.
    cmake "${configure_args[@]}" || return $?
    cmake --build "${build_dir}" --config "${cfg}" --parallel "${CMAKE_BUILD_PARALLEL_LEVEL:-$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 4)}" || return $?

    if [[ ${run_tests} -eq 0 ]]; then
        say "  (tests skipped for ${name})"
        return 0
    fi

    # ctest will print "No tests were found!!!" and exit non-zero when a
    # build tree has no tests registered (the template plugin, for one).
    # Skip the test phase in that case rather than failing the build.
    # Capture first: `ctest -N | grep -q` lets grep exit on the first match,
    # ctest can then die of SIGPIPE mid-write, and under pipefail that read as
    # "no tests" — y-run's suite was skipped that way.
    local listed
    listed=$(ctest --test-dir "${build_dir}" --build-config "${cfg}" -N 2>/dev/null || true)
    if grep -q '^  Test ' <<<"${listed}"; then
        ctest --test-dir "${build_dir}" --build-config "${cfg}" --output-on-failure
    else
        say "  (no tests registered for ${name}; skipping ctest)"
    fi
}

for i in "${!selected_plugins[@]}"; do
    name="${selected_plugins[$i]}"
    strategy="${selected_strategies[$i]}"
    # Each plugin runs in its own subshell so a `set -e` exit from one
    # doesn't kill the orchestrator when --keep-going is in effect.
    if ( build_one "$name" "$strategy" ); then
        succeeded+=("$name")
    else
        rc=$?
        failed+=("$name")
        if (( keep_going == 1 )); then
            warn "  ${name} failed (rc=${rc}) — continuing because --keep-going"
        else
            err "${name} failed (rc=${rc}); aborting. Re-run with --keep-going to attempt the rest."
            exit "$rc"
        fi
    fi
done

echo
say "summary"
# Bash 3.2 (default on macOS) + `set -u` trips on `${arr[@]}` when the
# array is empty, so guard each iteration.
if (( ${#succeeded[@]} > 0 )); then
    for n in "${succeeded[@]}"; do ok  "  ✓ ${n}"; done
fi
if (( ${#failed[@]} > 0 )); then
    for n in "${failed[@]}"; do err "  ✗ ${n}"; done
    err "${#failed[@]} plugin(s) failed"
    exit 1
fi

ok "all ${#succeeded[@]} plugin(s) built"
