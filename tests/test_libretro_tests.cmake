# Headless tests with Test libretro, the interactive core (included by CMakeLists.txt when
# the frontend added the target test_libretro; uses TEST_CORE_ERRORS).

# Headless smoke test: 120 frames of Test libretro (environment page) through the host.
# Checks retro_run, video copy/conversion and the input path under the sanitizers.
add_test(NAME host_libretro_test_libretro_runs
         COMMAND libretro_core_info --frames 120 $<TARGET_FILE:test_libretro>)
set_tests_properties(host_libretro_test_libretro_runs PROPERTIES
    PASS_REGULAR_EXPRESSION "Ran 120 frames: 120 video frames \\(640x480\\)"
    FAIL_REGULAR_EXPRESSION "${TEST_CORE_ERRORS}|REJECTED")

# Controller types: Test libretro offers four per port; plugging the NES (257),
# SNES (513) and PSX DualShock (261, an ANALOG subclass) style pads into ports
# 1, 2 and 3 must bring each port's own descriptors, by the type's names.
add_test(NAME host_libretro_test_libretro_controller_types
         COMMAND libretro_core_info --device 1=257 --device 2=513 --device 3=261 --frames 10 $<TARGET_FILE:test_libretro>)
set_tests_properties(host_libretro_test_libretro_controller_types PROPERTIES
    PASS_REGULAR_EXPRESSION "SET_CONTROLLER_INFO +\\( *35\\) handled +4 port\\(s\\), 16 device type\\(s\\).*Port 1 descriptors: 8 \\(D-Pad Up, D-Pad Down, D-Pad Left, D-Pad Right, B, A, Select, Start\\).*Port 2 descriptors: 12 \\(D-Pad Up, .*, Y, X, L, R, Select, Start\\).*Port 3 descriptors: 20 \\(D-Pad Up, .*, Cross, Circle, Square, Triangle, L1, R1, L2, R2, L3, R3, Select, Start, Left Stick, Left Stick, Right Stick, Right Stick\\)"
    FAIL_REGULAR_EXPRESSION "${TEST_CORE_ERRORS}|REJECTED")

# Core options through each API Test libretro can pick (it follows the version
# we report), then a width change at runtime: the core must re-read its
# options, send SET_GEOMETRY and produce 720x480 frames.
foreach(_version 2 1 0)
    add_test(NAME host_libretro_test_libretro_options_v${_version}
             COMMAND libretro_core_info --options-version ${_version} --frames 10
                     --set libretro_test_width=720 $<TARGET_FILE:test_libretro>)
    set_tests_properties(host_libretro_test_libretro_options_v${_version} PROPERTIES
        PASS_REGULAR_EXPRESSION "Options: 5 declared with API v${_version}.*Option libretro_test_width = 640 \\(640\\|720\\).*SET_GEOMETRY +\\( *37\\) handled +720x480.*Ran 10 frames: 10 video frames \\(720x480\\)"
        FAIL_REGULAR_EXPRESSION "${TEST_CORE_ERRORS}|REJECTED")
endforeach()

# Saved core option values: applied when the core declares the option,
# so the core reads them from its first GET_VARIABLE (720 wide from the
# first frame, no SET_GEOMETRY). An invalid saved value is skipped
# with a warning and the default applies.
add_test(NAME host_libretro_test_libretro_saved_options
         COMMAND libretro_core_info --frames 5 --saved libretro_test_width=720
                 --saved libretro_test_height=999 $<TARGET_FILE:test_libretro>)
set_tests_properties(host_libretro_test_libretro_saved_options PROPERTIES
    PASS_REGULAR_EXPRESSION "Saved value \"999\" for core option libretro_test_height is not one of its values.*Option libretro_test_width = 720 .*Option libretro_test_height = 480 .*Ran 5 frames: 5 video frames \\(720x480\\)"
    FAIL_REGULAR_EXPRESSION "${TEST_CORE_ERRORS}|REJECTED|SET_GEOMETRY")

# Sample rate option at runtime: SET_SYSTEM_AV_INFO with the new rate, and
# 32000 / 60 = 533.3 frames per run must add up to exactly one second of
# audio in 60 frames (the core carries the fraction; one frame of slack
# for rounding).
add_test(NAME host_libretro_test_libretro_sample_rate
         COMMAND libretro_core_info --frames 60 --set libretro_test_sample_rate=32000
                 $<TARGET_FILE:test_libretro>)
set_tests_properties(host_libretro_test_libretro_sample_rate PROPERTIES
    PASS_REGULAR_EXPRESSION "48000 Hz -> 640x480 @ 60 fps, 32000 Hz, SET_SYSTEM_AV_INFO accepted.*Ran 60 frames: 60 video frames \\(640x480\\), 0 duplicates, 0 video errors, 3(1999|2000) audio frames"
    FAIL_REGULAR_EXPRESSION "${TEST_CORE_ERRORS}|REJECTED")

# Save RAM: the host writes it on unload and loads it back on the next run.
# Test libretro exposes a 60-byte block; untouched, the core reports it as "empty".
set(SRAM_DIR "${CMAKE_CURRENT_BINARY_DIR}/sram-test")
add_test(NAME host_libretro_sram_clean COMMAND ${CMAKE_COMMAND} -E rm -rf "${SRAM_DIR}")
set_tests_properties(host_libretro_sram_clean PROPERTIES FIXTURES_SETUP sram_clean)

add_test(NAME host_libretro_sram_first_run
         COMMAND libretro_core_info --data-dir "${SRAM_DIR}" --frames 2 $<TARGET_FILE:test_libretro>)
set_tests_properties(host_libretro_sram_first_run PROPERTIES
    FIXTURES_REQUIRED sram_clean
    FIXTURES_SETUP sram_written
    PASS_REGULAR_EXPRESSION "SRAM: 60 bytes, no [^\n]*test\\.srm yet.*SRAM: wrote 60 bytes"
    FAIL_REGULAR_EXPRESSION "${TEST_CORE_ERRORS}|REJECTED")

add_test(NAME host_libretro_sram_reload
         COMMAND libretro_core_info --data-dir "${SRAM_DIR}" --frames 2 $<TARGET_FILE:test_libretro>)
set_tests_properties(host_libretro_sram_reload PROPERTIES
    FIXTURES_REQUIRED sram_written
    PASS_REGULAR_EXPRESSION "SRAM: loaded 60 bytes.*save RAM: empty"
    FAIL_REGULAR_EXPRESSION "${TEST_CORE_ERRORS}|REJECTED|CORRUPTED")

# Junk in the .srm must be noticed by the core, not silently accepted.
set(SRAM_BAD_DIR "${CMAKE_CURRENT_BINARY_DIR}/sram-bad-test")
file(WRITE "${SRAM_BAD_DIR}/saves/test/test.srm" "this is not the save RAM layout Test libretro writes!!!!!!!!")
add_test(NAME host_libretro_sram_corrupted
         COMMAND libretro_core_info --data-dir "${SRAM_BAD_DIR}" --frames 1 $<TARGET_FILE:test_libretro>)
set_tests_properties(host_libretro_sram_corrupted PROPERTIES PASS_REGULAR_EXPRESSION "save RAM: CORRUPTED")

# An .srm that exists but cannot be read (here: a directory in its place)
# must not be written over with blank RAM at unload: the run says it skips it.
set(SRAM_UNREADABLE_DIR "${CMAKE_CURRENT_BINARY_DIR}/sram-unreadable-test")
file(MAKE_DIRECTORY "${SRAM_UNREADABLE_DIR}/saves/test/test.srm")
add_test(NAME host_libretro_sram_unreadable
         COMMAND libretro_core_info --data-dir "${SRAM_UNREADABLE_DIR}" --frames 1 $<TARGET_FILE:test_libretro>)
set_tests_properties(host_libretro_sram_unreadable PROPERTIES
    PASS_REGULAR_EXPRESSION "could not be read; it will not be saved.*not writing [^\n]*test\\.srm"
    FAIL_REGULAR_EXPRESSION "SRAM: wrote")

# Savestates: save slot 3 after 50 frames, load it in a new run: the
# core must be back at frame 50; an empty slot must be refused.
set(STATE_DIR "${CMAKE_CURRENT_BINARY_DIR}/state-test")
add_test(NAME host_libretro_state_clean COMMAND ${CMAKE_COMMAND} -E rm -rf "${STATE_DIR}")
set_tests_properties(host_libretro_state_clean PROPERTIES FIXTURES_SETUP state_clean)

add_test(NAME host_libretro_state_save
         COMMAND libretro_core_info --data-dir "${STATE_DIR}" --frames 50 --save-state 3 $<TARGET_FILE:test_libretro>)
set_tests_properties(host_libretro_state_save PROPERTIES
    FIXTURES_REQUIRED state_clean
    FIXTURES_SETUP state_saved
    PASS_REGULAR_EXPRESSION "Savestate: saved slot 3 \\([0-9]+ bytes\\)"
    FAIL_REGULAR_EXPRESSION "${TEST_CORE_ERRORS}|REJECTED")

add_test(NAME host_libretro_state_load
         COMMAND libretro_core_info --data-dir "${STATE_DIR}" --load-state 3 --frames 5 $<TARGET_FILE:test_libretro>)
set_tests_properties(host_libretro_state_load PROPERTIES
    FIXTURES_REQUIRED state_saved
    PASS_REGULAR_EXPRESSION "state loaded: frame 50, page Callbacks.*Savestate: loaded slot 3"
    FAIL_REGULAR_EXPRESSION "${TEST_CORE_ERRORS}|REJECTED")

# Any slot number works (the frontend picks its range): 0, and a big one.
add_test(NAME host_libretro_state_slot_0
         COMMAND libretro_core_info --data-dir "${STATE_DIR}" --frames 2 --save-state 0 $<TARGET_FILE:test_libretro>)
set_tests_properties(host_libretro_state_slot_0 PROPERTIES
    FIXTURES_REQUIRED state_clean
    PASS_REGULAR_EXPRESSION "Savestate: saved slot 0 "
    FAIL_REGULAR_EXPRESSION "${TEST_CORE_ERRORS}")
add_test(NAME host_libretro_state_slot_any
         COMMAND libretro_core_info --data-dir "${STATE_DIR}" --frames 2 --save-state 1234 $<TARGET_FILE:test_libretro>)
set_tests_properties(host_libretro_state_slot_any PROPERTIES
    FIXTURES_REQUIRED state_clean
    PASS_REGULAR_EXPRESSION "Savestate: saved slot 1234 "
    FAIL_REGULAR_EXPRESSION "${TEST_CORE_ERRORS}")

add_test(NAME host_libretro_state_empty_slot
         COMMAND libretro_core_info --data-dir "${STATE_DIR}" --load-state 7 $<TARGET_FILE:test_libretro>)
set_tests_properties(host_libretro_state_empty_slot PROPERTIES
    FIXTURES_REQUIRED state_saved
    PASS_REGULAR_EXPRESSION "Savestate: slot 7 is empty")

# Height and frame rate change the core's maximum size and timing: they must
# come through SET_SYSTEM_AV_INFO, and the frames that follow must match.
add_test(NAME host_libretro_test_libretro_av_info
         COMMAND libretro_core_info --frames 10 --set libretro_test_height=720 --set libretro_test_fps=30
                 $<TARGET_FILE:test_libretro>)
set_tests_properties(host_libretro_test_libretro_av_info PROPERTIES
    PASS_REGULAR_EXPRESSION "SET_SYSTEM_AV_INFO +\\( *32\\) handled +640x720 @ 30\\.000 fps.*Ran 10 frames: 10 video frames \\(640x720\\), 0 duplicates, 0 video errors, 16000 audio frames"
    FAIL_REGULAR_EXPRESSION "${TEST_CORE_ERRORS}|REJECTED")

add_test(NAME host_libretro_peek_test_libretro
         COMMAND libretro_core_info --peek $<TARGET_FILE:test_libretro>)
set_tests_properties(host_libretro_peek_test_libretro PROPERTIES
    PASS_REGULAR_EXPRESSION "name \"Test libretro\".*no game yes.*5 core options \\(API v2\\)"
    FAIL_REGULAR_EXPRESSION "${TEST_CORE_ERRORS}|REJECTED|\\] init")

# A value that isn't one of the option's values must be refused.
add_test(NAME host_libretro_option_bad_value
         COMMAND libretro_core_info --set libretro_test_width=800 $<TARGET_FILE:test_libretro>)
set_tests_properties(host_libretro_option_bad_value PROPERTIES
    PASS_REGULAR_EXPRESSION "libretro_test_width: '800' is not one of its values")
