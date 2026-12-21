cmake_minimum_required(VERSION 3.19)

# The prebuilt macOS binaries run on macOS 14 or later. Set before project(),
# where the toolchain reads it; a -DCMAKE_OSX_DEPLOYMENT_TARGET wins. The
# build scripts also make them universal (arm64 + x86_64): build.sh.
if(CMAKE_HOST_APPLE AND NOT CMAKE_OSX_DEPLOYMENT_TARGET)
  set(CMAKE_OSX_DEPLOYMENT_TARGET "14.0" CACHE STRING "Minimum macOS version" FORCE)
endif()

project(y_plugin_template LANGUAGES CXX)

# Windows: the static C runtime, so the plugin runs on a machine with no
# Visual C++ redistributable installed — like the prebuilt binaries in bin.
# Set before the target is declared; a -DCMAKE_MSVC_RUNTIME_LIBRARY wins.
if(MSVC AND NOT CMAKE_MSVC_RUNTIME_LIBRARY)
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endif()

# C++20 matches the daemon's protocol implementation.
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# ---------------------------------------------------------------------------
# Resolve the SHARED plugin SDK. The tree keeps exactly one copy of each SDK
# file — plugin_proto.{h,cpp} (CBOR codec), plugin_ipc.{h,cpp} (framing,
# socket path) and plugin_util.{h,cpp} (base64, SSE) — and this template
# compiles them straight out of it rather than carrying its own. This
# CMakeLists is invoked from two possible layouts:
#
#   1. Source tree:  plugins/template/ with the SDK in ../include, ../src
#   2. SDK package:  plugins/template/ with the SDK in ../../sdk/cpp/{include,src}
#
# If neither default applies, pass -DPLUGIN_SDK_DIR=/abs/path/to/sdk explicitly.
# PLUGIN_SDK_DIR must contain all six SDK files; the probe requires all of
# them so a partial or stale SDK directory fails at configure time.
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
message(STATUS "y-template: using plugin SDK at ${PLUGIN_SDK_DIR}")

add_executable(y-template
    src/main.cpp
    ${PLUGIN_SDK_DIR}/src/plugin_proto.cpp
    ${PLUGIN_SDK_DIR}/src/plugin_ipc.cpp
    ${PLUGIN_SDK_DIR}/src/plugin_util.cpp
)
target_include_directories(y-template PRIVATE
    ${PLUGIN_SDK_DIR}/include
)

# Threads — std::mutex on Linux pulls in pthread at link time.
find_package(Threads REQUIRED)
target_link_libraries(y-template PRIVATE Threads::Threads)

# Mild hardening for release builds. Same flags the daemon uses.
if(MSVC)
    target_compile_options(y-template PRIVATE
        /W4 /wd4100            # /wd4100 = -Wno-unused-parameter, as below.
        /wd4456 /wd4457 /wd4458 /wd4459  # shadowing: not in -Wall -Wextra either.
        /utf-8 /permissive-
    )
    target_compile_definitions(y-template PRIVATE
        NOMINMAX WIN32_LEAN_AND_MEAN
        _CRT_SECURE_NO_WARNINGS _CRT_NONSTDC_NO_WARNINGS
    )
elseif(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
    target_compile_options(y-template PRIVATE
        -Wall -Wextra -Wpedantic
        -Wno-unused-parameter   # codec is shared; matches the daemon's flags.
    )
endif()

# ---------------------------------------------------------------------------
# Windows. The SDK needs Win32 system libraries only: Winsock for the AF_UNIX
# transport (plugin_ipc), the system RNG and the service / security APIs
# (plugin_util). No package manager, no third-party code.
# ---------------------------------------------------------------------------
if(WIN32)
    target_link_libraries(y-template PRIVATE ws2_32 bcrypt advapi32)

    # A manifest that makes UTF-8 the process code page (Windows 10 1903+), so
    # paths, environment values and argv are UTF-8 in the narrow-character
    # APIs, as they are on macOS and Linux. The daemon and CLI carry the same
    # one; keep it in your own plugin.
    set(Y_UTF8_MANIFEST "${CMAKE_CURRENT_BINARY_DIR}/utf8-codepage.manifest")
    file(WRITE "${Y_UTF8_MANIFEST}"
"<?xml version=\"1.0\" encoding=\"UTF-8\" standalone=\"yes\"?>
<assembly xmlns=\"urn:schemas-microsoft-com:asm.v1\" manifestVersion=\"1.0\">
  <application xmlns=\"urn:schemas-microsoft-com:asm.v3\">
    <windowsSettings>
      <activeCodePage xmlns=\"http://schemas.microsoft.com/SMI/2019/WindowsSettings\">UTF-8</activeCodePage>
    </windowsSettings>
  </application>
</assembly>
")
    target_sources(y-template PRIVATE "${Y_UTF8_MANIFEST}")
endif()
