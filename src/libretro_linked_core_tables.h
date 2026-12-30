#pragma once

// The tables behind libretro_linked_core.h, one for each console's copy of the
// linked core. CMake writes their files (host_libretro_add_linked), since only
// the build knows how many copies the program has.

#include <cstdint>

#include "dynamic_library.h"

constexpr int32_t LINKED_CORE_SYMBOL_COUNT = 25;   // libretro.h's functions

// LINKED_CORE_TABLES[0] is the game's core, [1] console 2's copy...
extern const uint32_t LINKED_CORE_CONSOLES;
extern const LinkedSymbol* const LINKED_CORE_TABLES[];
