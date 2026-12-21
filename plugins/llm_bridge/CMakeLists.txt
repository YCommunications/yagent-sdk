cmake_minimum_required(VERSION 3.19)

# The prebuilt macOS binaries run on macOS 14 or later. Set before project(),
# where the toolchain reads it; a -DCMAKE_OSX_DEPLOYMENT_TARGET wins. The
# build scripts also make them universal (arm64 + x86_64): build.sh.
if(CMAKE_HOST_APPLE AND NOT CMAKE_OSX_DEPLOYMENT_TARGET)
  set(CMAKE_OSX_DEPLOYMENT_TARGET "14.0" CACHE STRING "Minimum macOS version" FORCE)
endif()

project(y_llm_bridge LANGUAGES CXX)

# Windows: the static C runtime, so the bridge runs on a machine with no
# Visual C++ redistributable installed. Set before any target is declared; a
# -DCMAKE_MSVC_RUNTIME_LIBRARY (or the workspace CMakeLists.txt) wins.
if(MSVC AND NOT CMAKE_MSVC_RUNTIME_LIBRARY)
  set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endif()

# C++20 to match the daemon-side protocol implementation. The vendored codec
# already uses C++20-flavoured code.
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Use modern FetchContent behavior: timestamp extracted files at extraction
# time so rebuilds correctly detect URL changes. Without this, CMake 3.24+
# emits a noisy dev warning on every reconfigure.
if(POLICY CMP0135)
  cmake_policy(SET CMP0135 NEW)
endif()

# ---------------------------------------------------------------------------
# Bridge source layout.
# ---------------------------------------------------------------------------
set(BRIDGE_SRC_DIR ${CMAKE_CURRENT_SOURCE_DIR}/src)
set(BRIDGE_INC_DIR ${CMAKE_CURRENT_SOURCE_DIR}/include)

# ---------------------------------------------------------------------------
# Shared plugin SDK. There is exactly ONE copy of each SDK file in the tree —
# plugin_proto.{h,cpp} (CBOR codec + protocol vocabulary), plugin_ipc.{h,cpp}
# (length-prefix framing, socket path) and plugin_util.{h,cpp} (base64, SSE
# reassembly). This CMakeLists is invoked from two possible layouts:
#
#   1. Source tree:    desktop/plugins/llm_bridge/  →  ../include, ../src
#   2. Release archive: dist/<plat>/plugins/llm_bridge/  →  ../../sdk/cpp/{include,src}
#
# Override with -DPLUGIN_SDK_DIR=/abs/path if the defaults don't apply.
# PLUGIN_SDK_DIR must contain all six files; the probe requires all of them so
# a partial or stale SDK directory fails at configure time, not at link time.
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
message(STATUS "y-llm-bridge: using plugin SDK at ${PLUGIN_SDK_DIR}")

# Compiled into every plugin and into the daemon, so the codec, the framing
# and the payload helpers are literally the same object code on both ends.
set(PLUGIN_SDK_SOURCES
  ${PLUGIN_SDK_DIR}/src/plugin_proto.cpp
  ${PLUGIN_SDK_DIR}/src/plugin_ipc.cpp
  ${PLUGIN_SDK_DIR}/src/plugin_util.cpp
)

# ---------------------------------------------------------------------------
# nlohmann/json — for parsing y-llm-bridge.json on startup.
#
# Resolution order:
#   1. find_package(nlohmann_json) — picks up a Homebrew / system install
#      (instant; no network).
#   2. Otherwise FetchContent against the upstream release tarball
#      (~1 MB download, vs ~100 MB for a git clone of the full history).
#
# `FETCHCONTENT_UPDATES_DISCONNECTED` skips the per-reconfigure update
# step once a download is cached. Pass
# `-DFETCHCONTENT_UPDATES_DISCONNECTED=OFF` to force a refresh.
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
  message(STATUS "y-llm-bridge: nlohmann_json not found locally — "
                 "fetching v3.11.3 tarball")
  FetchContent_Declare(
    json
    URL      https://github.com/nlohmann/json/releases/download/v3.11.3/json.tar.xz
    URL_HASH SHA256=d6c65aca6b1ed68e7a182f4757257b107ae403032760ed6ef121c9d55e81757d
  )
  FetchContent_MakeAvailable(json)
else()
  message(STATUS "y-llm-bridge: using system nlohmann_json "
                 "${nlohmann_json_VERSION}")
endif()

# ---------------------------------------------------------------------------
# libcurl — The /chat skill's LlmClient POSTs to
# LLM-server's /v1/chat/completions endpoint via libcurl-easy. On macOS
# the system SDK ships libcurl in /usr/lib + headers in
# $(xcrun --show-sdk-path)/usr/include/curl; on Linux distros provide
# libcurl4-openssl-dev (or equivalent). CMake's FindCURL handles both.
# ---------------------------------------------------------------------------
find_package(CURL REQUIRED)

# ---------------------------------------------------------------------------
# Bridge core static library — everything except main().
# ---------------------------------------------------------------------------
set(BRIDGE_SOURCES
  ${BRIDGE_SRC_DIR}/plugin_client.cpp
  ${PLUGIN_SDK_SOURCES}
  ${BRIDGE_SRC_DIR}/skill_echo.cpp
  ${BRIDGE_SRC_DIR}/config.cpp
  ${BRIDGE_SRC_DIR}/llm_client.cpp
  ${BRIDGE_SRC_DIR}/utf8.cpp
  ${BRIDGE_SRC_DIR}/conversation_store.cpp
  ${BRIDGE_SRC_DIR}/skill_chat.cpp
  ${BRIDGE_SRC_DIR}/url_fetcher.cpp
  ${BRIDGE_SRC_DIR}/skill_summarize.cpp
  ${BRIDGE_SRC_DIR}/skill_translate.cpp
  ${BRIDGE_SRC_DIR}/skill_code_review.cpp
  # Step 11 — /agent skill with tool use.
  ${BRIDGE_SRC_DIR}/web_search.cpp
  ${BRIDGE_SRC_DIR}/agent_tools.cpp
  ${BRIDGE_SRC_DIR}/skill_agent.cpp
  ${BRIDGE_SRC_DIR}/skill_clear.cpp
  # Analyst layer (Vault tools + envelope client).
  ${BRIDGE_SRC_DIR}/vault_client.cpp
  ${BRIDGE_SRC_DIR}/vault_tool.cpp
  # Direct MCP clients + dynamic per-server skills.
  ${BRIDGE_SRC_DIR}/mcp_client.cpp
  ${BRIDGE_SRC_DIR}/y_mcp_client.cpp
  ${BRIDGE_SRC_DIR}/mcp_tool.cpp
  ${BRIDGE_SRC_DIR}/mcp_skill_manager.cpp
  ${BRIDGE_SRC_DIR}/sampling_core.cpp
  ${BRIDGE_SRC_DIR}/y_sampling_responder.cpp
  ${BRIDGE_SRC_DIR}/mcp_sampling_receiver.cpp  # sampling/createMessage
  ${BRIDGE_SRC_DIR}/net_alert_pump.cpp     # proactive alert long-poll
  ${BRIDGE_SRC_DIR}/alert_sessions_tool.cpp # runtime alert-recipient tool
)

add_library(y_llm_bridge_core STATIC ${BRIDGE_SOURCES})
target_include_directories(y_llm_bridge_core PUBLIC
  ${BRIDGE_INC_DIR}
  ${PLUGIN_SDK_DIR}/include   # <agent/plugin_{proto,ipc,util}.h>
)
target_link_libraries(y_llm_bridge_core
  PUBLIC nlohmann_json::nlohmann_json
  PUBLIC CURL::libcurl)

# ---------------------------------------------------------------------------
# Bridge binary.
# ---------------------------------------------------------------------------
add_executable(y-llm-bridge ${BRIDGE_SRC_DIR}/main.cpp)
target_link_libraries(y-llm-bridge PRIVATE y_llm_bridge_core)

# Warning flags — same set the daemon and the receptacle use. Target-scoped
# so the FetchContent'd nlohmann_json / Catch2 below are not compiled with
# them. bridge_target_settings() is reused by test/CMakeLists.txt.
function(bridge_target_settings tgt)
  if(MSVC)
    # /wd4100 = -Wno-unused-parameter; /wd4456-4459: shadowing, which -Wall
    # -Wextra does not report either. Same set as the daemon.
    target_compile_options(${tgt} PRIVATE
      /W4 /wd4100 /wd4456 /wd4457 /wd4458 /wd4459 /utf-8 /permissive-)
    target_compile_definitions(${tgt} PRIVATE
      NOMINMAX WIN32_LEAN_AND_MEAN
      _CRT_SECURE_NO_WARNINGS _CRT_NONSTDC_NO_WARNINGS)
  elseif(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
    # -Wno-missing-field-initializers: ChatMessage is built ~50 times as
    # `{"role", content}`. Its remaining members are std::string, so leaving
    # them value-initialised to empty is exactly the intent — spelling out
    # `{}, {}, {}` at every call site would be strictly worse. Revisit if the
    # call sites move to C++20 designated initializers.
    target_compile_options(${tgt} PRIVATE
      -Wall -Wextra -Wpedantic -Wno-unused-parameter
      -Wno-missing-field-initializers)
  endif()
endfunction()

# Windows: every executable carries a manifest that makes UTF-8 the process
# code page (Windows 10 1903+), so paths, environment values and argv are
# UTF-8 in the narrow-character APIs, as on macOS and Linux. The daemon, the
# CLI and the template carry the same one.
function(bridge_utf8_manifest tgt)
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

foreach(tgt y_llm_bridge_core y-llm-bridge)
  bridge_target_settings(${tgt})
endforeach()
bridge_utf8_manifest(y-llm-bridge)

# Windows: the SDK's Win32 system libraries — Winsock for the AF_UNIX plugin
# socket, the system RNG, and the service API (plugin_ipc / plugin_util).
# libcurl comes from vcpkg (Schannel, static) and brings its own.
if(WIN32)
  target_link_libraries(y_llm_bridge_core PUBLIC ws2_32 bcrypt advapi32)
endif()

# ---------------------------------------------------------------------------
# Tests (Catch2 v3). Same resolution strategy as nlohmann_json above:
# prefer a system / Homebrew install; FetchContent the upstream release
# tarball only when nothing local is available.
# ---------------------------------------------------------------------------
option(BRIDGE_BUILD_TESTS "Build y-llm-bridge unit tests" ON)
if(BRIDGE_BUILD_TESTS)
  set(CATCH_BUILD_TESTING  OFF CACHE BOOL "" FORCE)
  set(CATCH_INSTALL_DOCS   OFF CACHE BOOL "" FORCE)
  set(CATCH_INSTALL_EXTRAS OFF CACHE BOOL "" FORCE)

  find_package(Catch2 3 QUIET)
  if(NOT Catch2_FOUND)
    message(STATUS "y-llm-bridge: Catch2 v3 not found locally — "
                   "fetching v3.5.4 tarball")
    FetchContent_Declare(
      Catch2
      URL      https://github.com/catchorg/Catch2/archive/refs/tags/v3.5.4.tar.gz
      URL_HASH SHA256=b7754b711242c167d8f60b890695347f90a1ebc95949a045385114165d606dbb
    )
    FetchContent_MakeAvailable(Catch2)
  else()
    message(STATUS "y-llm-bridge: using system Catch2 "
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
