#pragma once

// Asking a core about itself without starting it: libretro_host_peek_core and
// what it fills in (LibretroCoreInfo), and whether that core accepts a content
// file. Included by libretro_host.h; implemented in libretro_host_peek.cpp.

#include <cstddef>
#include <cstdint>

#include "libretro_subsystem.h"

// What a core says about itself before it is started (libretro_host_peek_core).
// The canonical source: the core's own answers, not an info file.
constexpr size_t LIBRETRO_INFO_TEXT_MAX = 256;
constexpr size_t LIBRETRO_EXTENSIONS_MAX = 1024;

struct LibretroCoreInfo
{
    bool     usable = false;                          // false: see `error`
    char     error[LIBRETRO_INFO_TEXT_MAX] = {};
    bool     already_loaded = false;                  // refused: the library is loaded in this process (running?)

    char     name[LIBRETRO_INFO_TEXT_MAX]    = {};    // retro_system_info.library_name
    char     version[LIBRETRO_INFO_TEXT_MAX] = {};    // library_version
    char     extensions[LIBRETRO_EXTENSIONS_MAX] = {}; // valid_extensions as reported ("sfc|smc|..."), may be empty
    bool     need_fullpath    = false;
    bool     block_extract    = false;
    bool     supports_no_game = false;                // SET_SUPPORT_NO_GAME during retro_set_environment
    uint32_t option_count     = 0;                    // core options declared during retro_set_environment
    uint32_t options_api      = 0;                    // 2, 1, 0 (SET_VARIABLES), if option_count > 0
    unsigned api_version      = 0;                    // retro_api_version()
    LibretroSubsystems subsystems;                    // SET_SUBSYSTEM_INFO during retro_set_environment
};

// Loads the core only far enough to ask it about itself: retro_set_environment
// (catches SET_SUPPORT_NO_GAME, core options, ...) and retro_get_system_info,
// never retro_init, then unloads it. Same approach as RetroArch's system info
// probe. Returns false if the file isn't a usable core (info->error says why).
// Uses its own temporary host, so other cores can keep running. A core whose
// library is already loaded in this process (running in another host, however
// its path is spelled) is refused (info->already_loaded): peeking would run
// retro_set_environment a second time on the live core.
bool libretro_host_peek_core(const char* core_path, LibretroCoreInfo* info);

// True if a core with this info can start `content_path`: its extension is in
// the core's list (case-insensitive; an empty list accepts anything), or, for
// no content (nullptr or ""), if the core supports running without content.
bool libretro_core_info_accepts(const LibretroCoreInfo* info, const char* content_path);
