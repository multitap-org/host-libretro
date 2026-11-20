// The host's lifecycle: load a core, load a game (or a subsystem), unload, and the
// per-run setters and run_frame. The rest of the host: libretro_host_callbacks.cpp,
// libretro_host_files.cpp, libretro_host_states.cpp, libretro_host_events.cpp,
// libretro_host_peek.cpp; what they share is in libretro_host_internal.h.

#include "libretro_host.h"

#include <cstdio>
#include <cstring>
#include <mutex>
#include <vector>

#include "host_fs.h"
#include "host_log.h"
#include "libretro_host_internal.h"
#include "libretro_link_session.h"

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------

// Copies `source` into a fixed buffer. Fails (and logs) instead of truncating.
bool libretro_host_copy_path(char* destination, size_t destination_size, const char* source, const char* what)
{
    size_t length = std::strlen(source);
    if (length >= destination_size)
    {
        host_log(LogLevel::error, "%s path is too long (%zu bytes, max %zu)", what, length, destination_size - 1);
        return false;
    }
    std::memcpy(destination, source, length + 1);
    return true;
}

static const char* safe_string(const char* text)
{
    return text != nullptr ? text : "(null)";
}

// retro_set_controller_port_device for one port, with the device the
// frontend chose (the joypad when it chose none), or the core's own when it
// doesn't list that one (libretro_input_port_device).
static void set_port_device(LibretroHost* host, unsigned port)
{
    unsigned device = libretro_input_port_device(&host->input_info, port, host->port_devices[port]);
    host->port_devices[port] = device;
    libretro_host_enter(host);
    host->core.retro_set_controller_port_device(port, device);
    libretro_host_leave(host);
    host_log(LogLevel::info, "Port %u: device %u (%s)", port, device, libretro_input_port_name(&host->input_info, port, device));
}

// Port adapters: resolve the players, tell the core, then rebuild the port
// list frontends read (one entry per player) and plug every player's device.
static void apply_port_adapters(LibretroHost* host)
{
    LibretroPortLayout* layout = &host->port_layout;
    libretro_ports_resolve(layout);

    retro_ext_adapter_choice choices[LIBRETRO_PHYSICAL_PORTS_MAX] = {};
    for (uint32_t p = 0; p < layout->port_count; p++)
    {
        choices[p].adapter = layout->applied[p];
        choices[p].first_port = layout->first_port[p];
        const LibretroAdapter* adapter = libretro_ports_adapter(layout, p, layout->applied[p]);
        if (layout->first_port[p] == RETRO_EXT_PORT_UNUSED)
        {
            host_log(LogLevel::info, "Physical port %u (%s): taken by the adapter before it", p + 1,
                     layout->ports[p].description);
        }
        else if (adapter != nullptr)
        {
            host_log(LogLevel::info, "Physical port %u (%s): %s, players %u-%u", p + 1, layout->ports[p].description,
                     adapter->description, layout->first_port[p] + 1, layout->first_port[p] + adapter->sub_ports);
        }
        else
        {
            host_log(LogLevel::info, "Physical port %u (%s): no adapter, player %u", p + 1, layout->ports[p].description,
                     layout->first_port[p] + 1);
        }
    }
    libretro_host_enter(host);
    layout->set_adapters(choices, layout->port_count);
    libretro_host_leave(host);
    layout->serial++;

    for (uint32_t player = 0; player < LIBRETRO_MAX_PORTS; player++)
    {
        host->input_info.ports[player] = LibretroPortControllers{};
        const LibretroPortControllers* types = libretro_ports_player_types(layout, player);
        if (types != nullptr)
        {
            host->input_info.ports[player] = *types;
        }
    }
    host->input_info.port_count = layout->player_count;
    host->input_info.controller_serial++;

    for (uint32_t player = 0; player < layout->player_count; player++)
    {
        const LibretroPortControllers* types = &host->input_info.ports[player];
        bool listed = types->count == 0 && host->port_devices[player] == RETRO_DEVICE_JOYPAD;
        for (uint32_t t = 0; t < types->count; t++)
        {
            listed = listed || types->types[t].id == host->port_devices[player];
        }
        if (!listed)
        {
            host->port_devices[player] = types->count > 0 ? types->types[0].id : RETRO_DEVICE_JOYPAD;
        }
        set_port_device(host, player);
    }
}

// After the game loads: the ports the core described, and any other the
// frontend plugged something other than the joypad into.
static void apply_port_devices(LibretroHost* host)
{
    for (unsigned port = 0; port < LIBRETRO_MAX_PORTS; port++)
    {
        if (port < host->input_info.port_count || host->port_devices[port] != RETRO_DEVICE_JOYPAD)
        {
            set_port_device(host, port);
        }
    }
}

// ---------------------------------------------------------------------------
// Core
// ---------------------------------------------------------------------------

// The core libraries the hosts of this process have open now, by their
// handle (the OS gives the same one for every spelling of a path; the linked
// core has one too), under a lock: hosts may live on different threads (a
// peek runs on the catalog's).
static std::mutex         g_claimed_lock;
static std::vector<void*> g_claimed;

// After opening: false if another host has it open (the caller closes its own
// open and refuses).
static bool claim_library(const DynamicLibrary* library)
{
    std::lock_guard<std::mutex> guard(g_claimed_lock);
    for (size_t i = 0; i < g_claimed.size(); i++)
    {
        if (g_claimed[i] == library->handle)
        {
            return false;
        }
    }
    g_claimed.push_back(library->handle);
    return true;
}

// Before closing. A library never claimed is fine.
static void release_library(const DynamicLibrary* library)
{
    std::lock_guard<std::mutex> guard(g_claimed_lock);
    for (size_t i = 0; i < g_claimed.size(); i++)
    {
        if (g_claimed[i] == library->handle)
        {
            g_claimed.erase(g_claimed.begin() + static_cast<std::ptrdiff_t>(i));
            return;
        }
    }
}

// Opens the core at host->core_path: its library and every retro_* function,
// claimed for this host, and its libretro version, which goes to
// `*api_version` (0 when it wasn't reached). `none` when the core is open and
// ours; else the reason, and nothing stays open. Nothing else of the core has
// run yet. A load goes on from here, and so does a peek (libretro_host_peek.cpp).
LibretroCoreError libretro_host_open_core(LibretroHost* host, unsigned* api_version)
{
    *api_version = 0;
    bool missing_symbol = false;
    if (!libretro_core_load(&host->core, host->core_path, &missing_symbol))
    {
        return missing_symbol ? LibretroCoreError::missing_symbol : LibretroCoreError::cant_load;
    }
    // Opening a library that's open already only counts one more user (no
    // constructor runs again), so this is checked after: the handle is the
    // library's, however the path was spelled.
    if (!claim_library(&host->core.library))
    {
        libretro_core_unload(&host->core);
        return LibretroCoreError::already_loaded;
    }
    libretro_host_enter(host);
    *api_version = host->core.retro_api_version();
    libretro_host_leave(host);
    if (*api_version != RETRO_API_VERSION)
    {
        release_library(&host->core.library);
        libretro_core_unload(&host->core);
        return LibretroCoreError::api_version;
    }
    return LibretroCoreError::none;
}

bool libretro_host_load_core(LibretroHost* host, const char* core_path, const LibretroHostConfig* config)
{
    if (host->core.library.handle != nullptr)
    {
        host_log(LogLevel::error, "A core is already loaded in this host");
        host->load_error = LibretroCoreError::already_loaded;
        return false;
    }
    host->load_error = LibretroCoreError::path_too_long;   // until the paths are in

    if (!libretro_host_copy_path(host->core_path, sizeof(host->core_path), core_path, "Core") ||
        !libretro_host_copy_path(host->system_directory, sizeof(host->system_directory), config->system_directory, "System directory") ||
        !libretro_host_copy_path(host->save_directory, sizeof(host->save_directory), config->save_directory, "Save directory") ||
        !libretro_host_copy_path(host->saves_directory, sizeof(host->saves_directory), config->saves_directory, "Saves directory") ||
        !libretro_host_copy_path(host->states_directory, sizeof(host->states_directory), config->states_directory, "States directory") ||
        !libretro_host_copy_path(host->files_core_name, sizeof(host->files_core_name), config->files_core_name, "Files' core name") ||
        !libretro_host_copy_path(host->saves_folder, sizeof(host->saves_folder),
                                 config->saves_folder != nullptr ? config->saves_folder : "", "Saves folder"))
    {
        return false;
    }
    host->saves_folder_set = config->saves_folder != nullptr;

    // Before set_environment: cores ask GET_CORE_OPTIONS_VERSION from inside it.
    host->core_options_version = config->core_options_version <= LIBRETRO_CORE_OPTIONS_VERSION_MAX
                                     ? config->core_options_version : LIBRETRO_CORE_OPTIONS_VERSION_MAX;
    host->language = config->language;
    host->native_pixel_formats = config->native_pixel_formats;
    host->target_sample_rate = config->target_sample_rate;
    host->fast_forwarding = false;
    host->fast_forward_inhibited = false;
    std::snprintf(host->username, sizeof(host->username), "%s", config->username != nullptr ? config->username : "");
    host->netpacket = LibretroNetpacketHost{};
    host->core_run_ahead_max = 0;   // a core offers its run-ahead again at init
    host->serialization_quirks = 0;
    host->hidden = false;
    host->savestate_context = RETRO_SAVESTATE_CONTEXT_NORMAL;
    host->text_input = LibretroTextInput{};
    host->port_layout = LibretroPortLayout{};   // a core describes its ports again at init
    // Also before set_environment: that's where cores declare their options.
    libretro_options_set_saved(&host->options, config->saved_options, config->saved_option_count);

    host_log(LogLevel::info, "Loading core %s", host->core_path);
    unsigned api_version = 0;
    host->load_error = libretro_host_open_core(host, &api_version);
    if (host->load_error == LibretroCoreError::already_loaded)
    {
        host_log(LogLevel::error, "Core %s is already loaded in this app (another host runs it): not loaded twice",
                 host->core_path);
    }
    else if (host->load_error == LibretroCoreError::api_version)
    {
        host_log(LogLevel::error, "Core uses libretro API version %u, we support %u", api_version, RETRO_API_VERSION);
    }
    if (host->load_error != LibretroCoreError::none)
    {
        return false;   // (a library that can't be opened, or a missing symbol, is logged where it's found)
    }

    libretro_host_enter(host);

    // Order matters: set_environment must come before anything else, cores
    // already call the environment from inside it (SET_SUPPORT_NO_GAME, options...).
    host->core.retro_set_environment(libretro_host_environment_callback);

    host->system_info = retro_system_info{};
    host->core.retro_get_system_info(&host->system_info);

    host->core.retro_init();
    host->core_initialized = true;

    host->core.retro_set_video_refresh(libretro_host_video_refresh_callback);
    host->core.retro_set_audio_sample(libretro_host_audio_sample_callback);
    host->core.retro_set_audio_sample_batch(libretro_host_audio_sample_batch_callback);
    host->core.retro_set_input_poll(libretro_host_input_poll_callback);
    host->core.retro_set_input_state(libretro_host_input_state_callback);

    libretro_host_leave(host);

    host_log(LogLevel::info, "Core: %s %s", safe_string(host->system_info.library_name),
             safe_string(host->system_info.library_version));
    host_log(LogLevel::info, "  extensions: %s, need_fullpath: %s, block_extract: %s",
             safe_string(host->system_info.valid_extensions),
             host->system_info.need_fullpath ? "yes" : "no",
             host->system_info.block_extract ? "yes" : "no");
    return true;
}

// ---------------------------------------------------------------------------
// Game
// ---------------------------------------------------------------------------

// A load the core refused: ports it attached while loading leave the bus,
// as at an unload (the interface's detach-on-unload covers a failed load too).
static void link_load_failed(LibretroHost* host)
{
    if (host->link != nullptr)
    {
        libretro_link_session_console_gone(host->link, host->link_console);
    }
}

// What follows a successful retro_load_game / retro_load_game_special.
static void game_loaded(LibretroHost* host)
{
    libretro_host_enter(host);
    host->av_info = retro_system_av_info{};
    host->core.retro_get_system_av_info(&host->av_info);
    libretro_host_leave(host);
    libretro_av_info_sanitize(&host->av_info);
    // A follower at free pace keeps its own clock (libretro_link_session.h).
    libretro_link_session_set_fps(host->link, host->link_console, host->av_info.timing.fps);

    libretro_host_load_memory_regions(host);
    if (host->port_layout.offered)
    {
        apply_port_adapters(host);
    }
    else
    {
        apply_port_devices(host);
    }

    const retro_game_geometry* geometry = &host->av_info.geometry;
    host_log(LogLevel::info, "Video: base %ux%u, max %ux%u, aspect %.4f, %.4f fps",
             geometry->base_width, geometry->base_height, geometry->max_width, geometry->max_height,
             static_cast<double>(geometry->aspect_ratio), host->av_info.timing.fps);
    host_log(LogLevel::info, "Audio: %.1f Hz", host->av_info.timing.sample_rate);
}

// Both ways of starting a game need a core that is initialized and no game loaded.
static bool can_load_game(const LibretroHost* host)
{
    if (!host->core_initialized)
    {
        host_log(LogLevel::error, "Load a core before loading content");
        return false;
    }
    if (host->game_loaded)
    {
        host_log(LogLevel::error, "Content is already loaded; unload it first");
        return false;
    }
    return true;
}

bool libretro_host_load_game(LibretroHost* host, const char* content_path)
{
    if (!can_load_game(host))
    {
        return false;
    }

    bool loaded = false;

    if (content_path == nullptr)
    {
        if (!host->supports_no_game)
        {
            host_log(LogLevel::error, "This core needs content (it never sent SET_SUPPORT_NO_GAME)");
            return false;
        }

        host_log(LogLevel::info, "Starting core without content");
        libretro_host_enter(host);
        loaded = host->core.retro_load_game(nullptr);
        libretro_host_leave(host);
    }
    else
    {
        if (!libretro_host_copy_path(host->content_path, sizeof(host->content_path), content_path, "Content"))
        {
            return false;
        }

        retro_game_info game = {};
        game.path = host->content_path;

        if (!host->system_info.need_fullpath)
        {
            if (!host_fs_read_file(host->content_path, &host->content_data, &host->content_size))
            {
                return false;
            }
            game.data = host->content_data;
            game.size = host->content_size;
        }

        host_log(LogLevel::info, "Loading content %s (%s)", host->content_path,
                 host->system_info.need_fullpath ? "by path" : "from memory");

        libretro_host_enter(host);
        loaded = host->core.retro_load_game(&game);
        libretro_host_leave(host);
    }

    if (!loaded)
    {
        host_log(LogLevel::error, "retro_load_game failed");
        link_load_failed(host);
        delete[] host->content_data;
        host->content_data = nullptr;
        host->content_size = 0;
        host->content_path[0] = '\0';
        return false;
    }

    host->game_loaded = true;
    if (!libretro_host_set_game_name(host))
    {
        host_log(LogLevel::warning, "No name for the game's files: SRAM and savestates aren't kept");
        host->game_name[0] = '\0';
    }
    libretro_host_set_memory_files(host);
    game_loaded(host);
    return true;
}

// Frees what a subsystem start read into memory and forgets its files.
static void free_special_content(LibretroHost* host)
{
    for (size_t i = 0; i < host->special_content.size(); i++)
    {
        delete[] host->special_content[i].data;
    }
    host->special_content.clear();
    host->subsystem_ident[0] = '\0';
}

bool libretro_host_load_game_special(LibretroHost* host, const char* ident, const char* const* paths, uint32_t path_count)
{
    if (!can_load_game(host))
    {
        return false;
    }
    const LibretroSubsystem* subsystem = libretro_subsystem_find(&host->subsystems, ident);
    if (subsystem == nullptr)
    {
        host_log(LogLevel::error, "Subsystem %s: the core has no such subsystem", safe_string(ident));
        return false;
    }
    if (path_count != subsystem->roms.size())
    {
        host_log(LogLevel::error, "Subsystem %s: %u content files given, it takes %zu", subsystem->ident, path_count,
                 subsystem->roms.size());
        return false;
    }

    // Sized once: the core gets pointers into these entries, so the vector
    // must never reallocate while the game is loaded.
    host->special_content.resize(path_count);
    std::snprintf(host->subsystem_ident, sizeof(host->subsystem_ident), "%s", subsystem->ident);
    std::vector<retro_game_info> games(path_count);
    bool ready = true;

    for (uint32_t i = 0; i < path_count && ready; i++)
    {
        const LibretroSubsystemRom* rom = &subsystem->roms[i];
        LibretroSpecialContent* content = &host->special_content[i];
        const char* path = paths[i];
        if (path == nullptr || path[0] == '\0')
        {
            if (rom->required)
            {
                host_log(LogLevel::error, "Subsystem %s: \"%s\" is required", subsystem->ident, rom->description);
                ready = false;
            }
            else
            {
                host_log(LogLevel::info, "Subsystem %s: \"%s\" left out", subsystem->ident, rom->description);
            }
            continue;   // an empty retro_game_info, as libretro asks for optional files
        }
        if (!libretro_host_copy_path(content->path, sizeof(content->path), path, "Content"))
        {
            ready = false;
            continue;
        }
        games[i].path = content->path;
        if (!rom->need_fullpath)
        {
            if (!host_fs_read_file(content->path, &content->data, &content->size))
            {
                ready = false;
                continue;
            }
            games[i].data = content->data;
            games[i].size = content->size;
        }
        host_log(LogLevel::info, "Subsystem %s: \"%s\" = %s (%s)", subsystem->ident, rom->description, content->path,
                 rom->need_fullpath ? "by path" : "from memory");
    }

    if (ready)
    {
        // The first file given stands for the game where a single path is wanted.
        for (uint32_t i = 0; i < path_count; i++)
        {
            if (host->special_content[i].path[0] != '\0')
            {
                std::snprintf(host->content_path, sizeof(host->content_path), "%s", host->special_content[i].path);
                break;
            }
        }
        host_log(LogLevel::info, "Starting subsystem %s (%s, id %u)", subsystem->ident, subsystem->description,
                 subsystem->id);
        libretro_host_enter(host);
        ready = host->core.retro_load_game_special(subsystem->id, games.data(), path_count);
        libretro_host_leave(host);
        if (!ready)
        {
            host_log(LogLevel::error, "retro_load_game_special failed");
        }
    }

    if (!ready)
    {
        link_load_failed(host);
        free_special_content(host);
        host->content_path[0] = '\0';
        return false;
    }

    host->game_loaded = true;
    if (!libretro_host_set_special_game_name(host))
    {
        host_log(LogLevel::warning, "No name for the game's files: savestates aren't kept");
        host->game_name[0] = '\0';
    }
    libretro_host_set_special_memory_files(host, subsystem);
    game_loaded(host);
    return true;
}

void libretro_host_unload_game(LibretroHost* host)
{
    if (host->game_loaded)
    {
        // Before retro_unload_game: after it, the memory pointers are gone.
        libretro_host_save_memory(host);

        libretro_host_enter(host);
        // Its netpacket session ends with its game, while the core still runs it.
        libretro_netpacket_game_gone(host);
        host->core.retro_unload_game();
        // Its link ports leave the bus (the interface says the frontend
        // detaches what is still attached when retro_unload_game returns).
        if (host->link != nullptr)
        {
            libretro_link_session_console_gone(host->link, host->link_console);
        }
        libretro_host_leave(host);
        host->game_loaded = false;
        host_log(LogLevel::info, "Content unloaded");
    }
    // A request belongs to the game: the next one starts without a keyboard.
    // Its `done` must never be called once the game is gone.
    host->text_input.mode = RETRO_EXT_TEXT_INPUT_OFF;
    host->text_input.done = nullptr;
    host->text_input.serial++;
    // The next game suggests its own adapters.
    for (uint32_t p = 0; p < LIBRETRO_PHYSICAL_PORTS_MAX; p++)
    {
        host->port_layout.suggested[p] = 0;
    }

    libretro_video_free(&host->video);
    host->views_pending = LibretroVideoViews{};   // a map belongs to the game
    libretro_audio_free(&host->audio);

    // Only now: the core may have pointed into these buffers until retro_unload_game().
    delete[] host->content_data;
    host->content_data = nullptr;
    host->content_size = 0;
    host->content_path[0] = '\0';
    free_special_content(host);
    host->game_name[0] = '\0';
    host->memory_files.clear();
    host->unreadable_states.clear();
}

// ---------------------------------------------------------------------------
// Unloading the core
// ---------------------------------------------------------------------------

// Both unloads: the core's library closed, or (kept not nullptr) handed over open.
static void unload_core(LibretroHost* host, DynamicLibrary* kept)
{
    libretro_host_unload_game(host);

    if (host->core_initialized)
    {
        libretro_host_enter(host);
        host->core.retro_deinit();
        libretro_host_leave(host);
        host->core_initialized = false;
    }

    if (host->core.library.handle != nullptr)
    {
        host_log(host->peeking ? LogLevel::debug : LogLevel::info, "Unloading core %s", host->core_path);
        release_library(&host->core.library);
        if (kept != nullptr)
        {
            *kept = host->core.library;
            host->core.library = DynamicLibrary{};   // libretro_core_unload closes nothing
        }
        libretro_core_unload(&host->core);
    }

    // The option list was declared by this core; it goes with it.
    libretro_options_free(&host->options);

    // Back to a clean state so the same LibretroHost can load another core.
    // The link wiring is the frontend's (libretro_link_session.h), not the
    // core's: it stays, or a game loaded after it was set runs unlinked and
    // its follower waits for the leader's first frame forever.
    LibretroLinkSession* link = host->link;
    uint32_t             link_console = host->link_console;
    if (link != nullptr)
    {
        libretro_link_session_core_gone(link, link_console);   // the next core asks for the interface again, or not
        libretro_netpacket_core_gone(link, link_console);
    }
    *host = LibretroHost{};
    host->link = link;
    host->link_console = link_console;
}

void libretro_host_unload_core(LibretroHost* host)
{
    unload_core(host, nullptr);
}

void libretro_host_unload_core_keep_library(LibretroHost* host, DynamicLibrary* kept)
{
    *kept = DynamicLibrary{};
    unload_core(host, kept);
}

// ---------------------------------------------------------------------------
// Running
// ---------------------------------------------------------------------------

bool libretro_host_set_port_device(LibretroHost* host, unsigned port, unsigned device)
{
    if (port >= LIBRETRO_MAX_PORTS)
    {
        host_log(LogLevel::warning, "Port %u: no such port (%u ports)", port, LIBRETRO_MAX_PORTS);
        return false;
    }
    host->port_devices[port] = device;
    if (host->game_loaded)
    {
        set_port_device(host, port);
    }
    return true;
}

bool libretro_host_set_port_adapter(LibretroHost* host, uint32_t physical, unsigned adapter)
{
    if (!host->port_layout.offered || physical >= host->port_layout.port_count)
    {
        host_log(LogLevel::warning, "Physical port %u: no adapters offered there", physical + 1);
        return false;
    }
    host->port_layout.wanted[physical] = adapter;
    if (host->game_loaded)
    {
        apply_port_adapters(host);
    }
    return true;
}

void libretro_host_set_input(LibretroHost* host, const LibretroInputState* input)
{
    host->input = *input;
}

void libretro_host_set_fast_forward(LibretroHost* host, bool fast_forwarding)
{
    host->fast_forwarding = fast_forwarding;
}

void libretro_host_set_hidden(LibretroHost* host, bool hidden)
{
    host->hidden = hidden;
}

void libretro_host_set_savestate_context(LibretroHost* host, retro_savestate_context context)
{
    host->savestate_context = context;
}

// The core's buffer for a memory region, or nullptr (size 0) if it has none.
void* libretro_host_memory_region(LibretroHost* host, unsigned id, size_t* size)
{
    libretro_host_enter(host);
    void* data = host->core.retro_get_memory_data(id);
    *size = host->core.retro_get_memory_size(id);
    libretro_host_leave(host);
    if (data == nullptr || *size == 0)
    {
        *size = 0;
        return nullptr;
    }
    return data;
}

bool libretro_host_memory(LibretroHost* host, unsigned id, const uint8_t** data, size_t* size)
{
    if (!host->game_loaded)
    {
        return false;
    }
    size_t region_size = 0;
    void* region = libretro_host_memory_region(host, id, &region_size);
    if (region == nullptr)
    {
        return false;   // *data and *size stay as the caller had them
    }
    *data = static_cast<const uint8_t*>(region);
    *size = region_size;
    return true;
}

void libretro_host_set_run_ahead(LibretroHost* host, unsigned frames)
{
    host->run_ahead_frames = frames;
}

bool libretro_host_linked(const LibretroHost* host)
{
    return host->link != nullptr && libretro_link_session_has_follower(host->link);
}

bool libretro_host_fast_forward_inhibited(const LibretroHost* host)
{
    // A netpacket core (melonDS DS) inhibits it as soon as its session
    // starts, though the game may not use it yet: held only while the
    // consoles talk (Andrés, 2026-12-27).
    if (host->netpacket.given)
    {
        return host->fast_forward_inhibited && libretro_netpacket_talking(host);
    }
    return host->fast_forward_inhibited;
}

unsigned libretro_host_run_ahead_applied(const LibretroHost* host)
{
    if (libretro_host_linked(host))
    {
        return 0;
    }
    return host->run_ahead_frames < host->core_run_ahead_max ? host->run_ahead_frames : host->core_run_ahead_max;
}

bool libretro_host_run_frame(LibretroHost* host)
{
    if (!host->game_loaded || host->shutdown_requested)
    {
        return false;
    }

    // host->audio holds only this frame's audio; the frontend consumed the last one.
    libretro_audio_clear(&host->audio);

    // A linked console runs in lockstep with its peer (libretro_link_session.h):
    // a follower told to stop runs nothing.
    if (host->link != nullptr && !libretro_link_session_frame_begin(host->link, host->link_console))
    {
        return false;
    }
    // Netpacket's start, stop and waiting packets come between frames.
    libretro_netpacket_frame(host);
    libretro_host_enter(host);
    host->core.retro_run();
    libretro_host_leave(host);
    if (host->link != nullptr)
    {
        libretro_link_session_frame_end(host->link, host->link_console);
    }

    host->stats.frames_run++;
    return true;
}
