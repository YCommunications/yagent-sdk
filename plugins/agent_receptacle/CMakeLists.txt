cmake_minimum_required(VERSION 3.19)

# The prebuilt macOS binaries run on macOS 14 or later. Set before project(),
# where the toolchain reads it; a -DCMAKE_OSX_DEPLOYMENT_TARGET wins. The
# build scripts also make them universal (arm64 + x86_64): build.sh.
if(CMAKE_HOST_APPLE AND NOT CMAKE_OSX_DEPLOYMENT_TARGET)
  set(CMAKE_OSX_DEPLOYMENT_TARGET "14.0" CACHE STRING "Minimum macOS version" FORCE)
endif()

project(y_agent_receptacle LANGUAGES CXX)

# Windows: the static C runtime, so the receptacle runs on a machine with no
# Visual C++ redistributable installed. Set before any target is declared; a
# -DCMAKE_MSVC_RUNTIME_LIBRARY (or the workspace CMakeLists.txt) wins.
if(MSVC AND NOT CMAKE_MSVC_RUNTIME_LIBRARY)
  set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endif()

# Use modern FetchContent behavior: timestamp extracted files at extraction
# time so rebuilds correctly detect URL changes. Without this, CMake 3.24+
# emits a noisy dev warning on every reconfigure.
if(POLICY CMP0135)
  cmake_policy(SET CMP0135 NEW)
endif()

# C++20 — matches the daemon-side plugin protocol implementation.
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

set(RECEPT_SRC_DIR ${CMAKE_CURRENT_SOURCE_DIR}/src)
set(RECEPT_INC_DIR ${CMAKE_CURRENT_SOURCE_DIR}/include)

# ---------------------------------------------------------------------------
# Shared plugin SDK. The tree keeps exactly ONE copy of each SDK file — the
# same ones llm_bridge and the template compile:
#
#   plugin_proto.{h,cpp}   CBOR frame codec + protocol vocabulary
#   plugin_ipc.{h,cpp}     length-prefix framing, socket path
#   plugin_util.{h,cpp}    base64, SSE reassembly
#
# Two possible source layouts:
#
#   1. Source tree:    desktop/plugins/agent_receptacle/  →  ../include, ../src
#   2. Release archive: dist/<plat>/plugins/agent_receptacle/ →
#                       ../../sdk/cpp/{include,src}
#
# The probe requires ALL of them, so a partial or stale SDK directory fails
# at configure time rather than at link time.
#
# Override with -DPLUGIN_SDK_DIR=/abs/path if the defaults don't apply.
# ---------------------------------------------------------------------------
if(NOT PLUGIN_SDK_DIR)
  foreach(candidate
      "${CMAKE_CURRENT_SOURCE_DIR}/.."             # source tree
      "${CMAKE_CURRENT_SOURCE_DIR}/../../sdk/cpp"  # release archive
  )
    if(EXISTS "${candidate}/include/agent/plugin_proto.h" AND
       EXISTS "${candidate}/src/plugin_proto.cpp"   AND
       EXISTS "${candidate}/include/agent/plugin_ipc.h" AND
       EXISTS "${candidate}/src/plugin_ipc.cpp"     AND
       EXISTS "${candidate}/include/agent/plugin_util.h" AND
       EXISTS "${candidate}/src/plugin_util.cpp")
      get_filename_component(PLUGIN_SDK_DIR "${candidate}" ABSOLUTE)
      break()
    endif()
  endforeach()
endif()
foreach(sdk_file
    include/agent/plugin_proto.h src/plugin_proto.cpp
    include/agent/plugin_ipc.h   src/plugin_ipc.cpp
    include/agent/plugin_util.h  src/plugin_util.cpp)
  if(NOT PLUGIN_SDK_DIR OR NOT EXISTS "${PLUGIN_SDK_DIR}/${sdk_file}")
    message(FATAL_ERROR
      "Shared plugin SDK incomplete: ${sdk_file} not found. "
      "Tried ../ and ../../sdk/cpp. "
      "Pass -DPLUGIN_SDK_DIR=/abs/path to override.")
  endif()
endforeach()
message(STATUS "y-agent-receptacle: using plugin SDK at ${PLUGIN_SDK_DIR}")

# Compiled into every plugin and into the daemon, so the codec, the framing
# and the payload helpers are literally the same object code on both ends.
set(PLUGIN_SDK_SOURCES
  ${PLUGIN_SDK_DIR}/src/plugin_proto.cpp
  ${PLUGIN_SDK_DIR}/src/plugin_ipc.cpp
  ${PLUGIN_SDK_DIR}/src/plugin_util.cpp
)

# ---------------------------------------------------------------------------
# nlohmann/json — config parsing + JSON envelope codec.
#
# Resolution order:
#   1. find_package(nlohmann_json) — picks up a Homebrew / system install
#      (instant; no network).
#   2. Otherwise FetchContent against the upstream release tarball
#      (~1 MB download, vs ~100 MB for a git clone of the full history).
#
# `FETCHCONTENT_UPDATES_DISCONNECTED` skips the per-reconfigure `git fetch`
# / re-validation step once a download is cached. Pass
# `-DFETCHCONTENT_UPDATES_DISCONNECTED=OFF` if you actually want to refresh.
# ---------------------------------------------------------------------------
include(FetchContent)
set(FETCHCONTENT_UPDATES_DISCONNECTED ON CACHE BOOL
    "Skip FetchContent update checks on reconfigure")

set(JSON_BuildTests OFF CACHE BOOL "" FORCE)
set(JSON_Install   OFF CACHE BOOL "" FORCE)

# In the Windows workspace build (../../CMakeLists.txt) client_core has
# already declared the target; use it rather than declaring a second one.
if(TARGET nlohmann_json::nlohmann_json)
  set(nlohmann_json_FOUND TRUE)
  set(nlohmann_json_VERSION "(from the workspace)")
else()
  find_package(nlohmann_json 3.11 QUIET)
endif()
if(NOT nlohmann_json_FOUND)
  message(STATUS "y-agent-receptacle: nlohmann_json not found locally — "
                 "fetching v3.11.3 tarball")
  FetchContent_Declare(
    json
    URL      https://github.com/nlohmann/json/releases/download/v3.11.3/json.tar.xz
    URL_HASH SHA256=d6c65aca6b1ed68e7a182f4757257b107ae403032760ed6ef121c9d55e81757d
  )
  FetchContent_MakeAvailable(json)
else()
  message(STATUS "y-agent-receptacle: using system nlohmann_json "
                 "${nlohmann_json_VERSION}")
endif()

# ---------------------------------------------------------------------------
# libcurl — the mcp.call HTTP transport POSTs JSON-RPC to a localhost MCP
# endpoint via libcurl-easy. macOS ships it in the SDK; Linux distros provide
# libcurl4-openssl-dev (or equivalent); on Windows it comes from vcpkg
# (vcpkg.json, static). CMake's FindCURL handles all three.
# ---------------------------------------------------------------------------
find_package(CURL REQUIRED)

# ---------------------------------------------------------------------------
# SQLite3 — alerts/watches persistence. macOS ships sqlite3 in
# the SDK; Linux usually needs `libsqlite3-dev`; Windows takes vcpkg's.
# vcpkg's own package comes first: its target has one library per
# configuration. FindSQLite3 finds a single file, and vcpkg's debug and
# release libraries share the name sqlite3.lib, so a Release build could link
# the debug one (built against LIBCMTD: LNK4098, and a debug sqlite3 inside
# the shipped binary). macOS and Linux have no such package and use
# FindSQLite3.
# ---------------------------------------------------------------------------
find_package(unofficial-sqlite3 CONFIG QUIET)
if(NOT TARGET unofficial::sqlite3::sqlite3)
  find_package(SQLite3 REQUIRED)
endif()

set(RECEPT_SQLITE_LINK_LIBRARIES)
set(RECEPT_SQLITE_INCLUDE_DIRS)
if(TARGET unofficial::sqlite3::sqlite3)
  set(RECEPT_SQLITE_LINK_LIBRARIES unofficial::sqlite3::sqlite3)
elseif(TARGET SQLite3::SQLite3)
  set(RECEPT_SQLITE_LINK_LIBRARIES SQLite3::SQLite3)
elseif(TARGET SQLite::SQLite3)
  set(RECEPT_SQLITE_LINK_LIBRARIES SQLite::SQLite3)
elseif(SQLite3_LIBRARIES)
  set(RECEPT_SQLITE_LINK_LIBRARIES ${SQLite3_LIBRARIES})
  if(SQLite3_INCLUDE_DIRS)
    set(RECEPT_SQLITE_INCLUDE_DIRS ${SQLite3_INCLUDE_DIRS})
  elseif(SQLite3_INCLUDE_DIR)
    set(RECEPT_SQLITE_INCLUDE_DIRS ${SQLite3_INCLUDE_DIR})
  endif()
else()
  message(FATAL_ERROR
    "SQLite3 was found, but CMake did not provide an imported target or link libraries.")
endif()

# ---------------------------------------------------------------------------
# Receptacle core static library — everything except main().
# ---------------------------------------------------------------------------
set(RECEPT_SOURCES
  ${RECEPT_SRC_DIR}/envelope.cpp
  ${RECEPT_SRC_DIR}/capability_handler.cpp
  ${RECEPT_SRC_DIR}/policy.cpp
  ${RECEPT_SRC_DIR}/router.cpp
  ${RECEPT_SRC_DIR}/plugin_client.cpp
  ${RECEPT_SRC_DIR}/config.cpp
  ${RECEPT_SRC_DIR}/handlers_dir.cpp
  ${RECEPT_SRC_DIR}/child_process.cpp
  ${RECEPT_SRC_DIR}/mcp_client.cpp
  ${RECEPT_SRC_DIR}/mcp_handler.cpp
  ${RECEPT_SRC_DIR}/reverse_channel.cpp
  ${RECEPT_SRC_DIR}/alerts.cpp
  ${PLUGIN_SDK_SOURCES}
)

add_library(y_agent_receptacle_core STATIC ${RECEPT_SOURCES})
target_include_directories(y_agent_receptacle_core PUBLIC
  ${RECEPT_INC_DIR}
  ${PLUGIN_SDK_DIR}/include   # <agent/plugin_{proto,ipc,util}.h>
  ${RECEPT_SQLITE_INCLUDE_DIRS}
)
target_link_libraries(y_agent_receptacle_core
  PUBLIC nlohmann_json::nlohmann_json
  PUBLIC CURL::libcurl
  PUBLIC ${RECEPT_SQLITE_LINK_LIBRARIES})
find_package(Threads REQUIRED)
target_link_libraries(y_agent_receptacle_core PUBLIC Threads::Threads)

# ---------------------------------------------------------------------------
# Receptacle binary.
# ---------------------------------------------------------------------------
add_executable(y-agent-receptacle ${RECEPT_SRC_DIR}/main.cpp)
target_link_libraries(y-agent-receptacle PRIVATE y_agent_receptacle_core)

# Mild hardening — same flags the daemon uses. Target-scoped so the
# FetchContent'd nlohmann_json / Catch2 are not compiled with them.
foreach(tgt y_agent_receptacle_core y-agent-receptacle)
  if(MSVC)
    # /wd4100 = -Wno-unused-parameter; /wd4456-4459: shadowing, which -Wall
    # -Wextra does not report either. Same set as the daemon and the bridge.
    target_compile_options(${tgt} PRIVATE
      /W4 /wd4100 /wd4456 /wd4457 /wd4458 /wd4459 /utf-8 /permissive-)
    target_compile_definitions(${tgt} PRIVATE
      NOMINMAX WIN32_LEAN_AND_MEAN
      _CRT_SECURE_NO_WARNINGS _CRT_NONSTDC_NO_WARNINGS)
  elseif(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
    target_compile_options(${tgt} PRIVATE
      -Wall -Wextra -Wpedantic
      -Wno-unused-parameter)
  endif()
endforeach()

# Windows: the SDK's Win32 system libraries — Winsock for the AF_UNIX plugin
# socket, the system RNG, and the service API (plugin_ipc / plugin_util).
# libcurl and sqlite3 come from vcpkg (static) and bring their own.
if(WIN32)
  target_link_libraries(y_agent_receptacle_core PUBLIC ws2_32 bcrypt advapi32)
endif()

# Windows: every executable carries a manifest that makes UTF-8 the process
# code page (Windows 10 1903+), so paths, environment values and argv are
# UTF-8 in the narrow-character APIs, as on macOS and Linux. The daemon, the
# CLI, the bridge and the template carry the same one. Reused by
# test/CMakeLists.txt (the stub MCP server and the tests).
function(recept_utf8_manifest tgt)
  if(NOT WIN32)
    return()
  endif()
  set(manifest "${PROJECT_BINARY_DIR}/utf8-codepage.manifest")
  if(NOT EXISTS "${manifest}")
    file(WRITE "${manifest}"
"<?xml version=\"1.0\" encoding=\"UTF-8\" standalone=\"yes\"?>
<assembly xmlns=\"urn:schemas-microsoft-com:asm.v1\" manifestVersion=\"1.0\">
  <application xmlns=\"urn:schemas-microsoft-com:asm.v3\">
    <windowsSettings>
      <activeCodePage xmlns=\"http://schemas.microsoft.com/SMI/2019/WindowsSettings\">UTF-8</activeCodePage>
    </windowsSettings>
  </application>
</assembly>
")
  endif()
  target_sources(${tgt} PRIVATE "${manifest}")
endfunction()
recept_utf8_manifest(y-agent-receptacle)

# ---------------------------------------------------------------------------
# Tests (Catch2 v3). Same resolution strategy as nlohmann_json above:
# prefer a system / Homebrew install; only FetchContent the upstream
# release tarball if nothing local is available. Shallow git fallback in
# case the URL ever 404s in air-gapped builds.
# ---------------------------------------------------------------------------
option(RECEPT_BUILD_TESTS "Build y-agent-receptacle unit tests" ON)
if(RECEPT_BUILD_TESTS)
  set(CATCH_BUILD_TESTING  OFF CACHE BOOL "" FORCE)
  set(CATCH_INSTALL_DOCS   OFF CACHE BOOL "" FORCE)
  set(CATCH_INSTALL_EXTRAS OFF CACHE BOOL "" FORCE)

  find_package(Catch2 3 QUIET)
  if(NOT Catch2_FOUND)
    message(STATUS "y-agent-receptacle: Catch2 v3 not found locally — "
                   "fetching v3.5.4 tarball")
    FetchContent_Declare(
      Catch2
      URL      https://github.com/catchorg/Catch2/archive/refs/tags/v3.5.4.tar.gz
      URL_HASH SHA256=b7754b711242c167d8f60b890695347f90a1ebc95949a045385114165d606dbb
    )
    FetchContent_MakeAvailable(Catch2)
  else()
    message(STATUS "y-agent-receptacle: using system Catch2 "
                   "${Catch2_VERSION}")
  endif()
  # Catch2 v3.5.4 uses the _umul128 intrinsic on every 64-bit MSVC target,
  # but only x64 has it: on Windows arm64 take its portable multiply. (The
  # workspace build may already have set it through the agent's Catch2.)
  if(MSVC AND CMAKE_CXX_COMPILER_ARCHITECTURE_ID MATCHES "ARM64" AND TARGET Catch2)
    get_target_property(_catch_defs Catch2 INTERFACE_COMPILE_DEFINITIONS)
    if(NOT _catch_defs MATCHES "CATCH_CONFIG_NO_MSVC_UMUL128")
      target_compile_definitions(Catch2 PUBLIC CATCH_CONFIG_NO_MSVC_UMUL128)
    endif()
  endif()
  list(APPEND CMAKE_MODULE_PATH ${Catch2_SOURCE_DIR}/extras
                                ${catch2_SOURCE_DIR}/extras)

  enable_testing()
  add_subdirectory(test)
endif()
