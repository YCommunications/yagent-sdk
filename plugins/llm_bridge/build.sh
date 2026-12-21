#!/usr/bin/env bash
#
# Configure + build y-llm-bridge, then run the test suite.
#
# Usage:
#   ./build.sh
#   ./build.sh --clean
#   ./build.sh --release
#   ./build.sh --debug
#   ./build.sh --build-dir PATH
#   ./build.sh --enable
set -euo pipefail

script_dir="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

cfg="Release"
build_dir="${script_dir}/build"
enable_service=0
clean_build=0
run_tests=1

show_help() {
    cat <<'EOF'
Configure + build y-llm-bridge, then run ctest.

Usage:
    ./build.sh
    ./build.sh --clean
    ./build.sh --release
    ./build.sh --debug
    ./build.sh --build-dir PATH
    ./build.sh --skip-tests
    ./build.sh --enable

Options:
    --clean           Remove the build directory before configuring.
    --debug           Build with CMAKE_BUILD_TYPE=Debug.
    --release         Build with CMAKE_BUILD_TYPE=Release (default).
    --build-dir PATH  Use PATH instead of ./build.
    --skip-tests      Do not compile or run the test suite.
    --enable          After a successful build + test run, call:
                      ./scripts/install.sh --enable-service
    -h, --help        Show this help.
EOF
}

while [[ $# -gt 0 ]]; do
    case "$1" in
        --clean)
            clean_build=1
            shift ;;
        --debug)
            cfg="Debug"
            shift ;;
        --release)
            cfg="Release"
            shift ;;
        --build-dir)
            [[ $# -ge 2 ]] || { echo "missing value for --build-dir" >&2; exit 1; }
            build_dir="$2"
            shift 2 ;;
        --skip-tests)
            run_tests=0
            shift ;;
        --enable)
            enable_service=1
            shift ;;
        -h|--help)
            show_help
            exit 0 ;;
        *)
            echo "unknown flag: $1" >&2
            exit 1 ;;
    esac
done

command -v cmake >/dev/null || { echo "cmake not found" >&2; exit 1; }
command -v ctest >/dev/null || { echo "ctest not found" >&2; exit 1; }

if [[ ${clean_build} -eq 1 && -d "${build_dir}" ]]; then
    echo "[build] removing build dir -> ${build_dir}"
    rm -rf "${build_dir}"
fi

# BRIDGE_BUILD_TESTS is a cached option(); pass it explicitly in both states
# so an incremental reconfigure doesn't keep a stale value.
if [[ ${run_tests} -eq 1 ]]; then
    build_tests=ON
else
    build_tests=OFF
fi

cmake_args=(
    -S "${script_dir}"
    -B "${build_dir}"
    -DCMAKE_BUILD_TYPE="${cfg}"
    -DBRIDGE_BUILD_TESTS="${build_tests}"
)
# Shipped macOS binaries are universal: Apple silicon and Intel in one file
# (the macOS 14 floor is in CMakeLists.txt).
if [[ "$(uname -s)" == "Darwin" ]]; then
    cmake_args+=("-DCMAKE_OSX_ARCHITECTURES=arm64;x86_64")
fi

echo "[build] cmake configure -> ${build_dir}"
cmake "${cmake_args[@]}"

echo "[build] cmake build (${cfg})"
cmake --build "${build_dir}" --config "${cfg}" --parallel "${CMAKE_BUILD_PARALLEL_LEVEL:-$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 4)}"

if [[ ${run_tests} -eq 1 ]]; then
    echo "[build] ctest (${cfg})"
    ctest --test-dir "${build_dir}" --build-config "${cfg}" --output-on-failure
else
    echo "[build] tests skipped (--skip-tests)"
fi

if [[ ${enable_service} -eq 1 ]]; then
    echo "[build] enabling service via scripts/install.sh"
    "${script_dir}/scripts/install.sh" --enable-service --build-dir "${build_dir}"
fi

echo "[build] done"