# Catch2 v3 is brought in by the parent CMakeLists via FetchContent.

# Warning flags for every test target in this directory. Directory scope is
# safe here: Catch2 comes from the parent's FetchContent, so everything
# declared below is our own code.
if(MSVC)
  add_compile_options(/W4 /wd4100 /wd4456 /wd4457 /wd4458 /wd4459 /utf-8 /permissive-)
  add_compile_definitions(NOMINMAX WIN32_LEAN_AND_MEAN
                          _CRT_SECURE_NO_WARNINGS _CRT_NONSTDC_NO_WARNINGS)
elseif(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
  # -Wno-missing-field-initializers: see the note in the parent CMakeLists —
  # the tests build ChatMessage the same brace-init way the sources do.
  add_compile_options(-Wall -Wextra -Wpedantic -Wno-unused-parameter
                      -Wno-missing-field-initializers)
endif()
include(Catch)

add_executable(test_plugin_handshake test_plugin_handshake.cpp)
target_link_libraries(test_plugin_handshake
  PRIVATE y_llm_bridge_core Catch2::Catch2WithMain)
target_include_directories(test_plugin_handshake PRIVATE
  ${PROJECT_SOURCE_DIR}/include
)
catch_discover_tests(test_plugin_handshake)

add_executable(test_config test_config.cpp)
target_link_libraries(test_config
  PRIVATE y_llm_bridge_core Catch2::Catch2WithMain)
target_include_directories(test_config PRIVATE
  ${PROJECT_SOURCE_DIR}/include
)
catch_discover_tests(test_config)

# Step 9 — ConversationStore (no external deps).
add_executable(test_conversation_store test_conversation_store.cpp)
target_link_libraries(test_conversation_store
  PRIVATE y_llm_bridge_core Catch2::Catch2WithMain)
target_include_directories(test_conversation_store PRIVATE
  ${PROJECT_SOURCE_DIR}/include
)
catch_discover_tests(test_conversation_store)

# Step 9 — SkillChat with mocked LlmClient (no live HTTP).
add_executable(test_skill_chat test_skill_chat.cpp)
target_link_libraries(test_skill_chat
  PRIVATE y_llm_bridge_core Catch2::Catch2WithMain)
target_include_directories(test_skill_chat PRIVATE
  ${PROJECT_SOURCE_DIR}/include
)
catch_discover_tests(test_skill_chat)

# Step 9 — LlmClient against an in-process mock HTTP/1.1 server.
add_executable(test_llm_client test_llm_client.cpp)
target_link_libraries(test_llm_client
  PRIVATE y_llm_bridge_core Catch2::Catch2WithMain)
target_include_directories(test_llm_client PRIVATE
  ${PROJECT_SOURCE_DIR}/include
)
catch_discover_tests(test_llm_client)

# FIFO admission gate (max_in_flight) — uses a small multi-connection
# mock HTTP server to observe peak concurrency at the server side.
add_executable(test_llm_throttle test_llm_throttle.cpp)
target_link_libraries(test_llm_throttle
  PRIVATE y_llm_bridge_core Catch2::Catch2WithMain)
target_include_directories(test_llm_throttle PRIVATE
  ${PROJECT_SOURCE_DIR}/include
)
catch_discover_tests(test_llm_throttle)

# Step 10 — UrlFetcher: static helpers + live fetch against loopback.
add_executable(test_url_fetcher test_url_fetcher.cpp)
target_link_libraries(test_url_fetcher
  PRIVATE y_llm_bridge_core Catch2::Catch2WithMain)
target_include_directories(test_url_fetcher PRIVATE
  ${PROJECT_SOURCE_DIR}/include
)
catch_discover_tests(test_url_fetcher)

# UTF-8 guards on tool results / fetched pages (nlohmann dump() throws on
# invalid UTF-8, which used to fail the whole turn).
add_executable(test_utf8 test_utf8.cpp)
target_link_libraries(test_utf8
  PRIVATE y_llm_bridge_core Catch2::Catch2WithMain)
target_include_directories(test_utf8 PRIVATE
  ${PROJECT_SOURCE_DIR}/include
)
catch_discover_tests(test_utf8)

# LogLine — stderr lines written whole from concurrent threads.
add_executable(test_log_line test_log_line.cpp)
target_link_libraries(test_log_line
  PRIVATE y_llm_bridge_core Catch2::Catch2WithMain)
target_include_directories(test_log_line PRIVATE
  ${PROJECT_SOURCE_DIR}/include
)
catch_discover_tests(test_log_line)

# Step 10 — SkillSummarize with mocked LlmClient + UrlFetcher.
add_executable(test_skill_summarize test_skill_summarize.cpp)
target_link_libraries(test_skill_summarize
  PRIVATE y_llm_bridge_core Catch2::Catch2WithMain)
target_include_directories(test_skill_summarize PRIVATE
  ${PROJECT_SOURCE_DIR}/include
)
catch_discover_tests(test_skill_summarize)

# Step 10 — SkillTranslate with mocked LlmClient.
add_executable(test_skill_translate test_skill_translate.cpp)
target_link_libraries(test_skill_translate
  PRIVATE y_llm_bridge_core Catch2::Catch2WithMain)
target_include_directories(test_skill_translate PRIVATE
  ${PROJECT_SOURCE_DIR}/include
)
catch_discover_tests(test_skill_translate)

# Step 10 — SkillCodeReview with mocked LlmClient.
add_executable(test_skill_code_review test_skill_code_review.cpp)
target_link_libraries(test_skill_code_review
  PRIVATE y_llm_bridge_core Catch2::Catch2WithMain)
target_include_directories(test_skill_code_review PRIVATE
  ${PROJECT_SOURCE_DIR}/include
)
catch_discover_tests(test_skill_code_review)

# Step 11 — SearxngProvider URL build + JSON parse (no network).
add_executable(test_web_search test_web_search.cpp)
target_link_libraries(test_web_search
  PRIVATE y_llm_bridge_core Catch2::Catch2WithMain)
target_include_directories(test_web_search PRIVATE
  ${PROJECT_SOURCE_DIR}/include
)
catch_discover_tests(test_web_search)

# Step 11 — SkillAgent with scripted LlmClient + fake tools.
add_executable(test_skill_agent test_skill_agent.cpp)
target_link_libraries(test_skill_agent
  PRIVATE y_llm_bridge_core Catch2::Catch2WithMain)
target_include_directories(test_skill_agent PRIVATE
  ${PROJECT_SOURCE_DIR}/include
)
catch_discover_tests(test_skill_agent)

# Step 11 — SkillClear: wipe session history across stores.
add_executable(test_skill_clear test_skill_clear.cpp)
target_link_libraries(test_skill_clear
  PRIVATE y_llm_bridge_core Catch2::Catch2WithMain)
target_include_directories(test_skill_clear PRIVATE
  ${PROJECT_SOURCE_DIR}/include
)
catch_discover_tests(test_skill_clear)

# vault_tools.json side-car loader/serializer +
# crypto-parity drift guard. VAULT_TOOLS_CRYPTO_JSON points at the checked-in
# parity fixture in the source tree so the drift test (and the hidden
# regenerator) can find it regardless of the build directory location.
add_executable(test_vault_tools test_vault_tools.cpp)
target_link_libraries(test_vault_tools
  PRIVATE y_llm_bridge_core Catch2::Catch2WithMain)
target_include_directories(test_vault_tools PRIVATE
  ${PROJECT_SOURCE_DIR}/include
)
target_compile_definitions(test_vault_tools PRIVATE
  VAULT_TOOLS_CRYPTO_JSON="${PROJECT_SOURCE_DIR}/vault_tools.crypto.json"
)
catch_discover_tests(test_vault_tools)

# McpClient + McpTool against an in-process stub MCP HTTP
# server (initialize + tools/list + tools/call round-trip, incl. net_chart
# image_b64 extraction).
add_executable(test_mcp_client test_mcp_client.cpp)
target_link_libraries(test_mcp_client
  PRIVATE y_llm_bridge_core Catch2::Catch2WithMain)
target_include_directories(test_mcp_client PRIVATE
  ${PROJECT_SOURCE_DIR}/include
)
catch_discover_tests(test_mcp_client)

# Remote MCP over Y — inherited handshake/tools/ping over the envelope
# transport, with no HTTP URL configured.
add_executable(test_y_mcp_client test_y_mcp_client.cpp)
target_link_libraries(test_y_mcp_client
  PRIVATE y_llm_bridge_core Catch2::Catch2WithMain)
target_include_directories(test_y_mcp_client PRIVATE
  ${PROJECT_SOURCE_DIR}/include)
catch_discover_tests(test_y_mcp_client)

# SSE parser + sampling/createMessage params mapping (no live HTTP).
add_executable(test_mcp_sampling test_mcp_sampling.cpp)
target_link_libraries(test_mcp_sampling
  PRIVATE y_llm_bridge_core Catch2::Catch2WithMain)
target_include_directories(test_mcp_sampling PRIVATE
  ${PROJECT_SOURCE_DIR}/include
)
catch_discover_tests(test_mcp_sampling)

add_executable(test_mcp_skill_manager test_mcp_skill_manager.cpp)
target_link_libraries(test_mcp_skill_manager
  PRIVATE y_llm_bridge_core Catch2::Catch2WithMain)
target_include_directories(test_mcp_skill_manager PRIVATE
  ${PROJECT_SOURCE_DIR}/include
)
catch_discover_tests(test_mcp_skill_manager)

# alert_sessions tool + NetAlertPump runtime recipient management (no wire
# stubs needed — list management never touches mcp/llm/plugin).
add_executable(test_alert_sessions_tool test_alert_sessions_tool.cpp)
target_link_libraries(test_alert_sessions_tool
  PRIVATE y_llm_bridge_core Catch2::Catch2WithMain)
target_include_directories(test_alert_sessions_tool PRIVATE
  ${PROJECT_SOURCE_DIR}/include
)
catch_discover_tests(test_alert_sessions_tool)

# NetAlertPump critical-alert analysis (fake MCP + model; no daemon needed).
add_executable(test_net_alert_pump test_net_alert_pump.cpp)
target_link_libraries(test_net_alert_pump
  PRIVATE y_llm_bridge_core Catch2::Catch2WithMain)
target_include_directories(test_net_alert_pump PRIVATE
  ${PROJECT_SOURCE_DIR}/include
)
catch_discover_tests(test_net_alert_pump)

# Windows: the UTF-8 code-page manifest on every test executable, like the
# bridge itself (test_support.h writes UTF-8 paths).
if(WIN32)
  get_property(_bridge_test_targets DIRECTORY PROPERTY BUILDSYSTEM_TARGETS)
  foreach(_tgt IN LISTS _bridge_test_targets)
    get_target_property(_type ${_tgt} TYPE)
    if(_type STREQUAL "EXECUTABLE")
      bridge_utf8_manifest(${_tgt})
    endif()
  endforeach()
endif()
