# The unit-test programs (state memory, linked core, peek loaded, video, audio, options,
# input) and their tests (included by CMakeLists.txt after core_info_tests.cmake: they use
# test_core and TEST_CORE_ERRORS).

# Savestates in memory, hidden frames, quirks, savestate context.
add_executable(host_libretro_state_memory_test tests/state_memory_test.cpp)
target_link_libraries(host_libretro_state_memory_test PRIVATE host_test host_libretro)
multitap_set_project_flags(host_libretro_state_memory_test)
add_test(NAME host_libretro_state_memory
         COMMAND host_libretro_state_memory_test $<TARGET_FILE:test_core> "${CMAKE_CURRENT_BINARY_DIR}/state_memory_test.log")
set_tests_properties(host_libretro_state_memory PROPERTIES
    PASS_REGULAR_EXPRESSION "state memory: all checks passed"
    FAIL_REGULAR_EXPRESSION "FAIL|${TEST_CORE_ERRORS}")

# Rollback netplay's engine: late inputs replayed, two machines over a bad
# network, delay mode, a desync repaired, a core that fails, the time sync.
add_executable(host_libretro_rollback_test tests/rollback_test.cpp)
target_link_libraries(host_libretro_rollback_test PRIVATE host_test host_libretro)
multitap_set_project_flags(host_libretro_rollback_test)
add_test(NAME host_libretro_rollback
         COMMAND host_libretro_rollback_test $<TARGET_FILE:test_core>
                 "${CMAKE_CURRENT_BINARY_DIR}/rollback_second_core${CMAKE_SHARED_MODULE_SUFFIX}")
set_tests_properties(host_libretro_rollback PROPERTIES
    PASS_REGULAR_EXPRESSION "rollback: all checks passed"
    FAIL_REGULAR_EXPRESSION "FAIL|${TEST_CORE_ERRORS}")

# Two linked consoles moved by that engine, on two machines: over the link bus
# and over the direct link. Each ends with one hash, whatever the processor.
foreach(kind bus direct)
    set(name test_link_core_${kind})
    add_library(${name} MODULE tests/test_link_core.cpp)
    target_link_libraries(${name} PRIVATE libretro_api)
    target_include_directories(${name} PRIVATE src)
    target_include_directories(${name} SYSTEM PRIVATE src/link)   # libretro_link.h, upstream's
    set_target_properties(${name} PROPERTIES PREFIX "" OUTPUT_NAME "${name}_libretro")
    multitap_set_project_flags(${name})
endforeach()
target_compile_definitions(test_link_core_direct PRIVATE TEST_LINK_DIRECT=1)
set(LINK_PAIR_END_bus    c31ba91da32d36fe)
set(LINK_PAIR_END_direct 53175a8764054382)

add_executable(host_libretro_link_pair_test tests/link_pair_test.cpp)
target_link_libraries(host_libretro_link_pair_test PRIVATE host_test host_libretro)
multitap_set_project_flags(host_libretro_link_pair_test)
foreach(kind bus direct)
    add_test(NAME host_libretro_link_pair_${kind}
             COMMAND host_libretro_link_pair_test $<TARGET_FILE:test_link_core_${kind}>
                     "${CMAKE_CURRENT_BINARY_DIR}/link_pair_${kind}" ${LINK_PAIR_END_${kind}})
    set_tests_properties(host_libretro_link_pair_${kind} PROPERTIES
        PASS_REGULAR_EXPRESSION "link pair: all checks passed"
        FAIL_REGULAR_EXPRESSION "FAIL|${TEST_CORE_ERRORS}"
        TIMEOUT 120)
endforeach()

# The callbacks' own-thread log (once, not per sample) and a long text answer's
# cut at a UTF-8 character. POSIX only (stderr is redirected with dup2).
if(NOT WIN32)
    add_executable(host_libretro_callbacks_test tests/callbacks_test.cpp)
    target_link_libraries(host_libretro_callbacks_test PRIVATE host_test host_libretro)
    target_include_directories(host_libretro_callbacks_test PRIVATE src)
    multitap_set_project_flags(host_libretro_callbacks_test)
    add_test(NAME host_libretro_callbacks
             COMMAND host_libretro_callbacks_test $<TARGET_FILE:test_core>
                     "${CMAKE_CURRENT_BINARY_DIR}/callbacks_test_scratch")
    set_tests_properties(host_libretro_callbacks PROPERTIES
        PASS_REGULAR_EXPRESSION "callbacks: all checks passed"
        FAIL_REGULAR_EXPRESSION "FAIL|${TEST_CORE_ERRORS}")
endif()

# A save or savestate without read permission (on it or its folder) is not a
# new game or an empty slot, and is never written over. POSIX only (chmod).
if(NOT WIN32)
    add_executable(host_libretro_save_permission_test tests/save_permission_test.cpp)
    target_link_libraries(host_libretro_save_permission_test PRIVATE host_test host_libretro)
    multitap_set_project_flags(host_libretro_save_permission_test)
    add_test(NAME host_libretro_save_permission
             COMMAND host_libretro_save_permission_test $<TARGET_FILE:test_core>
                     "${CMAKE_CURRENT_BINARY_DIR}/save_permission_scratch")
    set_tests_properties(host_libretro_save_permission PROPERTIES
        PASS_REGULAR_EXPRESSION "save permission: all checks passed"
        FAIL_REGULAR_EXPRESSION "FAIL|${TEST_CORE_ERRORS}")
endif()

# The test core linked into the program: loaded, peeked and run by file name.
# Twice, as for two consoles: the second time with console2_ before its
# functions' names (here by the compiler; in the browser build,
# tools/linked_core_copy.py does it to the object). Its variables are static
# already, so each copy has its own.
host_libretro_add_linked(host_libretro_linked_two 2)
add_library(test_core_console2 OBJECT tests/test_core.cpp)
target_link_libraries(test_core_console2 PRIVATE libretro_api)
target_include_directories(test_core_console2 PRIVATE src)
foreach(name set_environment set_video_refresh set_audio_sample set_audio_sample_batch set_input_poll set_input_state
             init deinit api_version get_system_info get_system_av_info set_controller_port_device reset run
             serialize_size serialize unserialize cheat_reset cheat_set load_game load_game_special unload_game
             get_region get_memory_data get_memory_size)
    target_compile_definitions(test_core_console2 PRIVATE retro_${name}=console2_retro_${name})
endforeach()
multitap_set_project_flags(test_core_console2)
add_executable(host_libretro_linked_core_test tests/linked_core_test.cpp tests/test_core.cpp
               $<TARGET_OBJECTS:test_core_console2>)
target_link_libraries(host_libretro_linked_core_test PRIVATE host_test host_libretro_linked_two)
target_include_directories(host_libretro_linked_core_test PRIVATE src)
multitap_set_project_flags(host_libretro_linked_core_test)
add_test(NAME host_libretro_linked_core COMMAND host_libretro_linked_core_test)
set_tests_properties(host_libretro_linked_core PROPERTIES
    PASS_REGULAR_EXPRESSION "linked core: all checks passed"
    FAIL_REGULAR_EXPRESSION "FAIL|${TEST_CORE_ERRORS}")

# A loaded core must not be peeked, whatever the path spelling (symlink, "//").
add_executable(host_libretro_peek_loaded_test tests/peek_loaded_test.cpp)
target_link_libraries(host_libretro_peek_loaded_test PRIVATE host_test host_libretro)
multitap_set_project_flags(host_libretro_peek_loaded_test)
set(TEST_CORE_LINK "${CMAKE_CURRENT_BINARY_DIR}/test_core_link_libretro${CMAKE_SHARED_MODULE_SUFFIX}")
add_custom_command(TARGET test_core POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E create_symlink $<TARGET_FILE:test_core> "${TEST_CORE_LINK}"
    VERBATIM)
add_test(NAME host_libretro_peek_loaded
         COMMAND host_libretro_peek_loaded_test $<TARGET_FILE:test_core>
                 "$<TARGET_FILE_DIR:test_core>//$<TARGET_FILE_NAME:test_core>" "${TEST_CORE_LINK}")
set_tests_properties(host_libretro_peek_loaded PROPERTIES
    PASS_REGULAR_EXPRESSION "peek loaded: all checks passed"
    FAIL_REGULAR_EXPRESSION "${TEST_CORE_ERRORS}")

# Why a peek failed, as a code (LibretroCoreError): each failure the tests can
# produce, and the keys apps translate.
add_executable(host_libretro_peek_errors_test tests/peek_errors_test.cpp)
target_link_libraries(host_libretro_peek_errors_test PRIVATE host_test host_libretro)
multitap_set_project_flags(host_libretro_peek_errors_test)
set(TEST_NOT_A_CORE "${CMAKE_CURRENT_BINARY_DIR}/not_a_core_libretro${CMAKE_SHARED_MODULE_SUFFIX}")
file(WRITE "${TEST_NOT_A_CORE}" "not a library\n")
add_test(NAME host_libretro_peek_errors
         COMMAND host_libretro_peek_errors_test $<TARGET_FILE:test_core> $<TARGET_FILE:test_core_missing_symbol>
                 $<TARGET_FILE:test_core_api_version> "${TEST_NOT_A_CORE}"
                 "${CMAKE_CURRENT_BINARY_DIR}/no_such_core_libretro${CMAKE_SHARED_MODULE_SUFFIX}")
set_tests_properties(host_libretro_peek_errors PROPERTIES
    PASS_REGULAR_EXPRESSION "peek errors: all checks passed"
    FAIL_REGULAR_EXPRESSION "FAIL|${TEST_CORE_ERRORS}")

# Pixel format conversion (all three libretro formats -> XRGB8888 + alpha).
add_executable(host_libretro_video_test tests/video_conversion_test.cpp)
target_link_libraries(host_libretro_video_test PRIVATE host_test host_libretro)
multitap_set_project_flags(host_libretro_video_test)
add_test(NAME host_libretro_video_conversion COMMAND host_libretro_video_test)

# The video views map (SET_VIDEO_VIEWS): libretro's rules, and the fit to a frame.
add_executable(host_libretro_video_views_test tests/video_views_test.cpp)
target_link_libraries(host_libretro_video_views_test PRIVATE host_test host_libretro)
multitap_set_project_flags(host_libretro_video_views_test)
add_test(NAME host_libretro_video_views COMMAND host_libretro_video_views_test)
set_tests_properties(host_libretro_video_views PROPERTIES PASS_REGULAR_EXPRESSION "video views: all checks passed")

# Per-frame audio buffer (single-sample and batch appends, growth, clear).
add_executable(host_libretro_audio_test tests/audio_buffer_test.cpp)
target_link_libraries(host_libretro_audio_test PRIVATE host_test host_libretro)
multitap_set_project_flags(host_libretro_audio_test)
add_test(NAME host_libretro_audio_buffer COMMAND host_libretro_audio_test)

# Core options: v0/v1/v2 conversion, defaults, bad definitions, set/get/update, visibility.
add_executable(host_libretro_options_test tests/options_test.cpp)
target_link_libraries(host_libretro_options_test PRIVATE host_test host_libretro)
multitap_set_project_flags(host_libretro_options_test)
add_test(NAME host_libretro_options COMMAND host_libretro_options_test)

# Input: controller info and descriptors kept as data, port devices,
# rumble, max users and device capabilities (with the test core).
add_executable(host_libretro_input_test tests/input_test.cpp)
target_link_libraries(host_libretro_input_test PRIVATE host_test host_libretro)
multitap_set_project_flags(host_libretro_input_test)
add_test(NAME host_libretro_input COMMAND host_libretro_input_test $<TARGET_FILE:test_core>)
set_tests_properties(host_libretro_input PROPERTIES
    PASS_REGULAR_EXPRESSION "input: all checks passed"
    FAIL_REGULAR_EXPRESSION "${TEST_CORE_ERRORS}")

# Two consoles on two threads over the link session's bus (fake cores in the test).
add_executable(host_libretro_link_session_test tests/link_session_test.cpp)
target_link_libraries(host_libretro_link_session_test PRIVATE host_test host_libretro)
target_include_directories(host_libretro_link_session_test PRIVATE src)
multitap_set_project_flags(host_libretro_link_session_test)
add_test(NAME host_libretro_link_session COMMAND host_libretro_link_session_test)
set_tests_properties(host_libretro_link_session PROPERTIES
    PASS_REGULAR_EXPRESSION "link session: all checks passed"
    FAIL_REGULAR_EXPRESSION "FAIL"
    TIMEOUT 60)

# Netpacket between a link session's consoles (fake cores in the test): start,
# stop, connected / disconnected, every packet where it was sent, free pace.
add_executable(host_libretro_netpacket_test tests/netpacket_test.cpp)
target_link_libraries(host_libretro_netpacket_test PRIVATE host_test host_libretro)
target_include_directories(host_libretro_netpacket_test PRIVATE src)
multitap_set_project_flags(host_libretro_netpacket_test)
add_test(NAME host_libretro_netpacket COMMAND host_libretro_netpacket_test)
set_tests_properties(host_libretro_netpacket PROPERTIES
    PASS_REGULAR_EXPRESSION "netpacket: all checks passed"
    FAIL_REGULAR_EXPRESSION "FAIL"
    TIMEOUT 60)
