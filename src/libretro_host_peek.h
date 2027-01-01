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

// Why a core isn't usable, as a code (LibretroCoreInfo::error_code): for an
// app to say it in its own words (libretro_core_error_key) and to tell a bad
// file from a broken core. frontend-libretro's catalog cache keeps it by its
// key (libretro_core_error_key), never by number.
enum class LibretroCoreError
{
    none,             // usable
    path_too_long,    // the core's path doesn't fit LIBRETRO_PATH_MAX
    already_loaded,   // a host in this process has the core open (running?): not peeked, nor loaded a second time
    cant_load,        // the OS couldn't load the library (no such file, not a library, another architecture, a missing dependency)
    missing_symbol,   // the library loaded but a retro_* function is missing
    api_version,      // retro_api_version() isn't RETRO_API_VERSION
    crashed,          // frontend-libretro's catalog: it crashed the app while it was peeked
    unknown,          // a reason this version doesn't know (a newer cache file)
};

struct LibretroCoreInfo
{
    bool     usable = false;                          // false: see `error` (English) and `error_code`
    char     error[LIBRETRO_INFO_TEXT_MAX] = {};
    LibretroCoreError error_code = LibretroCoreError::none;   // set wherever `error` is
    bool     already_loaded = false;                  // refused: a host in this process has the core open (running?)
    // The OS still had the library from before, though no host has it open
    // (some C++ cores stay after they are closed): if its file changed since,
    // this (or why it isn't usable) is the old one's. Not to be kept as the file's.
    bool     maybe_old = false;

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
// probe. Returns false if the file isn't a usable core (info->error says why,
// info->error_code which case it was).
// Uses its own temporary host, so other cores can keep running. A core that
// another host has open (however its path is spelled) is refused
// (info->already_loaded): peeking would run retro_set_environment a second time
// on the live core.
bool libretro_host_peek_core(const char* core_path, LibretroCoreInfo* info);

struct LibretroHost;   // libretro_host.h

// The same about the core `host` has loaded now, from what it already told the
// host (a running core can't be peeked).
void libretro_host_core_info(const LibretroHost* host, LibretroCoreInfo* info);

// True if a core with this info can start `content_path`: its extension is in
// the core's list (case-insensitive; an empty list accepts anything), or, for
// no content (nullptr or ""), if the core supports running without content.
bool libretro_core_info_accepts(const LibretroCoreInfo* info, const char* content_path);

// A stable key per reason ("core_error_missing_symbol"; "" for none): the key
// an app gives its words in its strings table, so the reason can be
// translated. The key never changes once shipped; a new reason gets a new key.
const char* libretro_core_error_key(LibretroCoreError error);
// The English words for that key (what the apps' tables carry as the English
// text): for logs and for an app without a table. "" for none.
const char* libretro_core_error_english(LibretroCoreError error);
// The reason whose key is `key` (libretro_core_error_key): none for "" or
// nullptr, unknown for a key this version doesn't have. For files that keep
// the reason by its key (frontend-libretro's catalog cache).
LibretroCoreError libretro_core_error_from_key(const char* key);
