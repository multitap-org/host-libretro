// The files the host keeps per game: their names (core short name, game name) and the
// core's SRAM / RTC memory regions, loaded when a game starts and saved when it ends.
// (Savestate files are in libretro_host_states.cpp.) The rest of the host: libretro_host.cpp,
// libretro_host_callbacks.cpp, libretro_host_states.cpp, libretro_host_events.cpp,
// libretro_host_peek.cpp.

#include "libretro_host.h"

#include <cstdio>
#include <cstring>

#include "host_fs.h"
#include "host_hash.h"
#include "host_log.h"
#include "libretro_host_internal.h"

// ---------------------------------------------------------------------------
// File names
// ---------------------------------------------------------------------------

bool libretro_core_short_name(const char* core_path, char* out, size_t out_size)
{
    if (!host_fs_stem(core_path, out, out_size))
    {
        return false;
    }
    static const char SUFFIX[] = "_libretro";
    size_t length = std::strlen(out);
    size_t suffix_length = sizeof(SUFFIX) - 1;
    if (length > suffix_length && std::strcmp(out + length - suffix_length, SUFFIX) == 0)
    {
        out[length - suffix_length] = '\0';
    }
    return true;
}

// <directory>/<folder>/<name><extension>; `folder` nullptr = <core>, being
// files_core_name when given; "" = none. False if `directory` is empty or
// the path doesn't fit.
static bool core_file_path(const LibretroHost* host, const char* directory, const char* folder, const char* name,
                           const char* extension, char* out, size_t out_size)
{
    char short_name[256] = {};
    if (directory[0] == '\0' || name[0] == '\0')
    {
        return false;
    }
    if (folder == nullptr)
    {
        folder = host->files_core_name;
        if (folder[0] == '\0')
        {
            if (!libretro_core_short_name(host->core_path, short_name, sizeof(short_name)))
            {
                return false;
            }
            folder = short_name;
        }
    }
    int written = folder[0] != '\0' ? std::snprintf(out, out_size, "%s/%s/%s%s", directory, folder, name, extension)
                                     : std::snprintf(out, out_size, "%s/%s%s", directory, name, extension);
    return written > 0 && static_cast<size_t>(written) < out_size;
}

// <states>/<core, or the folder given>/<game><extension>, the game being host->game_name.
bool libretro_host_state_file_path(const LibretroHost* host, const char* extension, char* out, size_t out_size)
{
    const char* folder = host->states_folder_set ? host->states_folder : nullptr;
    return core_file_path(host, host->states_directory, folder, host->game_name, extension, out, out_size);
}

// The folder SRAM / RTC go in: SCOPED SAVES' when given, else <core>.
static const char* saves_folder(const LibretroHost* host)
{
    return host->saves_folder_set ? host->saves_folder : nullptr;
}

// host->game_name for a normal start: the content file's name without
// extension, or the core's name without content.
bool libretro_host_set_game_name(LibretroHost* host)
{
    if (host->content_path[0] != '\0')
    {
        return host_fs_stem(host->content_path, host->game_name, sizeof(host->game_name));
    }
    return libretro_core_short_name(host->core_path, host->game_name, sizeof(host->game_name));
}

bool libretro_join_game_names(const std::vector<std::string>* names, char* out, size_t out_size)
{
    if (out_size == 0)
    {
        return false;
    }
    out[0] = '\0';
    std::string joined;
    for (size_t i = 0; i < names->size(); i++)
    {
        if ((*names)[i].empty())
        {
            continue;
        }
        joined += joined.empty() ? "" : " + ";
        joined += (*names)[i];
    }
    if (joined.empty() || joined.size() >= out_size)
    {
        return false;
    }
    std::memcpy(out, joined.c_str(), joined.size() + 1);
    return true;
}

// host->game_name for a subsystem start: the names of the files given, joined
// (libretro_join_game_names), so each combination has its own states.
bool libretro_host_set_special_game_name(LibretroHost* host)
{
    host->game_name[0] = '\0';
    std::vector<std::string> names;
    for (size_t i = 0; i < host->special_content.size(); i++)
    {
        const char* path = host->special_content[i].path;
        char stem[LIBRETRO_PATH_MAX] = {};
        if (path[0] == '\0')
        {
            continue;
        }
        if (!host_fs_stem(path, stem, sizeof(stem)))
        {
            return false;
        }
        names.push_back(stem);
    }
    if (names.empty())
    {
        return false;
    }
    if (!libretro_join_game_names(&names, host->game_name, sizeof(host->game_name)))
    {
        host_log(LogLevel::error, "Subsystem: the game's name is too long");
        return false;
    }
    return true;
}

// ---------------------------------------------------------------------------
// Memory regions kept in files (SRAM, RTC)
// ---------------------------------------------------------------------------

static void add_memory_file(LibretroHost* host, unsigned type, const char* label, const char* path)
{
    LibretroMemoryFile file = {};
    file.type = type;
    std::snprintf(file.label, sizeof(file.label), "%s", label);
    std::snprintf(file.path, sizeof(file.path), "%s", path);
    host->memory_files.push_back(file);
}

// The memory regions kept for a normal start: SRAM and RTC, named after the game.
// libretro only offers a raw view of the core's memory (no slots, no
// versions): we copy it in and out as is.
void libretro_host_set_memory_files(LibretroHost* host)
{
    host->memory_files.clear();
    char path[LIBRETRO_PATH_MAX] = {};
    if (core_file_path(host, host->saves_directory, saves_folder(host), host->game_name, ".srm", path, sizeof(path)))
    {
        add_memory_file(host, RETRO_MEMORY_SAVE_RAM, "SRAM", path);
    }
    if (core_file_path(host, host->saves_directory, saves_folder(host), host->game_name, ".rtc", path, sizeof(path)))
    {
        add_memory_file(host, RETRO_MEMORY_RTC, "RTC", path);
    }
}

// For a subsystem start: each file's own regions, named after that file
// (a Super Game Boy's Game Boy cart keeps its save under the cart's name).
// The standard SRAM / RTC aren't kept: the subsystem lists what it saves.
void libretro_host_set_special_memory_files(LibretroHost* host, const LibretroSubsystem* subsystem)
{
    host->memory_files.clear();
    for (size_t r = 0; r < subsystem->roms.size() && r < host->special_content.size(); r++)
    {
        const LibretroSubsystemRom* rom = &subsystem->roms[r];
        const char* content = host->special_content[r].path;
        char stem[LIBRETRO_PATH_MAX] = {};
        if (content[0] == '\0' || !host_fs_stem(content, stem, sizeof(stem)))
        {
            continue;
        }
        for (uint32_t m = 0; m < rom->memory_count; m++)
        {
            char extension[LIBRETRO_SUBSYSTEM_MEMORY_EXTENSION_MAX + 1] = {};
            char path[LIBRETRO_PATH_MAX] = {};
            char label[LIBRETRO_MEMORY_LABEL_MAX] = {};
            std::snprintf(extension, sizeof(extension), ".%s", rom->memory[m].extension);
            if (!core_file_path(host, host->saves_directory, saves_folder(host), stem, extension, path, sizeof(path)))
            {
                continue;
            }
            std::snprintf(label, sizeof(label), "%s %s", rom->description, extension);
            add_memory_file(host, rom->memory[m].type, label, path);
        }
    }
}

static uint64_t memory_hash(const void* data, size_t size)
{
    const uint8_t* bytes = static_cast<const uint8_t*>(data);
    uint64_t hash = host_hash_mix(HOST_HASH_START, size);
    for (size_t i = 0; i < size; i++)
    {
        hash = host_hash_mix(hash, bytes[i]);
    }
    return hash;
}

// Right after the game loads: the memory pointers are valid from then on.
void libretro_host_load_memory_regions(LibretroHost* host)
{
    for (size_t i = 0; i < host->memory_files.size(); i++)
    {
        LibretroMemoryFile* file = &host->memory_files[i];
        size_t size = 0;
        void* data = libretro_host_memory_region(host, file->type, &size);
        if (data == nullptr)
        {
            continue;
        }
        // host_fs_access, not host_fs_exists (save-permission): a save in a
        // folder that can't be entered looks missing to host_fs_exists, and
        // the blank RAM of a "new game" would be saved over it at unload.
        HostFsAccess access = host_fs_access(file->path);
        if (access == HostFsAccess::missing)
        {
            host_log(LogLevel::info, "%s: %zu bytes, no %s yet (new game)", file->label, size, file->path);
            file->known = true;
            file->known_hash = memory_hash(data, size);
            continue;
        }

        uint8_t* file_data = nullptr;
        size_t file_size = 0;
        if (access == HostFsAccess::unreadable || !host_fs_read_file(file->path, &file_data, &file_size))
        {
            // The file is there but unreadable (locked, no permission): the core
            // runs on blank RAM. Saving at unload would replace the real save
            // with that blank RAM, so this region is not saved this session.
            file->skip_save = true;
            host_log(LogLevel::error, "%s: %s exists but could not be read; it will not be saved this session", file->label,
                     file->path);
            continue;
        }
        // Sizes can legitimately differ (core update, another core's file):
        // copy what fits and say so rather than refuse.
        size_t copy = file_size < size ? file_size : size;
        std::memcpy(data, file_data, copy);
        delete[] file_data;
        file->known = true;
        file->known_hash = memory_hash(data, size);
        file->in_file = true;
        if (file_size != size)
        {
            host_log(LogLevel::warning, "%s: %s has %zu bytes, the core has %zu; loaded %zu", file->label, file->path,
                     file_size, size, copy);
        }
        else
        {
            host_log(LogLevel::info, "%s: loaded %zu bytes from %s", file->label, size, file->path);
        }
    }
}

bool libretro_host_save_unreadable(const LibretroHost* host)
{
    if (!host->game_loaded)
    {
        return false;
    }
    for (size_t i = 0; i < host->memory_files.size(); i++)
    {
        if (host->memory_files[i].skip_save)
        {
            return true;
        }
    }
    return false;
}

bool libretro_host_save_memory(LibretroHost* host)
{
    if (!host->game_loaded)
    {
        return false;
    }
    if (host->saves_off)
    {
        return true;   // the game isn't ours: nothing to write
    }
    bool ok = true;
    for (size_t i = 0; i < host->memory_files.size(); i++)
    {
        LibretroMemoryFile* file = &host->memory_files[i];
        size_t size = 0;
        void* data = libretro_host_memory_region(host, file->type, &size);
        if (data == nullptr)
        {
            continue;
        }
        if (file->skip_save)
        {
            host_log(LogLevel::warning, "%s: not writing %s (it could not be read at load)", file->label, file->path);
            continue;
        }
        uint64_t hash = memory_hash(data, size);
        // (A file that was there and went away meanwhile is written again.)
        if (file->known && hash == file->known_hash && (!file->in_file || host_fs_exists(file->path)))
        {
            continue;
        }
        if (host_fs_write_file(file->path, data, size))
        {
            file->known = true;
            file->known_hash = hash;
            file->in_file = true;
            host_log(LogLevel::info, "%s: wrote %zu bytes to %s", file->label, size, file->path);
        }
        else
        {
            ok = false;
        }
    }
    return ok;
}
