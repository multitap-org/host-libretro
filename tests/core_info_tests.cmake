# The test cores, the content they load, and every test that runs libretro_core_info
# on them (included by CMakeLists.txt; defines test_core and TEST_CORE_ERRORS first).

# MODULE = a plugin loaded with dlopen/LoadLibrary, like a real core.
add_library(test_core MODULE tests/test_core.cpp)
target_link_libraries(test_core PRIVATE libretro_api)
target_include_directories(test_core PRIVATE src)   # libretro_extensions.h, as a core would carry it
set_target_properties(test_core PROPERTIES PREFIX "" OUTPUT_NAME "test_core_libretro")
multitap_set_project_flags(test_core)

# Same core without retro_run: the host must refuse it.
add_library(test_core_missing_symbol MODULE tests/test_core.cpp)
target_link_libraries(test_core_missing_symbol PRIVATE libretro_api)
target_include_directories(test_core_missing_symbol PRIVATE src)
target_compile_definitions(test_core_missing_symbol PRIVATE TEST_CORE_OMIT_RUN=1)
set_target_properties(test_core_missing_symbol PROPERTIES PREFIX "" OUTPUT_NAME "test_core_missing_symbol_libretro")
multitap_set_project_flags(test_core_missing_symbol)

# Same core reporting another libretro API version: the host must refuse it too.
add_library(test_core_api_version MODULE tests/test_core.cpp)
target_link_libraries(test_core_api_version PRIVATE libretro_api)
target_include_directories(test_core_api_version PRIVATE src)
target_compile_definitions(test_core_api_version PRIVATE TEST_CORE_API_VERSION=0)
set_target_properties(test_core_api_version PROPERTIES PREFIX "" OUTPUT_NAME "test_core_api_version_libretro")
multitap_set_project_flags(test_core_api_version)

set(TEST_CONTENT_GOOD "${CMAKE_CURRENT_BINARY_DIR}/test_content_good.bin")
set(TEST_CONTENT_BAD  "${CMAKE_CURRENT_BINARY_DIR}/test_content_bad.bin")
file(WRITE "${TEST_CONTENT_GOOD}" "MULTITAP test content\n")
file(WRITE "${TEST_CONTENT_BAD}"  "not the right marker\n")

# Anything in this list appearing in the output fails a test, whatever the exit code.
set(TEST_CORE_ERRORS "XRGB8888 refused|host accepted an invalid pixel format|host accepted GET_CAN_DUPE with NULL data|GET_INPUT_BITMASKS[^\n]*REJECTED|no current instance|ERROR: AddressSanitizer|ERROR: LeakSanitizer|runtime error:")

add_test(NAME host_libretro_no_game
         COMMAND libretro_core_info --system /tmp $<TARGET_FILE:test_core>)
set_tests_properties(host_libretro_no_game PROPERTIES FAIL_REGULAR_EXPRESSION "${TEST_CORE_ERRORS}")

# Multitap's run-ahead extension: the test core offers 3 frames; asked
# for 5, it gets 3 (never more than it offered).
add_test(NAME host_libretro_run_ahead
         COMMAND libretro_core_info --frames 3 --run-ahead 5 $<TARGET_FILE:test_core>)
set_tests_properties(host_libretro_run_ahead PROPERTIES
    PASS_REGULAR_EXPRESSION "run-ahead offered: the frontend drives it.*run-ahead frames: 3"
    FAIL_REGULAR_EXPRESSION "${TEST_CORE_ERRORS}")

# Multitap's port adapters extension (TEST_CORE_PORT_ADAPTERS=1: the test
# core offers a tap on ports 1 and 2 and a two-port four score on port 1;
# its games suggest a tap on port 2). Players are numbered in order.
add_test(NAME host_libretro_adapters_none
         COMMAND libretro_core_info $<TARGET_FILE:test_core>)
add_test(NAME host_libretro_adapters_auto
         COMMAND libretro_core_info --adapter 1=auto --adapter 2=auto $<TARGET_FILE:test_core>)
add_test(NAME host_libretro_adapters_four_score
         COMMAND libretro_core_info --adapter 1=2 --adapter 2=1 $<TARGET_FILE:test_core>)
add_test(NAME host_libretro_adapters_two_taps
         COMMAND libretro_core_info --adapter 1=1 --adapter 2=1 $<TARGET_FILE:test_core>)
set_tests_properties(host_libretro_adapters_none PROPERTIES ENVIRONMENT "TEST_CORE_PORT_ADAPTERS=1"
    PASS_REGULAR_EXPRESSION "port adapters: driven by the frontend.*adapters: 1=0@0 2=0@1.*port 1 device 1"
    FAIL_REGULAR_EXPRESSION "${TEST_CORE_ERRORS}|port [2-7] device")
set_tests_properties(host_libretro_adapters_auto PROPERTIES ENVIRONMENT "TEST_CORE_PORT_ADAPTERS=1"
    PASS_REGULAR_EXPRESSION "adapters: 1=0@0 2=1@1.*port 4 device 1"
    FAIL_REGULAR_EXPRESSION "${TEST_CORE_ERRORS}|port [5-7] device")
set_tests_properties(host_libretro_adapters_four_score PROPERTIES ENVIRONMENT "TEST_CORE_PORT_ADAPTERS=1"
    PASS_REGULAR_EXPRESSION "adapters: 1=2@0 2=taken.*port 3 device 1"
    FAIL_REGULAR_EXPRESSION "${TEST_CORE_ERRORS}|port [4-7] device")
set_tests_properties(host_libretro_adapters_two_taps PROPERTIES ENVIRONMENT "TEST_CORE_PORT_ADAPTERS=1"
    PASS_REGULAR_EXPRESSION "adapters: 1=1@0 2=1@4.*port 7 device 1"
    FAIL_REGULAR_EXPRESSION "${TEST_CORE_ERRORS}")

# Multitap's text input extension: the test core asks for the keyboard,
# then for a name; the answer (or the cancel) reaches its done callback.
add_test(NAME host_libretro_text_input
         COMMAND libretro_core_info --frames 3 --text-answer ZELDA $<TARGET_FILE:test_core>)
set_tests_properties(host_libretro_text_input PROPERTIES
    PASS_REGULAR_EXPRESSION "text input KEYS: taken.*text input TEXT: taken.*text input answer: ZELDA"
    FAIL_REGULAR_EXPRESSION "${TEST_CORE_ERRORS}")
add_test(NAME host_libretro_text_input_cancel
         COMMAND libretro_core_info --frames 3 --text-cancel $<TARGET_FILE:test_core>)
set_tests_properties(host_libretro_text_input_cancel PROPERTIES
    PASS_REGULAR_EXPRESSION "text input TEXT: taken.*text input cancelled"
    FAIL_REGULAR_EXPRESSION "${TEST_CORE_ERRORS}")

add_test(NAME host_libretro_content_from_memory
         COMMAND libretro_core_info $<TARGET_FILE:test_core> "${TEST_CONTENT_GOOD}")
set_tests_properties(host_libretro_content_from_memory PROPERTIES FAIL_REGULAR_EXPRESSION "${TEST_CORE_ERRORS}")

# The core rejects this content: the tool must exit non-zero and still unload cleanly.
add_test(NAME host_libretro_content_rejected
         COMMAND libretro_core_info $<TARGET_FILE:test_core> "${TEST_CONTENT_BAD}")
set_tests_properties(host_libretro_content_rejected PROPERTIES WILL_FAIL TRUE)

add_test(NAME host_libretro_missing_content_file
         COMMAND libretro_core_info $<TARGET_FILE:test_core> "${CMAKE_CURRENT_BINARY_DIR}/does_not_exist.bin")
set_tests_properties(host_libretro_missing_content_file PROPERTIES WILL_FAIL TRUE)

add_test(NAME host_libretro_missing_symbol
         COMMAND libretro_core_info $<TARGET_FILE:test_core_missing_symbol>)
set_tests_properties(host_libretro_missing_symbol PROPERTIES PASS_REGULAR_EXPRESSION "does not export retro_run")

# A handled command sent with NULL data must be refused and logged, not crash.
add_test(NAME host_libretro_null_data_refused
         COMMAND libretro_core_info $<TARGET_FILE:test_core>)
set_tests_properties(host_libretro_null_data_refused PROPERTIES PASS_REGULAR_EXPRESSION "GET_CAN_DUPE[^\n]*REJECTED[^\n]*NULL data")

# GET_TARGET_SAMPLE_RATE: answered with the configured rate, not answered without one.
add_test(NAME host_libretro_target_sample_rate
         COMMAND libretro_core_info --sample-rate 48000 $<TARGET_FILE:test_core>)
set_tests_properties(host_libretro_target_sample_rate PROPERTIES
                     PASS_REGULAR_EXPRESSION "target sample rate: 48000"
                     FAIL_REGULAR_EXPRESSION "${TEST_CORE_ERRORS}")
add_test(NAME host_libretro_target_sample_rate_unset
         COMMAND libretro_core_info $<TARGET_FILE:test_core>)
set_tests_properties(host_libretro_target_sample_rate_unset PROPERTIES
                     PASS_REGULAR_EXPRESSION "target sample rate: not answered"
                     FAIL_REGULAR_EXPRESSION "${TEST_CORE_ERRORS}")

add_test(NAME host_libretro_missing_core_file
         COMMAND libretro_core_info "${CMAKE_CURRENT_BINARY_DIR}/no_such_core.so")
set_tests_properties(host_libretro_missing_core_file PROPERTIES WILL_FAIL TRUE)

# Peeking: what a core says about itself without retro_init.
add_test(NAME host_libretro_peek_test_core
         COMMAND libretro_core_info --peek $<TARGET_FILE:test_core> "some/dir.v2/GAME.BIN")
set_tests_properties(host_libretro_peek_test_core PROPERTIES
    PASS_REGULAR_EXPRESSION "name \"multitap test core\".*extensions \"bin\\|txt\".*no game yes.*1 core options \\(API v0\\).*Peek: accepts some/dir\\.v2/GAME\\.BIN"
    FAIL_REGULAR_EXPRESSION "${TEST_CORE_ERRORS}|REJECTED|retro_init")

add_test(NAME host_libretro_peek_wrong_extension
         COMMAND libretro_core_info --peek $<TARGET_FILE:test_core> "game.sfc")
set_tests_properties(host_libretro_peek_wrong_extension PROPERTIES
    PASS_REGULAR_EXPRESSION "Peek: does NOT accept game\\.sfc")

add_test(NAME host_libretro_peek_missing_symbol
         COMMAND libretro_core_info --peek $<TARGET_FILE:test_core_missing_symbol>)
set_tests_properties(host_libretro_peek_missing_symbol PROPERTIES
    PASS_REGULAR_EXPRESSION "Peek: not a usable libretro core")

# Subsystems: the test core's "testlink" (cart A required, from memory;
# cart B optional, by path), seen by peeking, and an entry without an
# ident dropped.
add_test(NAME host_libretro_peek_subsystems
         COMMAND libretro_core_info --peek $<TARGET_FILE:test_core>)
set_tests_properties(host_libretro_peek_subsystems PROPERTIES
    PASS_REGULAR_EXPRESSION "Subsystem \"No Ident\": no usable ident, dropped.*Subsystems: 1.*Subsystem testlink \"Test Link\" id 16: \"Test Cart A\" \\(bin, required, from memory, memory \\.sava 0x100\\) \\+ \"Test Cart B\" \\(bin\\|txt, optional, by path, memory \\.savb 0x101\\)"
    FAIL_REGULAR_EXPRESSION "${TEST_CORE_ERRORS}|retro_init")

add_test(NAME host_libretro_subsystem_two_files
         COMMAND libretro_core_info --frames 1 --subsystem testlink $<TARGET_FILE:test_core>
                 "${TEST_CONTENT_GOOD}" "${TEST_CONTENT_GOOD}")
set_tests_properties(host_libretro_subsystem_two_files PROPERTIES
    PASS_REGULAR_EXPRESSION "Starting subsystem testlink.*special: testlink, cart A [0-9]+ bytes, cart B [^\n]*test_content_good\\.bin.*special: cart A save new"
    FAIL_REGULAR_EXPRESSION "${TEST_CORE_ERRORS}")

add_test(NAME host_libretro_subsystem_optional_left_out
         COMMAND libretro_core_info --frames 1 --subsystem testlink $<TARGET_FILE:test_core> "${TEST_CONTENT_GOOD}" none)
set_tests_properties(host_libretro_subsystem_optional_left_out PROPERTIES
    PASS_REGULAR_EXPRESSION "\"Test Cart B\" left out.*special: testlink, cart A [0-9]+ bytes, cart B left out"
    FAIL_REGULAR_EXPRESSION "${TEST_CORE_ERRORS}")

# Refused before the core is asked: a required file left out, an unknown
# subsystem, the wrong number of files. And content the core rejects.
add_test(NAME host_libretro_subsystem_required_missing
         COMMAND libretro_core_info --subsystem testlink $<TARGET_FILE:test_core> none "${TEST_CONTENT_GOOD}")
set_tests_properties(host_libretro_subsystem_required_missing PROPERTIES
    PASS_REGULAR_EXPRESSION "\"Test Cart A\" is required"
    FAIL_REGULAR_EXPRESSION "Starting subsystem")

add_test(NAME host_libretro_subsystem_unknown
         COMMAND libretro_core_info --subsystem sgb $<TARGET_FILE:test_core> "${TEST_CONTENT_GOOD}")
set_tests_properties(host_libretro_subsystem_unknown PROPERTIES
    PASS_REGULAR_EXPRESSION "Subsystem sgb: the core has no such subsystem")

add_test(NAME host_libretro_subsystem_file_count
         COMMAND libretro_core_info --subsystem testlink $<TARGET_FILE:test_core> "${TEST_CONTENT_GOOD}")
set_tests_properties(host_libretro_subsystem_file_count PROPERTIES
    PASS_REGULAR_EXPRESSION "Subsystem testlink: 1 content files given, it takes 2")

add_test(NAME host_libretro_subsystem_rejected
         COMMAND libretro_core_info --subsystem testlink $<TARGET_FILE:test_core> "${TEST_CONTENT_BAD}" none)
set_tests_properties(host_libretro_subsystem_rejected PROPERTIES WILL_FAIL TRUE)

# Each file's own save memory, named after that file: written on unload,
# back on the next run (the core says "restored" on its first frame).
set(SUBSYSTEM_DIR "${CMAKE_CURRENT_BINARY_DIR}/subsystem-test")
add_test(NAME host_libretro_subsystem_clean COMMAND ${CMAKE_COMMAND} -E rm -rf "${SUBSYSTEM_DIR}")
set_tests_properties(host_libretro_subsystem_clean PROPERTIES FIXTURES_SETUP subsystem_clean)

add_test(NAME host_libretro_subsystem_memory_first_run
         COMMAND libretro_core_info --data-dir "${SUBSYSTEM_DIR}" --frames 1 --subsystem testlink
                 $<TARGET_FILE:test_core> "${TEST_CONTENT_GOOD}" none)
set_tests_properties(host_libretro_subsystem_memory_first_run PROPERTIES
    FIXTURES_REQUIRED subsystem_clean
    FIXTURES_SETUP subsystem_written
    PASS_REGULAR_EXPRESSION "Test Cart A \\.sava: 32 bytes, no [^\n]*test_core/test_content_good\\.sava yet.*cart A save new.*Test Cart A \\.sava: wrote 32 bytes"
    FAIL_REGULAR_EXPRESSION "${TEST_CORE_ERRORS}|savb")

add_test(NAME host_libretro_subsystem_memory_reload
         COMMAND libretro_core_info --data-dir "${SUBSYSTEM_DIR}" --frames 1 --subsystem testlink
                 $<TARGET_FILE:test_core> "${TEST_CONTENT_GOOD}" "${TEST_CONTENT_BAD}")
set_tests_properties(host_libretro_subsystem_memory_reload PROPERTIES
    FIXTURES_REQUIRED subsystem_written
    PASS_REGULAR_EXPRESSION "Test Cart A \\.sava: loaded 32 bytes.*Test Cart B \\.savb: 8 bytes, no [^\n]*test_content_bad\\.savb yet.*cart A save restored"
    FAIL_REGULAR_EXPRESSION "${TEST_CORE_ERRORS}")

# Our test core declares its option with SET_VARIABLES: keeps the oldest format covered end to end.
add_test(NAME host_libretro_options_v0_test_core
         COMMAND libretro_core_info $<TARGET_FILE:test_core>)
set_tests_properties(host_libretro_options_v0_test_core PROPERTIES
    PASS_REGULAR_EXPRESSION "Option test_core_speed = normal \\(normal\\|fast\\)"
    FAIL_REGULAR_EXPRESSION "${TEST_CORE_ERRORS}")
