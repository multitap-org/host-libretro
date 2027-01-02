#pragma once

// host-libretro: our libretro implementation.
//
// A LibretroHost owns one loaded core and everything the core was told or
// asked for. Lifecycle, in this order:
//
//   libretro_host_load_core()     dlopen, symbol check, set_environment, get_system_info, retro_init
//   libretro_host_load_game()     retro_load_game, retro_get_system_av_info
//     or libretro_host_load_game_special()   a subsystem: retro_load_game_special
//   libretro_host_set_input()     (each frame) what the frontend's controls say
//   libretro_host_run_frame()     (each frame) retro_run; the frame ends up in host->video,
//                                 its audio in host->audio
//   libretro_host_unload_game()   retro_unload_game
//   libretro_host_unload_core()   retro_deinit, dlclose
//
// Multi-instancing: libretro callbacks carry no userdata pointer, so the host
// keeps ONE thread_local "current instance" pointer. It is set right before
// every call into the core and cleared right after (see libretro_host_callbacks.cpp).
// The host's other global state is small and shared by every instance: the
// libraries the hosts of this process have open, under a lock
// (libretro_host.cpp: two hosts never open the same file, they would share the
// core's globals), and a thread_local flag so a core's own thread that calls
// with no current instance is logged once (libretro_host_callbacks.cpp).

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "libretro.h"
#include "libretro_audio.h"
#include "libretro_core.h"
#include "libretro_extensions.h"
#include "libretro_input.h"
#include "libretro_netpacket.h"
#include "libretro_options.h"
#include "libretro_host_peek.h"
#include "libretro_subsystem.h"
#include "libretro_video.h"

constexpr size_t LIBRETRO_PATH_MAX = 4096;
// Rewind / replay events (LibretroHostEvent): the longest text answer and
// option (key + value) kept.
constexpr size_t LIBRETRO_TEXT_ANSWER_MAX = 256;
constexpr size_t LIBRETRO_OPTION_EVENT_MAX = 256;

// What the frontend does to the core between frames that the core's state
// doesn't carry and its input doesn't say: a rewind / replay log keeps these
// next to the input (libretro_host_set_event_listener) and gives them back
// to the core in order (libretro_host_replay_event).
enum class LibretroHostEvent : uint8_t
{
    option,         // data: key '\0' value '\0'
    reset,          // no data
    keyboard,       // data: down (1), keycode (4), character (4), modifiers (2), little-endian
    text_answer,    // data: answered (1) then the text and '\0' (cancelled: just 0)
    state_loaded,   // a savestate replaced the game's state (no data); never replayed
};

// The size of a keyboard event's data, laid out as LibretroHostEvent::keyboard says.
constexpr uint32_t LIBRETRO_KEYBOARD_EVENT_SIZE = 11;

// Called after the event reached the core. `data` lives only during the call.
typedef void (*LibretroHostEventListener)(void* userdata, LibretroHostEvent event, const uint8_t* data, uint32_t size);

// Counters for debug UIs and tests.
struct LibretroHostStats
{
    uint64_t frames_run          = 0;   // retro_run calls
    uint64_t video_frames        = 0;   // video_refresh with a new image (neither counts hidden frames)
    uint64_t video_duplicates    = 0;   // video_refresh with NULL
    uint64_t video_errors        = 0;   // frames we couldn't store (bad format, HW frame, no memory)
    uint64_t audio_frames        = 0;   // stereo frames received (both audio callbacks)
    uint64_t audio_errors        = 0;   // audio callbacks whose samples we couldn't store (no memory)
    uint64_t input_polls         = 0;
};

// The picture of a hidden frame (libretro_host_set_hidden_again).
enum class LibretroHiddenPicture
{
    dropped,   // nobody sees it, nor means it later
    kept,      // the core is told not to draw; one it sends anyway is kept. Only a copy: that core
               // has drawn it already, and one that does as told sends none
    drawn,     // the core is told to draw, and it is kept
};

// Directories we hand to the core. Empty string = "not defined".
struct LibretroHostConfig
{
    const char* system_directory = "";
    const char* save_directory   = "";

    // Where the HOST keeps per-game files: SRAM/RTC in <saves>/<core>/<game>.srm
    // (.rtc) and savestates in <states>/<core>/<game>.state<N>. Empty = not kept.
    // (save_directory above is what the core is told for its OWN files.)
    const char* saves_directory  = "";
    const char* states_directory = "";
    // The <core> in those paths. Empty = the core file's own short name; a
    // renamed copy of a core (a link cable console's) gives the original's,
    // so its files are named as the game's are with the core itself.
    const char* files_core_name = "";
    // The folder under saves_directory SRAM and RTC go in (SCOPED SAVES):
    // nullptr = <core> as above, "" = saves_directory itself, or any
    // relative path ("<core>/<game>", a content folder's name).
    const char* saves_folder = nullptr;
    // The same for the savestates, under states_directory: nullptr = <core>.
    const char* states_folder = nullptr;

    // Highest core options version we tell the core about (GET_CORE_OPTIONS_VERSION):
    // 2 = v2, 1 = v1, 0 = don't answer at all, like a frontend from before
    // options existed. It only changes what the core THINKS we support (so its
    // v1/v0 fallbacks can be tested); every format is accepted regardless.
    uint32_t core_options_version = 2;

    // What GET_LANGUAGE answers: a RETRO_LANGUAGE_* value (the frontend's
    // language, so cores can show their own text in it).
    uint32_t language = 0;   // RETRO_LANGUAGE_ENGLISH

    // Video frames in the core's own pixel format (rows copied as they are)
    // instead of converted to XRGB8888 (libretro_video.h). For frontends that
    // upload each format to a matching GPU texture; others leave it off.
    bool native_pixel_formats = false;

    // What GET_TARGET_SAMPLE_RATE answers: the sample rate the frontend plays
    // at (its audio device's), so cores that can produce any rate (SameBoy)
    // make exactly that and nothing is resampled. 0 = not answered (the core
    // picks its own rate; SameBoy's own is ~2 MHz, too high to play).
    uint32_t target_sample_rate = 0;

    // Core option values the frontend kept for this core and game (its
    // options file): each applied when the core declares that option, before
    // it reads it (libretro_options_set_saved). Copied at load.
    const LibretroOptionValue* saved_options      = nullptr;
    uint32_t                   saved_option_count = 0;

    // What GET_USERNAME answers: who plays this console. "" = not answered.
    // Copied at load (cut to LIBRETRO_USERNAME_MAX - 1 bytes).
    const char* username = "";
};

constexpr uint32_t LIBRETRO_CORE_OPTIONS_VERSION_MAX = 2;

// The keyboard a core asked for (Multitap's text input extension,
// libretro_extensions.h), copied: the core's strings may be gone after the call.
// `serial` grows with every request, so a frontend sees a new one even when
// it looks like the last.
constexpr size_t LIBRETRO_TEXT_INPUT_MAX = 256;

struct LibretroTextInput
{
    uint32_t mode = RETRO_EXT_TEXT_INPUT_OFF;        // retro_ext_text_input_mode
    uint32_t type = RETRO_EXT_TEXT_INPUT_TYPE_TEXT;  // retro_ext_text_input_type
    char     prompt[LIBRETRO_TEXT_INPUT_MAX]  = {};
    char     initial[LIBRETRO_TEXT_INPUT_MAX] = {};
    uint32_t max_length = 0;                         // characters; 0 = the frontend's limit
    retro_ext_text_input_done_t done = nullptr;      // TEXT only
    uint32_t serial = 0;
};

// A core memory region the host keeps in a file (SRAM, RTC, a subsystem
// cart's save RAM). Worked out when a game loads.
constexpr size_t LIBRETRO_MEMORY_LABEL_MAX = 160;

struct LibretroMemoryFile
{
    unsigned type = 0;                              // retro_get_memory_data(type)
    char     label[LIBRETRO_MEMORY_LABEL_MAX] = {}; // for the log: "SRAM", "Game Boy ROM .sav"
    char     path[LIBRETRO_PATH_MAX] = {};
    // The file exists but could not be read at load (or can't be told: no
    // permission on its folder, host_fs_access): the core holds blank RAM,
    // and saving would overwrite the player's real save with it.
    bool     skip_save = false;
    // What the region held when it was loaded, or last written: the same
    // again is not written, so a save's date is when the player last saved,
    // and a game that never saved leaves no file.
    bool     known = false;
    uint64_t known_hash = 0;
    bool     in_file = false;   // ...and the file has it
};

// One content file of a subsystem start (libretro_host_load_game_special).
// Kept until retro_unload_game(): the core may keep pointing into it.
struct LibretroSpecialContent
{
    char     path[LIBRETRO_PATH_MAX] = {};   // empty: an optional file left out
    uint8_t* data = nullptr;                 // when the core doesn't need a path
    size_t   size = 0;
};

struct LibretroLinkSession;   // libretro_link_session.h

constexpr size_t LIBRETRO_USERNAME_MAX = 64;

struct LibretroHost
{
    LibretroCore core = {};

    // The link session this host's core is a console of (libretro_link_session.h;
    // not owned, nullptr = none: GET_LINK_INTERFACE answers false) and its
    // console number there. Set by the frontend before the core loads; kept
    // across loads.
    LibretroLinkSession* link = nullptr;
    uint32_t             link_console = 0;
    // Netpacket between the session's consoles (libretro_netpacket.h): what
    // the core gave and what it was told.
    LibretroNetpacketHost netpacket = {};
    // Why the last libretro_host_load_core failed (none after a load that
    // worked): libretro_core_error_key gives the key an app shows.
    LibretroCoreError load_error = LibretroCoreError::none;

    // Our own copies: the core may keep the pointers we give it, so these
    // must live as long as the core is loaded.
    char core_path[LIBRETRO_PATH_MAX]        = {};
    char system_directory[LIBRETRO_PATH_MAX] = {};
    char save_directory[LIBRETRO_PATH_MAX]   = {};
    char saves_directory[LIBRETRO_PATH_MAX]  = {};
    char states_directory[LIBRETRO_PATH_MAX] = {};
    char files_core_name[LIBRETRO_PATH_MAX]  = {};   // LibretroHostConfig::files_core_name
    char saves_folder[LIBRETRO_PATH_MAX]     = {};   // LibretroHostConfig::saves_folder, when given
    bool saves_folder_set                    = false;
    char states_folder[LIBRETRO_PATH_MAX]    = {};   // LibretroHostConfig::states_folder, when given
    bool states_folder_set                   = false;
    char content_path[LIBRETRO_PATH_MAX]     = {};

    // Content loaded into memory (when the core doesn't need a path).
    // Kept until retro_unload_game(): the core may keep pointing into it.
    uint8_t* content_data = nullptr;
    size_t   content_size = 0;

    // A subsystem start (libretro_host_load_game_special): its ident and its
    // content files. Empty ident = a normal start. content_path above is then
    // the first file given.
    char                                subsystem_ident[LIBRETRO_SUBSYSTEM_IDENT_MAX] = {};
    std::vector<LibretroSpecialContent> special_content;

    // The name per-game files use (SRAM, RTC, savestates): the content file's
    // name without extension, the core's name without content, or for a
    // subsystem the names of its files joined with " + " ("SGB + Tetris").
    char game_name[LIBRETRO_PATH_MAX] = {};

    // The memory regions kept in files for this game (set when it loads).
    std::vector<LibretroMemoryFile> memory_files;

    // Savestate slots whose file was there but unreadable this game
    // (libretro_host_state_unreadable), until a save over it or the next game.
    std::vector<uint32_t> unreadable_states;

    bool core_initialized = false;   // retro_init() ran
    bool game_loaded      = false;   // retro_load_game() succeeded

    // Filled from the core.
    retro_system_info    system_info = {};
    retro_system_av_info av_info     = {};

    // Video, audio and input exchanged with the core (see libretro_video.h, libretro_audio.h).
    LibretroVideoFrame  video = {};
    // Video views (RETRO_ENVIRONMENT_SET_VIDEO_VIEWS): the frontend sets
    // views_presented while it would lay a map out itself (GET_VIDEO_VIEWS_STATUS
    // answers PRESENTS); the core's latest valid map waits here and is copied into
    // `video` with the next frame it sends.
    bool                views_presented = false;
    LibretroVideoViews  views_pending   = {};
    LibretroAudioBuffer audio = {};   // this frame's audio only: cleared by every run_frame
    LibretroInputState  input = {};
    LibretroHostStats  stats = {};

    // Core options (libretro_options.h). Declared by the core in retro_set_environment,
    // kept until the core is unloaded. Frontends read this list and change values
    // with libretro_host_set_option().
    LibretroOptions options              = {};
    uint32_t        core_options_version = 2;   // copied from the config at load
    uint32_t        language = 0;               // copied from the config at load (GET_LANGUAGE)
    bool            native_pixel_formats = false;   // copied from the config at load (libretro_video.h)
    uint32_t        target_sample_rate = 0;         // copied from the config at load (GET_TARGET_SAMPLE_RATE)

    // What the core said about its input (libretro_input.h), and the device the
    // frontend plugged into each port (libretro_host_set_port_device).
    LibretroInputInfo input_info = {};

    // The core's subsystems (libretro_subsystem.h), from SET_SUBSYSTEM_INFO.
    LibretroSubsystems subsystems;
    unsigned          port_devices[LIBRETRO_MAX_PORTS] = {RETRO_DEVICE_JOYPAD, RETRO_DEVICE_JOYPAD, RETRO_DEVICE_JOYPAD,
                                                          RETRO_DEVICE_JOYPAD, RETRO_DEVICE_JOYPAD, RETRO_DEVICE_JOYPAD,
                                                          RETRO_DEVICE_JOYPAD, RETRO_DEVICE_JOYPAD};

    // stats.frames_run + 1 when the core last read a mouse (RETRO_DEVICE_MOUSE),
    // on any port; 0: it hasn't (libretro_host_reads_mouse).
    uint64_t mouse_read_frame = 0;

    // Rumble the core asked for (GET_RUMBLE_INTERFACE), per port: strong and
    // weak motor, 0..0xffff. The frontend plays it on the port's controller.
    uint16_t rumble[LIBRETRO_MAX_PORTS][2] = {};

    // Set by the core with SET_KEYBOARD_CALLBACK; nullptr = it doesn't want key events.
    retro_keyboard_event_t keyboard_callback = nullptr;

    // What the core asked for through the environment callback.
    retro_pixel_format pixel_format       = RETRO_PIXEL_FORMAT_0RGB1555;   // libretro's default
    bool               supports_no_game   = false;
    bool               shutdown_requested = false;
    bool               fast_forwarding    = false;   // what GET_FASTFORWARDING answers (libretro_host_set_fast_forward)
    // SET_FASTFORWARDING_OVERRIDE's inhibit_toggle: the core asks the
    // frontend not to fast forward (melonDS DS while netpacket runs).
    bool               fast_forward_inhibited = false;
    char               username[LIBRETRO_USERNAME_MAX] = {};   // GET_USERNAME (LibretroHostConfig::username)
    bool               peeking            = false;   // libretro_host_peek_core: environment calls logged at debug level only
    // The last status line the core sent (SET_MESSAGE_EXT, RETRO_MESSAGE_TYPE_STATUS):
    // cores resend it every frame (melonDS DS), so it is logged only when it changes.
    std::string        last_status_message;

    // Multitap's run-ahead extension (libretro_extensions.h): a core with its
    // own run-ahead lets the frontend drive it instead of a core option.
    unsigned           core_run_ahead_max = 0;   // the most the core does; 0 = it didn't offer

    // Savestates in memory, for rollback (netplay) and run-ahead done by the
    // frontend: what the core says about its states, frames run without
    // output, and what kind of save the core is told this is.
    uint64_t                serialization_quirks = 0;   // RETRO_SERIALIZATION_QUIRK_* (SET_SERIALIZATION_QUIRKS)
    LibretroHostEventListener event_listener = nullptr;  // libretro_host_set_event_listener
    void*                     event_userdata = nullptr;
    bool                    hidden = false;             // libretro_host_set_hidden: no video, no audio
    LibretroHiddenPicture   hidden_picture = LibretroHiddenPicture::dropped;   // while hidden
    // The game that runs is another device's (rollback netplay's guest loaded
    // the host's state): libretro_host_save_memory writes nothing over this
    // device's own saves. Set by the frontend; off again when the game is unloaded.
    bool                    saves_off = false;
    bool                    rolls_back = false;         // a LibretroRollback plays it: no run-ahead of its own
    // The clock its cartridge reads (libretro_host_calendar.h): the time its
    // game was loaded, in nanoseconds since 1970, and the time zone then, in seconds east of UTC.
    bool                    calendar_asked  = false;    // its core asked for it, so it can hold the clock (set while it loads)
    int64_t                 calendar_start  = 0;
    int32_t                 calendar_offset = 0;
    int64_t                 calendar_ahead  = 0;        // seconds: for tests, another device's clock
    retro_savestate_context savestate_context = RETRO_SAVESTATE_CONTEXT_NORMAL;
    unsigned           run_ahead_frames   = 0;   // what the frontend wants (libretro_host_set_run_ahead)

    // Multitap's text input extension: the keyboard the core wants now
    // (OFF when none). Frontends read it; a TEXT request is answered with
    // libretro_host_text_input_answer().
    LibretroTextInput  text_input = {};

    // Environment statistics (for logging and the debug UI later).
    // Indexed by the command number without the EXPERIMENTAL/PRIVATE bits.
    uint32_t environment_call_counts[256] = {};
    uint32_t extension_call_counts[256] = {};   // Multitap's private calls, by their low byte
};

// --- Lifecycle (libretro_host.cpp) ------------------------------------------

// False when the core can't start; host->load_error says why. A core library
// another host in this process has loaded now (however its path is spelled:
// a symlink, "dir//core.so"; the linked core too) is refused with
// already_loaded and a log line: a libretro core is one global instance, and
// a second retro_set_environment / retro_init on it would break the first.
// Once that host unloads it, it loads again (also when the OS keeps the
// library mapped after closing it, as with some C++ cores).
bool libretro_host_load_core(LibretroHost* host, const char* core_path, const LibretroHostConfig* config);

// content_path == nullptr starts the core without content (needs SET_SUPPORT_NO_GAME).
bool libretro_host_load_game(LibretroHost* host, const char* content_path);

// Starts subsystem `ident` (one of host->subsystems) with its content files:
// `paths[i]` for the subsystem's roms[i], `path_count` = its number of
// files. nullptr or "" leaves an optional file out (the core gets an empty
// retro_game_info); a required one can't be. Each file's memory regions are
// kept as <saves>/<core>/<that file's name>.<extension>, so a cart's save
// follows the cart; savestates use game_name.
bool libretro_host_load_game_special(LibretroHost* host, const char* ident, const char* const* paths, uint32_t path_count);

// Both are safe to call when nothing is loaded.
void libretro_host_unload_game(LibretroHost* host);
void libretro_host_unload_core(LibretroHost* host);
// The same, but the core's library stays open, handed to *kept; the caller
// closes it (dynamic_library_close) when it is safe. For a copy of a core
// that leaves something of the whole process pointing into its code after
// retro_deinit: melonDS's JIT chains the process's crash handler (SIGSEGV)
// through every copy that ran, so a copy's code must stay until the copies
// loaded before it are gone (piccolo: a link console's, until the game ends).
void libretro_host_unload_core_keep_library(LibretroHost* host, DynamicLibrary* kept);

// --- Running (libretro_host.cpp) --------------------------------------------

// Replaces the input the core will see on its next input_state calls.
void libretro_host_set_input(LibretroHost* host, const LibretroInputState* input);

// Plugs `device` (RETRO_DEVICE_JOYPAD, or a type the core listed in
// input_info for that port) into `port`. Kept, and passed to the core with
// retro_set_controller_port_device now if a game is loaded, else right after
// the game loads; one the core doesn't list for the port becomes the first it
// lists (libretro_input_port_device), and port_devices says which it was.
// The core may send new input descriptors in reply. False
// for a port past LIBRETRO_MAX_PORTS.
bool libretro_host_set_port_device(LibretroHost* host, unsigned port, unsigned device);

// Tells the core whether the frontend is fast-forwarding (GET_FASTFORWARDING).
// The frontend runs the extra frames itself; this is only what the core is told
// (some cores skip work while fast-forwarding).
void libretro_host_set_fast_forward(LibretroHost* host, bool fast_forwarding);

// Frames run while hidden make no picture and no sound (GET_AUDIO_VIDEO_ENABLE
// answers 0; what the core sends anyway is dropped): frames nobody sees.
void libretro_host_set_hidden(LibretroHost* host, bool hidden);
// Hidden too, but the frames are ones a rollback runs again before one that is
// shown: no sound, and `picture` says what comes of the picture.
void libretro_host_set_hidden_again(LibretroHost* host, LibretroHiddenPicture picture);

// What GET_SAVESTATE_CONTEXT answers (NORMAL, RUNAHEAD_SAME_INSTANCE,
// ROLLBACK_NETPLAY).
void libretro_host_set_savestate_context(LibretroHost* host, retro_savestate_context context);

// Run-ahead frames the frontend wants (its RUN-AHEAD setting). Applied by a
// core that does its own run-ahead and offered it (libretro_extensions.h); the
// core never gets more than it said it does.
void libretro_host_set_run_ahead(LibretroHost* host, unsigned frames);

// What's applied now: 0 if the core has no run-ahead of its own, or while
// the console is linked.
unsigned libretro_host_run_ahead_applied(const LibretroHost* host);

// The console is linked to another that is running (a console of its
// session has joined the lockstep, or a remote one is on its netpacket
// network: libretro_netpacket_net_linked). Then it loads no state and runs no run-ahead: a console that
// jumps in time alone leaves its peer behind (the link desyncs).
bool libretro_host_linked(const LibretroHost* host);
// The core asked the frontend not to fast forward (SET_FASTFORWARDING_OVERRIDE's
// inhibit_toggle; melonDS DS while netpacket runs). For a netpacket core, only
// while its console got a packet from a peer in the last
// LIBRETRO_NETPACKET_TALKING: the session starts before the game uses it.
bool libretro_host_fast_forward_inhibited(const LibretroHost* host);

// The game that runs plays with a mouse: its core read one (RETRO_DEVICE_MOUSE)
// in the last LIBRETRO_MOUSE_READ_FRAMES it ran. By what it reads, not by the
// port's device: DOSBox Pure reads one whatever is plugged in.
constexpr uint64_t LIBRETRO_MOUSE_READ_FRAMES = 60;
bool libretro_host_reads_mouse(const LibretroHost* host);

// One of the core's memory areas (RETRO_MEMORY_SYSTEM_RAM...), or false.
bool libretro_host_memory(LibretroHost* host, unsigned id, const uint8_t** data, size_t* size);

// Runs one frame (retro_run). Needs a loaded game. Returns false if nothing
// could run (no game, or the core asked to shut down). Afterwards host->audio
// holds exactly the audio this frame produced; play or drop it before the next call.
bool libretro_host_run_frame(LibretroHost* host);

// --- Per-game files (libretro_host_files.cpp) -------------------------------

// A core's short name, as save files and settings use it: "snes9x" from
// ".../snes9x_libretro.so". False if it doesn't fit in `out`.
bool libretro_core_short_name(const char* core_path, char* out, size_t out_size);

// The name a subsystem start goes by: its files' names joined with " + "
// ("SGB + Tetris"), empty ones left out. False, and `out` empty, if there is
// none or it doesn't fit. One rule for the savestates' names (the host) and
// the core options' game layer (core_session_special_game_name).
bool libretro_join_game_names(const std::vector<std::string>* names, char* out, size_t out_size);

// Writes the core's save RAM (and RTC, if any) to <saves_directory>/<saves folder>/<game>.srm
// (.rtc) now, if it changed since it was loaded or last written. Also done
// automatically when the game is unloaded; call this too every so often so a
// crash loses little. Returns false if anything failed (logged).
bool libretro_host_save_memory(LibretroHost* host);

// A save file of this game (SRAM, RTC, a subsystem cart's) is there but could
// not be read when it loaded (no permission on it or its folder, an I/O
// error): the game runs as a new one, and that file is not written this
// session, so the real save is kept. For the app to tell the player (an
// unreadable save must not look like a new game). False when nothing runs.
bool libretro_host_save_unreadable(const LibretroHost* host);

// --- Savestates (libretro_host_states.cpp) ----------------------------------

// Savestates: retro_serialize into <states_directory>/<core>/<game>.state<slot>,
// and back with retro_unserialize. Call between frames.
// Return false if the core can't (serialize size 0), states_directory is
// empty, or a file operation failed; the reason is logged.
// Any slot number, one file each: how many a frontend offers is its own limit
// (Andrés, 2026-11-25: the host takes any slot, the frontend decides the range).
// A slot whose file is there but unreadable isn't loaded
// (libretro_host_state_unreadable says so); a save of it, which the player
// asked for, writes over it when the folder allows.
bool libretro_host_save_state(LibretroHost* host, uint32_t slot);
bool libretro_host_load_state(LibretroHost* host, uint32_t slot);

// Was `slot`'s file found unreadable this game (no permission on it or its
// folder, an I/O error), by a load or a save of it? Then it is not an empty
// slot: the app says so instead of "empty". A save that worked or the next
// game forgets it. Ask it after a load or save returned false.
bool libretro_host_state_unreadable(const LibretroHost* host, uint32_t slot);

// The file a slot uses (whether or not it exists yet). False if states_directory is empty.
bool libretro_host_state_path(const LibretroHost* host, uint32_t slot, char* out, size_t out_size);

// The size the core needs now (0: no game, or no savestates).
size_t libretro_host_state_size(LibretroHost* host);

// The game's state into `state`, resized to the size written (its memory only
// grows): use state->size(), not a size asked before. False if the core can't.
bool libretro_host_serialize(LibretroHost* host, std::vector<uint8_t>* state);

// The same into memory the caller holds (a rewind slot): `size` must be at
// least libretro_host_state_size(). No allocation.
bool libretro_host_serialize_to(LibretroHost* host, uint8_t* data, size_t size);

bool libretro_host_unserialize(LibretroHost* host, const uint8_t* state, size_t size);   // false while linked
// The same for a linked console, whose peer goes back with it: only for the two
// of a pair (libretro_link_pair.h, libretro_rollback_load_snapshot_linked).
bool libretro_host_unserialize_linked(LibretroHost* host, const uint8_t* state, size_t size);

// A savestate the frontend kept in memory loaded as the player's own load
// (UNDO LOAD STATE): like libretro_host_load_state, the listener hears
// state_loaded (the rewind history jumps there). False if the core refused it.
bool libretro_host_load_state_memory(LibretroHost* host, const uint8_t* state, size_t size);

// --- Events (libretro_host_events.cpp) --------------------------------------

// Every option change, reset, keyboard event, text answer and savestate
// load from now on is told to `listener` (nullptr: none). libretro_host_unserialize
// (the frontend's own memory states) isn't an event.
void libretro_host_set_event_listener(LibretroHost* host, LibretroHostEventListener listener, void* userdata);

// retro_reset: the core's "reset button". Does nothing if no game is loaded.
void libretro_host_reset(LibretroHost* host);

// Changes a core option. The core sees it on its next GET_VARIABLE_UPDATE /
// GET_VARIABLE (usually during the next retro_run). Fails (logged) for an
// unknown key or a value that isn't one of the option's values.
bool libretro_host_set_option(LibretroHost* host, const char* key, const char* value);

// Forwards one key event to the core's keyboard callback, if it registered
// one (SET_KEYBOARD_CALLBACK). keycode = RETROK_*, character = the UTF-32
// character typed (0 if none), modifiers = RETROKMOD_* bits. Typed text can
// come as key-down events with keycode RETROK_UNKNOWN and only a character.
// Call outside retro_run (between frames). Returns false if the core has no callback.
bool libretro_host_keyboard_event(LibretroHost* host, bool down, unsigned keycode, uint32_t character, uint16_t modifiers);

// Answers the core's TEXT request (host->text_input) with what was typed
// (UTF-8), or nullptr if the user cancelled; the request is then OFF. Call
// between frames. Does nothing if no TEXT request is pending.
void libretro_host_text_input_answer(LibretroHost* host, const char* text);

// Gives a recorded event back to the core (option, reset, keyboard, text
// answer; state_loaded is ignored). The listener hears it again. False if
// the data is malformed or the core refused it.
bool libretro_host_replay_event(LibretroHost* host, LibretroHostEvent event, const uint8_t* data, uint32_t size);
