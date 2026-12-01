// Asking a core about itself without starting it (libretro_host_peek_core: no retro_init,
// no game) and whether it accepts a content file (libretro_core_info_accepts). The rest
// of the host: libretro_host.cpp, libretro_host_callbacks.cpp, libretro_host_files.cpp,
// libretro_host_states.cpp, libretro_host_events.cpp.

#include "libretro_host.h"

#include <cstdio>
#include <cstring>

#include "libretro_host_internal.h"

static void copy_text(char* destination, size_t size, const char* source)
{
    std::snprintf(destination, size, "%s", source != nullptr ? source : "");
}

// Case-insensitive ASCII comparison of `length` characters.
static bool same_text_ignoring_case(const char* a, const char* b, size_t length)
{
    for (size_t i = 0; i < length; i++)
    {
        char x = a[i];
        char y = b[i];
        x = (x >= 'A' && x <= 'Z') ? static_cast<char>(x - 'A' + 'a') : x;
        y = (y >= 'A' && y <= 'Z') ? static_cast<char>(y - 'A' + 'a') : y;
        if (x != y)
        {
            return false;
        }
    }
    return true;
}

// True if `path` has one of the extensions in `extensions` ("gb|gbc",
// case-insensitive; an empty list accepts anything). The extension of the
// file name, not of a directory ("dir.v2/game").
static bool libretro_extensions_accept(const char* extensions, const char* path)
{
    if (extensions == nullptr || extensions[0] == '\0')
    {
        return true;   // the core didn't say: let it try
    }

    // The extension of the file name, not of a directory ("dir.v2/game").
    const char* dot = std::strrchr(path, '.');
    const char* slash = std::strrchr(path, '/');
    const char* backslash = std::strrchr(path, '\\');
    if (backslash != nullptr && (slash == nullptr || backslash > slash))
    {
        slash = backslash;
    }
    if (dot == nullptr || (slash != nullptr && dot < slash))
    {
        return false;
    }
    const char* extension = dot + 1;
    size_t extension_length = std::strlen(extension);

    // Walk "sfc|smc|swc": compare each entry with the content's extension.
    const char* entry = extensions;
    while (*entry != '\0')
    {
        const char* bar = std::strchr(entry, '|');
        size_t entry_length = bar != nullptr ? static_cast<size_t>(bar - entry) : std::strlen(entry);
        if (entry_length == extension_length && same_text_ignoring_case(entry, extension, entry_length))
        {
            return true;
        }
        if (bar == nullptr)
        {
            break;
        }
        entry = bar + 1;
    }
    return false;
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
        info->error_code = LibretroCoreError::path_too_long;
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
        info->error_code = LibretroCoreError::already_loaded;
        delete host;
        return false;
    }
    bool missing_symbol = false;
    if (!libretro_core_load_why(&host->core, host->core_path, &missing_symbol))
    {
        copy_text(info->error, sizeof(info->error), "not a usable libretro core (can't load it, or a retro_* symbol is missing)");
        info->error_code = missing_symbol ? LibretroCoreError::missing_symbol : LibretroCoreError::cant_load;
        delete host;
        return false;
    }
    // A host that opened it between the check above and our open (a load on
    // another thread): the same refusal.
    if (!libretro_host_claim_library(&host->core.library))
    {
        libretro_core_unload(&host->core);
        copy_text(info->error, sizeof(info->error), "already loaded (running?): not peeked");
        info->already_loaded = true;
        info->error_code = LibretroCoreError::already_loaded;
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
        info->error_code = LibretroCoreError::api_version;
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

const char* libretro_core_error_key(LibretroCoreError error)
{
    // No default: a new reason must get its key here (the compiler says so).
    switch (error)
    {
    case LibretroCoreError::none:
        return "";
    case LibretroCoreError::path_too_long:
        return "core_error_path_too_long";
    case LibretroCoreError::already_loaded:
        return "core_error_already_loaded";
    case LibretroCoreError::cant_load:
        return "core_error_cant_load";
    case LibretroCoreError::missing_symbol:
        return "core_error_missing_symbol";
    case LibretroCoreError::api_version:
        return "core_error_api_version";
    case LibretroCoreError::crashed:
        return "core_error_crashed";
    case LibretroCoreError::unknown:
        return "core_error_unknown";
    }
    return "core_error_unknown";
}

const char* libretro_core_error_english(LibretroCoreError error)
{
    switch (error)
    {
    case LibretroCoreError::none:
        return "";
    case LibretroCoreError::path_too_long:
        return "ITS PATH IS TOO LONG";
    case LibretroCoreError::already_loaded:
        return "IN USE (RUNNING?): NOT INSPECTED";
    case LibretroCoreError::cant_load:
        return "NOT A LIBRARY THIS SYSTEM CAN LOAD";
    case LibretroCoreError::missing_symbol:
        return "BROKEN CORE: A LIBRETRO FUNCTION IS MISSING";
    case LibretroCoreError::api_version:
        return "MADE FOR ANOTHER LIBRETRO API VERSION";
    case LibretroCoreError::crashed:
        return "IT CRASHED THE APP WHILE IT WAS INSPECTED";
    case LibretroCoreError::unknown:
        return "NOT A USABLE CORE";
    }
    return "NOT A USABLE CORE";
}

LibretroCoreError libretro_core_error_from_key(const char* key)
{
    if (key == nullptr || key[0] == '\0')
    {
        return LibretroCoreError::none;
    }
    static const LibretroCoreError ALL[] = {
        LibretroCoreError::path_too_long, LibretroCoreError::already_loaded, LibretroCoreError::cant_load,
        LibretroCoreError::missing_symbol, LibretroCoreError::api_version, LibretroCoreError::crashed,
        LibretroCoreError::unknown,
    };
    for (LibretroCoreError error : ALL)
    {
        if (std::strcmp(key, libretro_core_error_key(error)) == 0)
        {
            return error;
        }
    }
    return LibretroCoreError::unknown;
}
