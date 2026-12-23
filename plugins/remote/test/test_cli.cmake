# Script mode (-P) does not inherit the project's policies; without this, older
# CMake applies OLD CMP0054 and dereferences quoted "error" in comparisons.
cmake_minimum_required(VERSION 3.19)

# Exercise the executable's help and argument parsing without a daemon or phone.
# Clearing the parent socket prevents invalid client invocations from contacting
# a real run when the suite itself is launched inside yagent run.
function(invoke expected_exit)
    execute_process(
        COMMAND "${CMAKE_COMMAND}" -E env "YRUN_SOCKET=" "YAGENTD_PLUGIN_SOCKET="
                "${YRUN}" ${ARGN}
        RESULT_VARIABLE code OUTPUT_VARIABLE output ERROR_VARIABLE diagnostic
        TIMEOUT 5)
    if(NOT "${code}" STREQUAL "${expected_exit}")
        message(FATAL_ERROR "${ARGN}: exit ${code}, expected ${expected_exit}\n${output}${diagnostic}")
    endif()
    set(output "${output}" PARENT_SCOPE)
    set(diagnostic "${diagnostic}" PARENT_SCOPE)
endfunction()

function(expect_help)
    invoke(0 ${ARGN})
    if(output STREQUAL "" OR NOT diagnostic STREQUAL "")
        message(FATAL_ERROR "${ARGN}: help must go to stdout without diagnostics\n${output}${diagnostic}")
    endif()
endfunction()

foreach(flag --help -h help)
    expect_help(${flag})
endforeach()
foreach(command run ask notify mcp hook replay check-profile)
    foreach(flag --help -h)
        expect_help(${command} ${flag})
    endforeach()
    expect_help(help ${command})
endforeach()
expect_help(ask question --help)
expect_help(notify message -h)
expect_help(run --name example --help)

function(expect_error code fragment)
    invoke(${code} ${ARGN})
    if(NOT output STREQUAL "" OR NOT diagnostic MATCHES "${fragment}")
        message(FATAL_ERROR "${ARGN}: expected stderr containing '${fragment}'\n${output}${diagnostic}")
    endif()
endfunction()

function(expect_json_error code fragment)
    invoke(${code} ${ARGN})
    string(JSON status GET "${output}" status)
    string(JSON error GET "${output}" error)
    if(NOT diagnostic STREQUAL "" OR NOT error MATCHES "${fragment}")
        message(FATAL_ERROR "${ARGN}: expected a JSON error containing '${fragment}'\n${output}${diagnostic}")
    endif()
    if(code EQUAL 64 AND NOT status STREQUAL "error")
        message(FATAL_ERROR "${ARGN}: usage error must retain its JSON status\n${output}")
    endif()
endfunction()

expect_error(64 "unknown command" nonexistent)
expect_error(64 "--help" help nonexistent)
expect_error(64 "requires a value" run --mode)
expect_error(64 "positive integer" run --messages-per-minute 4294967296)
expect_error(64 "positive integer" run --prompt-budget-bytes 0)
expect_error(64 "positive integer" run --run-budget-bytes 0)
expect_error(64 "file descriptor" run --token-fd 4294967296)
# --help after the command separator belongs to the child, not the wrapper.
expect_error(5 "no agent token" run --name example --sessions example -- sh --help)
foreach(command ask notify)
    expect_json_error(64 "requires a value" ${command} message --agent)
    expect_json_error(64 "requires a value" ${command} message --priority)
    expect_json_error(64 "requires a value" ${command} message --sessions)
    expect_json_error(64 "requires --agent" ${command} message --sessions example)
    expect_json_error(64 "--one-off requires" ${command} message --one-off)
    expect_json_error(64 "--one-off requires" ${command} message --one-off --agent example)
    expect_json_error(64 "unknown option" ${command} --bogus)
    # Literal help text after -- must be treated as a question/message.
    expect_json_error(5 "no agent" ${command} -- --help)
    expect_json_error(5 "no agent" ${command} -- -h)
endforeach()
expect_json_error(64 "question is required" ask)
expect_json_error(64 "message is required" notify)
expect_json_error(64 "5-7200 seconds" ask question --timeout 0)
expect_json_error(64 "requires a value" ask question --subject)
expect_json_error(64 "1-64 bytes" ask question --subject 12345678901234567890123456789012345678901234567890123456789012345)
expect_error(64 "requires a value" replay --profile)
expect_error(64 "requires a value" replay --cols)
expect_error(64 "one recording file" replay first second)
expect_error(64 "recording file is required" replay)
expect_error(64 "one profile name or path" check-profile)
expect_error(64 "one profile name or path" check-profile generic extra)
expect_error(0 "requires a value" hook --text)
# Invalid filters must stop parsing, before reading stdin or forwarding an event.
expect_error(0 "FIELD=VALUE" hook --text message --when invalid)
expect_error(0 "FIELD=VALUE" hook --text message --skip-prefix "input-messages.0=")
expect_error(0 "unknown option" hook --text message --bogus)
expect_error(0 "one JSON event" hook --text message "{}" "{}")

message(STATUS "y-run CLI help and argument checks passed")
