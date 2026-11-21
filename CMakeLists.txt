# host-libretro: our libretro implementation, as a static library.
# Frontends (piccolo, libretro-test-frontend) link it in-process; an IPC
# process wrapper comes later for Multitap. No SDL, no GUI.
# A library: it doesn't build alone. The frontend adds hosts-common first and
# defines libretro_api (libretro.h); for the Test libretro tests, it adds
# test-libretro (target test_libretro) before this.

multitap_require(host-libretro host_common libretro_api)

add_library(host_libretro STATIC
    src/libretro_core.cpp
    src/libretro_host.cpp
    src/libretro_host_callbacks.cpp
    src/libretro_host_states.cpp
    src/libretro_host_events.cpp
    src/libretro_host_files.cpp
    src/libretro_host_peek.cpp
    src/libretro_environment.cpp
    src/libretro_environment_names.cpp
    src/libretro_video.cpp
    src/libretro_audio.cpp
    src/libretro_options.cpp
    src/libretro_input.cpp
    src/libretro_subsystem.cpp
    src/libretro_rollback.cpp
)

target_include_directories(host_libretro PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)

# host-libretro's version (docs/roadmap-host-libretro.md): host_libretro_version.h,
# HOST_LIBRETRO_VERSION. The branch suffix is this repository's branch.
set(HOST_LIBRETRO_VERSION_BASE 0.3)
multitap_version(HOST_LIBRETRO_VERSION ${HOST_LIBRETRO_VERSION_BASE} "${CMAKE_CURRENT_SOURCE_DIR}")
multitap_write_version_header("${CMAKE_CURRENT_BINARY_DIR}/generated" host_libretro HOST_LIBRETRO_VERSION "${HOST_LIBRETRO_VERSION}")
target_include_directories(host_libretro PUBLIC "${CMAKE_CURRENT_BINARY_DIR}/generated")
message(STATUS "host-libretro ${HOST_LIBRETRO_VERSION}")
target_link_libraries(host_libretro PUBLIC host_common libretro_api)

multitap_set_project_flags(host_libretro)

# A core linked into the program instead of loaded from a file
# (src/libretro_linked_core.h): the browser build. The frontend links this
# library and the core's static archive (which defines the retro_* functions).
add_library(host_libretro_linked STATIC src/libretro_linked_core.cpp)
target_link_libraries(host_libretro_linked PUBLIC host_libretro)
multitap_set_project_flags(host_libretro_linked)

# Development tool: load a core (+ content), log environment calls, print info, unload.
add_executable(libretro_core_info tools/core_info.cpp)
target_link_libraries(libretro_core_info PRIVATE host_libretro)
multitap_set_project_flags(libretro_core_info)

# ---------------------------------------------------------------------------
# Tests: our own minimal test core + libretro_core_info. Run with: ctest --test-dir <your build folder>
# ---------------------------------------------------------------------------
if(MULTITAP_BUILD_TESTS)
    include(${CMAKE_CURRENT_LIST_DIR}/tests/core_info_tests.cmake)   # defines test_core, TEST_CORE_ERRORS first
    include(${CMAKE_CURRENT_LIST_DIR}/tests/unit_tests.cmake)        # needs test_core (symlink step)

    # The interactive Test libretro core (test_libretro, its own repository): when
    # the frontend added it. Its pages need a human, so CTest only runs headless
    # checks with it (tests/test_libretro_tests.cmake); the full walk-through is manual.
    if(TARGET test_libretro)
        include(${CMAKE_CURRENT_LIST_DIR}/tests/test_libretro_tests.cmake)
    endif()
endif()
