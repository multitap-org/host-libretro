// Asking a core about itself without starting it (libretro_host_peek_core: no retro_init,
// no game) and whether it accepts a content file (libretro_core_info_accepts). The rest
// of the host: libretro_host.cpp, libretro_host_callbacks.cpp, libretro_host_files.cpp,
// libretro_host_states.cpp, libretro_host_events.cpp.

#include "libretro_host.h"

#include <cstdio>

#include "libretro_host_internal.h"

static void copy_text(char* destination, size_t size, const char* source)
{
    std::snprintf(destination, size, "%s", source != nullptr ? source : "");
}

bool libretro_host_peek_core(const char* core_path, LibretroCoreInfo* info)
{
    *info = LibretroCoreInfo{};

    // A full LibretroHost is ~20 KB of path buffers: keep it off the stack.
    LibretroHost* host = new LibretroHost{};
    host->peeking = true;
    host->core_options_version = LIBRETRO_CORE_OPTIONS_VERSION_MAX;   // so cores declare their newest options
    if (!libretro_host_copy_path(host->core_path, sizeof(host->core_path), core_path, "Core"))
    {
        copy_text(info->error, sizeof(info->error), "path too long");
        delete host;
        return false;
    }
    // The same library loaded twice is one library: its retro_set_environment
    // would run again on the live core. Checked by the OS, so a symlink or
    // "dir//core.so" can't slip past.
    if (dynamic_library_is_loaded(host->core_path))
    {
        copy_text(info->error, sizeof(info->error), "already loaded (running?): not peeked");
        info->already_loaded = true;
        delete host;
        return false;
    }
    if (!libretro_core_load(&host->core, host->core_path))
    {
        copy_text(info->error, sizeof(info->error), "not a usable libretro core (can't load it, or a retro_* symbol is missing)");
        delete host;
        return false;
    }

    libretro_host_enter(host);
    info->api_version = host->core.retro_api_version();
    if (info->api_version != RETRO_API_VERSION)
    {
        libretro_host_leave(host);
        std::snprintf(info->error, sizeof(info->error), "libretro API version %u, we support %u", info->api_version,
                      RETRO_API_VERSION);
        libretro_host_unload_core(host);
        delete host;
        return false;
    }
    host->core.retro_set_environment(libretro_host_environment_callback);
    retro_system_info system = {};
    host->core.retro_get_system_info(&system);
    libretro_host_leave(host);

    // Copy now: these strings belong to the core and go away when it's unloaded.
    copy_text(info->name, sizeof(info->name), system.library_name);
    copy_text(info->version, sizeof(info->version), system.library_version);
    copy_text(info->extensions, sizeof(info->extensions), system.valid_extensions);
    info->need_fullpath = system.need_fullpath;
    info->block_extract = system.block_extract;
    info->supports_no_game = host->supports_no_game;
    info->option_count = host->options.count;
    info->options_api = host->options.api_used;
    info->subsystems = host->subsystems;
    info->usable = true;

    // retro_init never ran, so this only frees the options and closes the library.
    libretro_host_unload_core(host);
    delete host;
    return true;
}

bool libretro_core_info_accepts(const LibretroCoreInfo* info, const char* content_path)
{
    if (!info->usable)
    {
        return false;
    }
    if (content_path == nullptr || content_path[0] == '\0')
    {
        return info->supports_no_game;
    }
    return libretro_extensions_accept(info->extensions, content_path);
}
