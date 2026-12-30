#pragma once

// A libretro core linked into the program instead of loaded from a file (the
// browser build: one wasm per core, no dlopen). Its own small library, made
// by CMake's host_libretro_add_linked(<target> <consoles>), which a frontend
// links together with the core's static archive (the archive provides the
// retro_* functions).
//
// After libretro_linked_core_register("sameboy_libretro.so"), opening any
// core path whose file name is that one opens the linked core
// (dynamic_library_set_linked in hosts-common): libretro_host_load_core,
// peeking and the core catalog work unchanged.
//
// The link cable's consoles (libretro_link_session.h) each need a core with
// global variables of its own. On the desktop each loads a copy of the core's
// file. Here the program links the core once per console: console N's copy
// has consoleN_ before every name it defines (tools/linked_core_copy.py),
// and answers to a file name of its own (libretro_linked_core_file).

#include <cstdint>

// The most consoles a program can have the core for (a Game Boy Advance's cable).
constexpr uint32_t LIBRETRO_LINKED_CONSOLES_MAX = 4;

// Registers the linked core under `file_name` (no folder), and each more
// console's copy. The string must outlive the program's use of it (a literal).
void libretro_linked_core_register(const char* file_name);

// How many consoles can run at once: the core's copies in this program, the
// game's own included. 1 when it was linked once.
uint32_t libretro_linked_core_consoles();

// The file name console `console`'s copy answers to (1: the game's,
// "mgba_link_libretro.so"; 2: "console2_mgba_link_libretro.so"). nullptr when
// the program has no copy for it, or before libretro_linked_core_register.
const char* libretro_linked_core_file(uint32_t console);
