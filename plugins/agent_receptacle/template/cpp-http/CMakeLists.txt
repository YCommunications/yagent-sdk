# {{NAME}}_mcp — C++ HTTP MCP server
#
# Scaffolded by `yagent-receptacle-handler new --template cpp-http`.
# Builds a single binary that listens on the port given by --port and
# answers MCP JSON-RPC over Streamable HTTP at /mcp.
#
#   cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
#   cmake --build build -j
#   ./build/{{NAME}}_mcp --port 8731 &
#   tests/smoke.sh

cmake_minimum_required(VERSION 3.16)

# Catch the "ran cmake in the template" case before it produces cryptic
# "target name {{NAME}}_mcp is reserved" errors. After scaffolding,
# "{{NAME}}" below is rewritten to the chosen slug; before, it's the
# literal placeholder and string(FIND ...) for "{{" returns >= 0.
string(FIND "{{NAME}}" "{{" _AGR_PLACEHOLDER_POS)
if(NOT _AGR_PLACEHOLDER_POS EQUAL -1)
    message(FATAL_ERROR
        "This is a template directory — it contains unsubstituted "
        "{{NAME}} placeholders and is NOT directly buildable.\n"
        "Scaffold a copy first:\n"
        "    yagent-receptacle-handler new --template cpp-http "
        "--name <slug> <dest>\n"
        "then build under <dest>/<slug>_mcp/.")
endif()

project({{NAME}}_mcp CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)
endif()

# Two header-only deps. We download just the released single-header files
# instead of FetchContent_Declare(GIT_REPOSITORY ...) — that path
# git-clones the full upstream repos (cpp-httplib + nlohmann/json combined
# carry tests, examples, docs, and CI scripts) and adds ~2 minutes to
# configure on a fresh build. The two headers are ~1.2 MB combined and
# download in seconds. SHA-256 pinned so a CDN swap can't silently change
# what we compile against.
set(VENDOR_INCLUDE "${CMAKE_BINARY_DIR}/_vendor/include")
file(MAKE_DIRECTORY "${VENDOR_INCLUDE}")

function(fetch_header URL DEST_REL EXPECTED_SHA256)
    set(DEST "${VENDOR_INCLUDE}/${DEST_REL}")
    if(EXISTS "${DEST}")
        # Re-verify on reconfigure so a partial download from a previous
        # failed run doesn't poison the build.
        file(SHA256 "${DEST}" ACTUAL)
        if(ACTUAL STREQUAL EXPECTED_SHA256)
            return()
        endif()
        message(STATUS "vendor: ${DEST_REL} hash mismatch, redownloading")
        file(REMOVE "${DEST}")
    endif()
    get_filename_component(DEST_DIR "${DEST}" DIRECTORY)
    file(MAKE_DIRECTORY "${DEST_DIR}")
    message(STATUS "vendor: downloading ${DEST_REL}")
    file(DOWNLOAD "${URL}" "${DEST}"
        EXPECTED_HASH SHA256=${EXPECTED_SHA256}
        TLS_VERIFY ON
        STATUS DL_STATUS
        SHOW_PROGRESS)
    list(GET DL_STATUS 0 DL_CODE)
    if(NOT DL_CODE EQUAL 0)
        list(GET DL_STATUS 1 DL_MSG)
        message(FATAL_ERROR "vendor: failed to download ${URL}: ${DL_MSG}")
    endif()
endfunction()

fetch_header(
    "https://github.com/yhirose/cpp-httplib/raw/v0.15.3/httplib.h"
    "httplib.h"
    "a3347656c71c81c3fe510fdb1ff229d7db52eb7df04d3342d340eba0b6ad50ea")

fetch_header(
    "https://github.com/nlohmann/json/releases/download/v3.11.3/json.hpp"
    "nlohmann/json.hpp"
    "9bea4c8066ef4a1c206b2be5a36302f8926f7fdc6087af5d20b417d0cf103ea6")

# cpp-httplib uses std::thread; pull in the platform's thread library.
find_package(Threads REQUIRED)

add_executable({{NAME}}_mcp src/main.cpp)
# SYSTEM suppresses -Wall/-Wextra warnings inside vendored third-party
# headers (cpp-httplib trips a few -Wunused-parameter and -Wsign-compare
# warnings we don't want to chase).
target_include_directories({{NAME}}_mcp SYSTEM PRIVATE "${VENDOR_INCLUDE}")
target_link_libraries({{NAME}}_mcp PRIVATE Threads::Threads)
target_compile_options({{NAME}}_mcp PRIVATE -Wall -Wextra -Wpedantic)
