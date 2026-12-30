// Registering the core linked into the program (the browser build), and its
// copies for the link cable's consoles, so that opening their file names finds them.

#include "libretro_linked_core.h"

#include <cstdio>

#include "dynamic_library.h"
#include "host_log.h"
#include "libretro_linked_core_tables.h"

constexpr size_t LINKED_FILE_NAME_MAX = 256;

// The copies' file names: dynamic_library keeps the pointers for as long as
// the program runs, so they live here.
static char     g_files[LIBRETRO_LINKED_CONSOLES_MAX][LINKED_FILE_NAME_MAX] = {};
static uint32_t g_registered = 0;

void libretro_linked_core_register(const char* file_name)
{
    LinkedLibrary libraries[LIBRETRO_LINKED_CONSOLES_MAX] = {};
    g_registered = 0;
    for (uint32_t i = 0; i < LINKED_CORE_CONSOLES && i < LIBRETRO_LINKED_CONSOLES_MAX; i++)
    {
        int length = i == 0 ? std::snprintf(g_files[i], LINKED_FILE_NAME_MAX, "%s", file_name)
                            : std::snprintf(g_files[i], LINKED_FILE_NAME_MAX, "console%u_%s", i + 1, file_name);
        if (length < 0 || static_cast<size_t>(length) >= LINKED_FILE_NAME_MAX)
        {
            host_log(LogLevel::error, "Linked core: the file name is too long: %s", file_name);
            break;
        }
        libraries[i].file_name = g_files[i];
        libraries[i].symbols = LINKED_CORE_TABLES[i];
        libraries[i].symbol_count = LINKED_CORE_SYMBOL_COUNT;
        g_registered++;
    }
    dynamic_library_set_linked(libraries, static_cast<int32_t>(g_registered));
}

uint32_t libretro_linked_core_consoles()
{
    return g_registered;
}

const char* libretro_linked_core_file(uint32_t console)
{
    if (console == 0 || console > g_registered)
    {
        return nullptr;
    }
    return g_files[console - 1];
}
