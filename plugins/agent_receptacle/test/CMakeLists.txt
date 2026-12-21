# Catch2 v3 is brought in by the parent CMakeLists via FetchContent.

# Warning flags for every test target in this directory. Directory scope is
# safe here: Catch2 comes from the parent's FetchContent, so everything
# declared below is our own code.
if(MSVC)
  add_compile_options(/W4 /wd4100 /wd4456 /wd4457 /wd4458 /wd4459 /utf-8 /permissive-)
  add_compile_definitions(NOMINMAX WIN32_LEAN_AND_MEAN
                          _CRT_SECURE_NO_WARNINGS _CRT_NONSTDC_NO_WARNINGS)
elseif(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
  add_compile_options(-Wall -Wextra -Wpedantic -Wno-unused-parameter)
endif()
include(Catch)

# On clean macOS builds, Catch2's default POST_BUILD discovery can kill the
# freshly linked alerts test while the build is still under load. Defer test
# enumeration to ctest time so the build step stays stable.
set(RECEPT_DISCOVERY_MODE PRE_TEST)

# Target names. Stand-alone (macOS, Linux) they are the executables' names.
# The Windows workspace build (the top-level CMakeLists.txt) holds every
# component in one CMake project, where the agent already has a test_router
# and the bridge a test_config: it sets RECEPT_TEST_PREFIX, and the targets
# become recept_<name> while the executables keep their names.
if(NOT DEFINED RECEPT_TEST_PREFIX)
  set(RECEPT_TEST_PREFIX "")
endif()

# recept_test(<name> [stub]) — one Catch2 executable from <name>.cpp, linked
# against the core library, its tests discovered at ctest time.
function(recept_test name)
  set(tgt ${RECEPT_TEST_PREFIX}${name})
  add_executable(${tgt} ${name}.cpp)
  set_target_properties(${tgt} PROPERTIES OUTPUT_NAME ${name})
  target_link_libraries(${tgt}
    PRIVATE y_agent_receptacle_core Catch2::Catch2WithMain)
  target_include_directories(${tgt} PRIVATE
    ${PROJECT_SOURCE_DIR}/include)
  recept_utf8_manifest(${tgt})
  catch_discover_tests(${tgt} DISCOVERY_MODE ${RECEPT_DISCOVERY_MODE})
endfunction()

# E1 — envelope codec round-trip (JSON + CBOR + wire-format autodetect +
# base64 helper). No external services.
recept_test(test_envelope)

# E2 — CapabilityRouter + reference handlers. Pure in-process; no plugin
# socket, no daemon.
recept_test(test_router)

# E3 — PolicyEngine (allowlist intersection, TTL gate, approval round-trip).
recept_test(test_policy)

# E4 — config loader (file parsing + defaults + error reporting).
recept_test(test_config)

# C — mcp.call handler. Needs a stub MCP server it can spawn over stdio.
set(stub ${RECEPT_TEST_PREFIX}mcp_stub_server)
add_executable(${stub} mcp_stub_server.cpp)
set_target_properties(${stub} PROPERTIES OUTPUT_NAME mcp_stub_server)
target_link_libraries(${stub} PRIVATE nlohmann_json::nlohmann_json)
recept_utf8_manifest(${stub})

recept_test(test_mcp)
target_compile_definitions(${RECEPT_TEST_PREFIX}test_mcp PRIVATE
  MCP_STUB_SERVER_PATH="$<TARGET_FILE:${stub}>")
add_dependencies(${RECEPT_TEST_PREFIX}test_mcp ${stub})

# P0 — stateful Streamable HTTP session headers, coordinated refresh, and
# shutdown lifecycle.
recept_test(test_mcp_http_session)

# P4 — server→client request envelope correlation + SSE framing.
recept_test(test_reverse_channel)

# D5 — alerts (custom.watch / custom.alerts) + SQLite store + config loader hook.
recept_test(test_alerts)

# P1 — handlers.d/ drop-in MCP handler discovery.
recept_test(test_handlers_dir)
