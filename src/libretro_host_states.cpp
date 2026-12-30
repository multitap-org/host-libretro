// Savestates: to and from files (libretro_host_save_state, load_state, state_path) and
// in memory for rollback, rewind and run-ahead (serialize, unserialize, state_size). The
// rest of the host: libretro_host.cpp, libretro_host_callbacks.cpp, libretro_host_files.cpp,
// libretro_host_events.cpp, libretro_host_peek.cpp.

#include "libretro_host.h"

#include <cstddef>
#include <cstdio>
#include <new>

#include "host_fs.h"
#include "host_log.h"
#include "libretro_host_internal.h"
#include "libretro_link_session.h"

// ---------------------------------------------------------------------------
// Savestate files
// ---------------------------------------------------------------------------

bool libretro_host_state_path(const LibretroHost* host, uint32_t slot, char* out, size_t out_size)
{
    char extension[32] = {};
    std::snprintf(extension, sizeof(extension), ".state%u", slot);
    return libretro_host_game_file_path(host, host->states_directory, extension, out, out_size);
}

// The largest state we accept from a core. The size comes from the core: a
// broken or hostile one could report gigabytes, and the allocation would
// abort the frontend (exceptions are off). Real states are a few MiB, the
// largest (PSP, Dolphin class) well under this.
constexpr size_t LIBRETRO_STATE_SIZE_MAX = 512u * 1024u * 1024u;

// The core's state size, or 0 if it can't save states (or nothing runs, or
// the size is beyond LIBRETRO_STATE_SIZE_MAX: then it is treated as "can't").
size_t libretro_host_state_size(LibretroHost* host)
{
    if (!host->game_loaded)
    {
        return 0;
    }
    libretro_host_enter(host);
    size_t size = host->core.retro_serialize_size();
    libretro_host_leave(host);
    if (size > LIBRETRO_STATE_SIZE_MAX)
    {
        host_log(LogLevel::error, "Savestate: the core reports a state of %zu bytes, more than the %zu allowed; no states",
                 size, LIBRETRO_STATE_SIZE_MAX);
        return 0;
    }
    return size;
}

bool libretro_host_state_unreadable(const LibretroHost* host, uint32_t slot)
{
    for (size_t i = 0; i < host->unreadable_states.size(); i++)
    {
        if (host->unreadable_states[i] == slot)
        {
            return true;
        }
    }
    return false;
}

static void state_mark_unreadable(LibretroHost* host, uint32_t slot)
{
    if (!libretro_host_state_unreadable(host, slot))
    {
        host->unreadable_states.push_back(slot);
    }
}

// The slot holds a state written now: what was unreadable is gone.
static void state_mark_readable(LibretroHost* host, uint32_t slot)
{
    for (size_t i = 0; i < host->unreadable_states.size(); i++)
    {
        if (host->unreadable_states[i] == slot)
        {
            host->unreadable_states.erase(host->unreadable_states.begin() + static_cast<std::ptrdiff_t>(i));
            return;
        }
    }
}

bool libretro_host_save_state(LibretroHost* host, uint32_t slot)
{
    char path[LIBRETRO_PATH_MAX] = {};
    if (!libretro_host_state_path(host, slot, path, sizeof(path)))
    {
        host_log(LogLevel::error, "Savestate: slot %u has no file (no data directory)", slot);
        return false;
    }
    // A state that can't be read may be saved over: the player asked for this
    // slot (Andrés, 2026-12-02). What nobody asked to write (the SRAM) stays
    // protected: libretro_host_files.cpp.
    size_t size = libretro_host_state_size(host);
    if (size == 0)
    {
        host_log(LogLevel::error, "Savestate: the core doesn't support savestates (size 0)");
        return false;
    }

    uint8_t* buffer = new (std::nothrow) uint8_t[size];
    if (buffer == nullptr)
    {
        host_log(LogLevel::error, "Savestate: out of memory for a state of %zu bytes", size);
        return false;
    }
    libretro_host_enter(host);
    bool serialized = host->core.retro_serialize(buffer, size);
    libretro_host_leave(host);

    bool ok = serialized && host_fs_write_file(path, buffer, size);
    delete[] buffer;
    if (!serialized)
    {
        host_log(LogLevel::error, "Savestate: retro_serialize failed");
        return false;
    }
    if (ok)
    {
        state_mark_readable(host, slot);
        host_log(LogLevel::info, "Savestate: saved slot %u (%zu bytes) to %s", slot, size, path);
    }
    else if (host_fs_access(path) == HostFsAccess::unreadable)
    {
        state_mark_unreadable(host, slot);   // not even a new file fits there (the folder is closed)
    }
    return ok;
}

// The state into the core, whoever kept it. The caller has made sure a game
// runs and the console isn't linked.
static bool unserialize_into_core(LibretroHost* host, const uint8_t* data, size_t size)
{
    libretro_host_enter(host);
    bool ok = host->core.retro_unserialize(data, size);
    libretro_host_leave(host);
    if (ok && host->link != nullptr)
    {
        libretro_link_session_renumbered(host->link, host->link_console);
    }
    return ok;
}

bool libretro_host_load_state(LibretroHost* host, uint32_t slot)
{
    char path[LIBRETRO_PATH_MAX] = {};
    if (!host->game_loaded || !libretro_host_state_path(host, slot, path, sizeof(path)))
    {
        host_log(LogLevel::error, "Savestate: can't load slot %u (nothing running, or no data directory)", slot);
        return false;
    }
    if (libretro_host_linked(host))
    {
        host_log(LogLevel::warning, "Savestate: slot %u not loaded, the console is linked (its peer would be left behind)",
                 slot);
        return false;
    }
    // host_fs_access (save-permission): "empty" only when nothing is there.
    HostFsAccess access = host_fs_access(path);
    if (access == HostFsAccess::missing)
    {
        host_log(LogLevel::warning, "Savestate: slot %u is empty (%s)", slot, path);
        return false;
    }

    uint8_t* data = nullptr;
    size_t size = 0;
    if (access == HostFsAccess::unreadable || !host_fs_read_file(path, &data, &size))
    {
        state_mark_unreadable(host, slot);
        host_log(LogLevel::error, "Savestate: slot %u's file %s is there but unreadable: not loaded",
                 slot, path);
        return false;
    }
    // The core decides whether the size is acceptable (some cores' sizes vary
    // between versions or with options); we only pass what the file holds.
    bool ok = unserialize_into_core(host, data, size);
    delete[] data;

    if (ok)
    {
        host_log(LogLevel::info, "Savestate: loaded slot %u (%zu bytes) from %s", slot, size, path);
        libretro_host_tell_event(host, LibretroHostEvent::state_loaded, nullptr, 0);
    }
    else
    {
        host_log(LogLevel::error, "Savestate: the core refused %s (retro_unserialize failed)", path);
    }
    return ok;
}

// ---------------------------------------------------------------------------
// Savestates in memory
// ---------------------------------------------------------------------------

bool libretro_host_serialize(LibretroHost* host, std::vector<uint8_t>* state)
{
    size_t size = libretro_host_state_size(host);
    if (size == 0)
    {
        return false;
    }
    // Exactly the core's size, so state->size() is what was written (callers
    // write and load that many bytes). A smaller size keeps the memory: only
    // growing allocates, once.
    state->resize(size);
    libretro_host_enter(host);
    bool ok = host->core.retro_serialize(state->data(), size);
    libretro_host_leave(host);
    return ok;
}

bool libretro_host_serialize_to(LibretroHost* host, uint8_t* data, size_t size)
{
    size_t needed = libretro_host_state_size(host);
    if (needed == 0 || size < needed)
    {
        return false;
    }
    libretro_host_enter(host);
    bool ok = host->core.retro_serialize(data, needed);
    libretro_host_leave(host);
    return ok;
}

bool libretro_host_unserialize(LibretroHost* host, const uint8_t* state, size_t size)
{
    if (!host->game_loaded || size == 0)
    {
        return false;
    }
    if (libretro_host_linked(host))
    {
        host_log(LogLevel::warning, "Savestate: not loaded, the console is linked (its peer would be left behind)");
        return false;
    }
    return unserialize_into_core(host, state, size);
}

bool libretro_host_unserialize_linked(LibretroHost* host, const uint8_t* state, size_t size)
{
    if (!host->game_loaded || size == 0)
    {
        return false;
    }
    // The bus isn't told the console's ticks jumped (renumbered): its own
    // state, loaded right after, has where they stand.
    libretro_host_enter(host);
    bool ok = host->core.retro_unserialize(state, size);
    libretro_host_leave(host);
    return ok;
}

bool libretro_host_load_state_memory(LibretroHost* host, const uint8_t* state, size_t size)
{
    if (!libretro_host_unserialize(host, state, size))
    {
        // While linked the core was never asked: unserialize already said why.
        if (!libretro_host_linked(host))
        {
            host_log(LogLevel::error, "Savestate: the core refused a state in memory (%zu bytes)", size);
        }
        return false;
    }
    host_log(LogLevel::info, "Savestate: loaded a state from memory (%zu bytes)", size);
    libretro_host_tell_event(host, LibretroHostEvent::state_loaded, nullptr, 0);
    return true;
}
