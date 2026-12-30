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
    src/libretro_host_calendar.cpp
    src/libretro_link_pair.cpp
    src/libretro_link_session.cpp
    src/libretro_netpacket.cpp
    src/libretro_rollback.cpp
)

target_include_directories(host_libretro PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)

# host-libretro's version, written to host_libretro_version.h as
# HOST_LIBRETRO_VERSION. The base is raised by hand; the branch suffix is this repository's branch.
set(HOST_LIBRETRO_VERSION_BASE 0.3)
multitap_version(HOST_LIBRETRO_VERSION ${HOST_LIBRETRO_VERSION_BASE} "${CMAKE_CURRENT_SOURCE_DIR}")
multitap_write_version_header("${CMAKE_CURRENT_BINARY_DIR}/generated" host_libretro HOST_LIBRETRO_VERSION "${HOST_LIBRETRO_VERSION}")
target_include_directories(host_libretro PUBLIC "${CMAKE_CURRENT_BINARY_DIR}/generated")
message(STATUS "host-libretro ${HOST_LIBRETRO_VERSION}")
target_link_libraries(host_libretro PUBLIC host_common libretro_api)

# The link bus (link_bus.c, link_bus.h and libretro_link.h in src/link/): third-party,
# MIT, from RetroArch pull request #20167 (Davey-Hughes/RetroArch, branch link-bus,
# 9157a3c2), unchanged and built without our warning flags. libretro_link_session.cpp
# serves the link interface over it. link_bus.h also needs libretro-common's
# boolean.h and retro_common_api.h (on libretro_api's include path).
add_library(host_libretro_link_bus STATIC src/link/link_bus_build.c)
# SYSTEM: third-party headers, not held to our warnings. link_bus.c names its
# header <link/link_bus.h>, hence src/ for itself.
target_include_directories(host_libretro_link_bus SYSTEM PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src/link)
target_include_directories(host_libretro_link_bus PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(host_libretro_link_bus PUBLIC libretro_api)
find_package(Threads REQUIRED)
target_link_libraries(host_libretro PUBLIC host_libretro_link_bus Threads::Threads)

multitap_set_project_flags(host_libretro)

# host_libretro_add_linked(<target> <consoles>): the library behind
# src/libretro_linked_core.h, for a core linked into the program instead of
# loaded from a file (the browser build). The frontend links it and the core:
# its static archive (which defines the retro_* functions) and, for each more
# console of the link cable (<consoles> counts the game's too, 4 at most), a
# copy made with tools/linked_core_copy.py and the prefix console2_, console3_...
set(HOST_LIBRETRO_SOURCE_DIR "${CMAKE_CURRENT_SOURCE_DIR}" CACHE INTERNAL "host-libretro's folder")
function(host_libretro_add_linked target consoles)
    if(NOT consoles MATCHES "^[1-4]$")
        message(FATAL_ERROR "host_libretro_add_linked: 1 to 4 consoles, not '${consoles}'")
    endif()
    set(generated "${CMAKE_CURRENT_BINARY_DIR}/generated/${target}")
    set(TABLE_DECLARATIONS "")
    set(TABLE_ENTRIES "")
    set(sources "")
    foreach(CONSOLE RANGE 1 ${consoles})
        set(PREFIX "")
        if(CONSOLE GREATER 1)
            set(PREFIX "console${CONSOLE}_")
        endif()
        configure_file("${HOST_LIBRETRO_SOURCE_DIR}/src/libretro_linked_core_symbols.cpp.in"
                       "${generated}/libretro_linked_core_symbols_${CONSOLE}.cpp" @ONLY)
        list(APPEND sources "${generated}/libretro_linked_core_symbols_${CONSOLE}.cpp")
        string(APPEND TABLE_DECLARATIONS
               "extern const LinkedSymbol LINKED_CORE_SYMBOLS_${CONSOLE}[LINKED_CORE_SYMBOL_COUNT];\n")
        string(APPEND TABLE_ENTRIES "    LINKED_CORE_SYMBOLS_${CONSOLE},\n")
    endforeach()
    set(CONSOLES ${consoles})
    configure_file("${HOST_LIBRETRO_SOURCE_DIR}/src/libretro_linked_core_tables.cpp.in"
                   "${generated}/libretro_linked_core_tables.cpp" @ONLY)
    add_library(${target} STATIC "${HOST_LIBRETRO_SOURCE_DIR}/src/libretro_linked_core.cpp"
                ${sources} "${generated}/libretro_linked_core_tables.cpp")
    target_link_libraries(${target} PUBLIC host_libretro)
    multitap_set_project_flags(${target})
endfunction()

# Development tool: load a core (+ content), log environment calls, print info, unload.
add_executable(libretro_core_info tools/core_info.cpp)
target_link_libraries(libretro_core_info PRIVATE host_libretro)
multitap_set_project_flags(libretro_core_info)

# Development tool: two consoles of one core and game, joined by the
# link cable over the link session, headless (cores/smoke/gb_link.asm for SameBoy).
add_executable(libretro_link_pair tools/link_pair.cpp)
target_link_libraries(libretro_link_pair PRIVATE host_libretro)
multitap_set_project_flags(libretro_link_pair)

# Development tool: whether a core's linked consoles can roll back (their states
# with the cable in, exact or not) and what it costs.
add_executable(libretro_link_measure tools/link_measure.cpp)
target_link_libraries(libretro_link_measure PRIVATE host_libretro)
multitap_set_project_flags(libretro_link_measure)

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
