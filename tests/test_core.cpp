// A minimal libretro core used to test host-libretro. Not an emulator.
//
// It behaves like a typical real core during startup:
//   - calls the environment from inside retro_set_environment (log interface,
//     SET_SUPPORT_NO_GAME, SET_VARIABLES) like many cores do,
//   - asks for directories and a pixel format in retro_init,
//   - accepts content from memory and checks it arrived intact,
//   - reports a 320x240 @ 60 fps, 48 kHz AV info,
//   - declares its input like a console core: two ports (a joypad and a
//     six-button pad, a subclass), input descriptors that change with the
//     port's device, rumble; retro_run reports what GET_INPUT_MAX_USERS and
//     GET_INPUT_DEVICE_CAPABILITIES answered through port 0's rumble (strong =
//     max users, weak = the low 16 bits of the capabilities), so a test can see it.
//   - has a subsystem, "testlink": two carts started together, the first one
//     required and from memory, the second optional and by path, each with
//     its own save memory (types 0x100 and 0x101). Its first frame says
//     whether cart A's save came back from a file. A second entry without an
//     ident must be dropped by the host.
//
// Build variants (CMake):
//   test_core                 the normal core
//   test_core_missing_symbol  built with TEST_CORE_OMIT_RUN: no retro_run export,
//                             so the host must refuse to load it.
//   test_core_api_version     built with TEST_CORE_API_VERSION=0: reports
//                             another libretro API version, refused too.
//
// Global state is normal for a libretro core (the API has no instance
// pointer), so this file uses file-local statics on purpose.

#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "libretro.h"
#include "libretro_extensions.h"

static retro_environment_t g_environment = nullptr;
static retro_log_printf_t  g_log         = nullptr;

// Input (see the header comment).
constexpr unsigned TEST_CORE_DEVICE_SIX_BUTTON = RETRO_DEVICE_SUBCLASS(RETRO_DEVICE_JOYPAD, 0);
static retro_set_rumble_state_t g_rumble       = nullptr;
static unsigned                 g_max_users    = 0;
static uint64_t                 g_capabilities = 0;
static unsigned                 g_port0_device = RETRO_DEVICE_JOYPAD;

// Subsystem (see the header comment).
constexpr unsigned TEST_CORE_SUBSYSTEM_LINK = 0x10;
constexpr unsigned TEST_CORE_MEMORY_CART_A  = 0x100;
constexpr unsigned TEST_CORE_MEMORY_CART_B  = 0x101;
static const char  CART_A_SAVE[] = "MULTITAP cart A save";
static bool    g_special_loaded = false;
static bool    g_special_checked = false;
static uint8_t g_cart_a_ram[32] = {};
static uint8_t g_cart_b_ram[8] = {};

// The controls port 0 has with its current device (three for the joypad,
// five for the six-button pad), plus one on port 1.
static void send_input_descriptors()
{
    static const retro_input_descriptor joypad[] = {
        { 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_B, "Jump" },
        { 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_Y, "Run" },
        { 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_START, "Pause" },
        { 1, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_B, "Player 2 Jump" },
        { 0, 0, 0, 0, nullptr },
    };
    static const retro_input_descriptor six_button[] = {
        { 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_B, "Low Kick" },
        { 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_A, "Mid Kick" },
        { 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_Y, "Low Punch" },
        { 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_X, "Mid Punch" },
        { 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_START, "Pause" },
        { 1, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_B, "Player 2 Jump" },
        { 0, 0, 0, 0, nullptr },
    };
    const retro_input_descriptor* list = g_port0_device == TEST_CORE_DEVICE_SIX_BUTTON ? six_button : joypad;
    g_environment(RETRO_ENVIRONMENT_SET_INPUT_DESCRIPTORS, const_cast<retro_input_descriptor*>(list));
}

static void core_log(retro_log_level level, const char* format, ...)
{
    if (g_log == nullptr)
    {
        return;
    }
    char message[512] = {};
    va_list args;
    va_start(args, format);
    std::vsnprintf(message, sizeof(message), format, args);
    va_end(args);
    g_log(level, "%s", message);
}

// ---------------------------------------------------------------------------
// Setup
// ---------------------------------------------------------------------------

void retro_set_environment(retro_environment_t callback)
{
    g_environment = callback;

    retro_log_callback log_callback = {};
    if (g_environment(RETRO_ENVIRONMENT_GET_LOG_INTERFACE, &log_callback))
    {
        g_log = log_callback.log;
    }

    bool no_game = true;
    g_environment(RETRO_ENVIRONMENT_SET_SUPPORT_NO_GAME, &no_game);

    // Old-style core options. The host doesn't implement options yet, so this
    // should be logged as "NOT handled" and the core must cope.
    static const retro_variable variables[] = {
        { "test_core_speed", "Speed; normal|fast" },
        { nullptr, nullptr },
    };
    g_environment(RETRO_ENVIRONMENT_SET_VARIABLES, const_cast<retro_variable*>(variables));

    static const retro_controller_description port0_types[] = {
        { "Test Joypad", RETRO_DEVICE_JOYPAD },
        { "Test Six Button Pad", TEST_CORE_DEVICE_SIX_BUTTON },
    };
    static const retro_controller_description port1_types[] = {
        { "Test Joypad", RETRO_DEVICE_JOYPAD },
    };
    static const retro_controller_info controllers[] = {
        { port0_types, 2 },
        { port1_types, 1 },
        { nullptr, 0 },
    };
    g_environment(RETRO_ENVIRONMENT_SET_CONTROLLER_INFO, const_cast<retro_controller_info*>(controllers));

    static const retro_subsystem_memory_info cart_a_memory[] = {
        { "sava", TEST_CORE_MEMORY_CART_A },
    };
    static const retro_subsystem_memory_info cart_b_memory[] = {
        { ".savb", TEST_CORE_MEMORY_CART_B },   // with a dot: the host must cope
    };
    static const retro_subsystem_rom_info link_roms[] = {
        { "Test Cart A", "bin", false, false, true, cart_a_memory, 1 },
        { "Test Cart B", "bin|txt", true, false, false, cart_b_memory, 1 },
    };
    static const retro_subsystem_info subsystems[] = {
        { "Test Link", "testlink", link_roms, 2, TEST_CORE_SUBSYSTEM_LINK },
        { "No Ident", nullptr, link_roms, 1, 0x11 },
        { nullptr, nullptr, nullptr, 0, 0 },
    };
    g_environment(RETRO_ENVIRONMENT_SET_SUBSYSTEM_INFO, const_cast<retro_subsystem_info*>(subsystems));
}

// A tiny game for the host's savestates: a frame counter, kept as the
// "system RAM" (RETRO_MEMORY_SYSTEM_RAM), saved and loaded as the state, and
// drawn as a 4x2 picture when the frontend wants video. Next to it in the
// state, a mix of what changed the game: port 0's buttons each frame, the
// speed option, resets (so a rewind replay can be checked exactly).
static retro_video_refresh_t g_video = nullptr;
static retro_input_poll_t    g_input_poll  = nullptr;
static retro_input_state_t   g_input_state = nullptr;
static uint32_t g_frame = 0;
static uint32_t g_mix   = 0;
[[maybe_unused]] static bool g_fast = false;   // unused without retro_run (TEST_CORE_OMIT_RUN)
static uint8_t g_ram[16] = {};
static uint8_t g_save_ram[32] = {};   // a normal start's save RAM (kept by the host in <game>.srm)
#if !defined(TEST_CORE_OMIT_RUN)
static int g_context_last = -1;   // what retro_run last logged
#endif

static void ram_from_frame(void)
{
    for (uint32_t i = 0; i < sizeof(g_ram); i++)
    {
        g_ram[i] = static_cast<uint8_t>((g_frame >> (8 * (i % 4))) + i * 7);
    }
}

void retro_set_video_refresh(retro_video_refresh_t callback)            { g_video = callback; }
void retro_set_audio_sample(retro_audio_sample_t callback)              { (void)callback; }
void retro_set_audio_sample_batch(retro_audio_sample_batch_t callback)  { (void)callback; }
void retro_set_input_poll(retro_input_poll_t callback)                  { g_input_poll = callback; }
void retro_set_input_state(retro_input_state_t callback)                { g_input_state = callback; }

unsigned retro_api_version(void)
{
#if defined(TEST_CORE_API_VERSION)
    return TEST_CORE_API_VERSION;
#else
    return RETRO_API_VERSION;
#endif
}

void retro_get_system_info(retro_system_info* info)
{
    info->library_name     = "multitap test core";
    info->library_version  = "1";
    info->valid_extensions = "bin|txt";
    info->need_fullpath    = false;
    info->block_extract    = false;
}

// Multitap's port adapters extension, with TEST_CORE_PORT_ADAPTERS=1 in the
// environment (so the other tests keep the plain controller info): port 1
// takes a tap or a two-port "four score", port 2 a tap; games suggest a tap
// on port 2.
static const unsigned TEST_TAP = 1;
static const unsigned TEST_FOUR_SCORE = 2;
static bool g_port_adapters = false;

static void set_adapters(const retro_ext_adapter_choice* choices, unsigned count)
{
    char text[128] = {};
    size_t used = 0;
    for (unsigned p = 0; p < count && used < sizeof(text); p++)
    {
        int written = 0;
        if (choices[p].first_port == RETRO_EXT_PORT_UNUSED)
        {
            written = std::snprintf(text + used, sizeof(text) - used, " %u=taken", p + 1);
        }
        else
        {
            written = std::snprintf(text + used, sizeof(text) - used, " %u=%u@%u", p + 1, choices[p].adapter,
                                    choices[p].first_port);
        }
        used += written > 0 ? static_cast<size_t>(written) : 0;
    }
    core_log(RETRO_LOG_INFO, "adapters:%s\n", text);
}

static void offer_port_adapters(void)
{
    const char* wanted = std::getenv("TEST_CORE_PORT_ADAPTERS");
    if (wanted == nullptr || std::strcmp(wanted, "1") != 0)
    {
        return;
    }
    static const retro_controller_description port1_types[] = {
        { "Test Joypad", RETRO_DEVICE_JOYPAD },
        { "Test Six Button Pad", TEST_CORE_DEVICE_SIX_BUTTON },
    };
    static const retro_controller_description pad_only[] = {
        { "Test Joypad", RETRO_DEVICE_JOYPAD },
    };
    static const retro_ext_adapter port1_adapters[] = {
        { TEST_TAP, "Test Tap", 4, 0, pad_only, 1 },
        { TEST_FOUR_SCORE, "Test Four Score", 4, RETRO_EXT_ADAPTER_TAKES_NEXT_PORT, pad_only, 1 },
    };
    static const retro_ext_adapter port2_adapters[] = {
        { TEST_TAP, "Test Tap", 4, 0, pad_only, 1 },
    };
    static const retro_ext_physical_port ports[] = {
        { "Port 1", port1_types, 2, port1_adapters, 2 },
        { "Port 2", pad_only, 1, port2_adapters, 1 },
    };
    retro_ext_port_adapters description = { ports, 2, set_adapters };
    g_port_adapters = g_environment(RETRO_ENVIRONMENT_EXT_SET_PORT_ADAPTERS, &description);
    core_log(RETRO_LOG_INFO, "port adapters: %s\n", g_port_adapters ? "driven by the frontend" : "not taken");
}

static bool g_run_ahead_driven = false;   // the frontend drives our "internal run-ahead" (libretro_extensions.h)
#if !defined(TEST_CORE_OMIT_RUN)
static unsigned g_run_ahead_last = 0xFFFFFFFFu;   // what retro_run last logged
#endif

void retro_init(void)
{
    // Its states are this machine's u32 as is: endian-dependent.
    uint64_t quirks = RETRO_SERIALIZATION_QUIRK_ENDIAN_DEPENDENT;
    g_environment(RETRO_ENVIRONMENT_SET_SERIALIZATION_QUIRKS, &quirks);
    g_frame = 0;
    g_mix   = 0;
    ram_from_frame();
    // A core with its own run-ahead, up to 3 frames, offers it to the frontend.
    unsigned most = 3;
    g_run_ahead_driven = g_environment(RETRO_ENVIRONMENT_EXT_SET_RUN_AHEAD, &most);
    core_log(RETRO_LOG_INFO, "run-ahead offered: %s\n", g_run_ahead_driven ? "the frontend drives it" : "not taken");
    offer_port_adapters();

    const char* system_directory = nullptr;
    g_environment(RETRO_ENVIRONMENT_GET_SYSTEM_DIRECTORY, &system_directory);
    core_log(RETRO_LOG_INFO, "system directory: %s\n", system_directory != nullptr ? system_directory : "(none)");

    // The rate the frontend plays at, if it says (cores like SameBoy produce that rate).
    unsigned target_rate = 0;
    if (g_environment(RETRO_ENVIRONMENT_GET_TARGET_SAMPLE_RATE, &target_rate))
    {
        core_log(RETRO_LOG_INFO, "target sample rate: %u\n", target_rate);
    }
    else
    {
        core_log(RETRO_LOG_INFO, "target sample rate: not answered\n");
    }

    retro_pixel_format format = RETRO_PIXEL_FORMAT_XRGB8888;
    if (!g_environment(RETRO_ENVIRONMENT_SET_PIXEL_FORMAT, &format))
    {
        core_log(RETRO_LOG_ERROR, "XRGB8888 refused\n");
    }

    // An unsupported pixel format value must be refused.
    retro_pixel_format bogus = static_cast<retro_pixel_format>(77);
    if (g_environment(RETRO_ENVIRONMENT_SET_PIXEL_FORMAT, &bogus))
    {
        core_log(RETRO_LOG_ERROR, "host accepted an invalid pixel format\n");
    }

    retro_variable variable = { "test_core_speed", nullptr };
    if (!g_environment(RETRO_ENVIRONMENT_GET_VARIABLE, &variable))
    {
        core_log(RETRO_LOG_INFO, "no value for test_core_speed, using default\n");
    }

    retro_rumble_interface rumble = {};
    if (g_environment(RETRO_ENVIRONMENT_GET_RUMBLE_INTERFACE, &rumble))
    {
        g_rumble = rumble.set_rumble_state;
    }
    g_environment(RETRO_ENVIRONMENT_GET_INPUT_MAX_USERS, &g_max_users);
    g_environment(RETRO_ENVIRONMENT_GET_INPUT_DEVICE_CAPABILITIES, &g_capabilities);

    // A command number nobody defines: must come back "not handled".
    g_environment(9999, nullptr);

    // Specified with NULL data (the return value is the answer): must NOT be
    // reported as a core bug. Regression test for a host bug found 2026-11-11.
    g_environment(RETRO_ENVIRONMENT_GET_INPUT_BITMASKS, nullptr);

    // A command that needs data, sent with NULL: the host must refuse it, not crash.
    if (g_environment(RETRO_ENVIRONMENT_GET_CAN_DUPE, nullptr))
    {
        core_log(RETRO_LOG_ERROR, "host accepted GET_CAN_DUPE with NULL data\n");
    }
}

void retro_deinit(void)
{
    core_log(RETRO_LOG_INFO, "deinit\n");
    g_environment = nullptr;
    g_log = nullptr;
}

// ---------------------------------------------------------------------------
// Content
// ---------------------------------------------------------------------------

bool retro_load_game(const retro_game_info* game)
{
    g_port0_device = RETRO_DEVICE_JOYPAD;
    send_input_descriptors();
    if (g_port_adapters)
    {
        unsigned suggested[2] = { 0, TEST_TAP };   // "this game wants a tap on port 2"
        g_environment(RETRO_ENVIRONMENT_EXT_SUGGEST_PORT_ADAPTERS, suggested);
    }
    if (game == nullptr)
    {
        core_log(RETRO_LOG_INFO, "started without content\n");
        return true;
    }

    if (game->data == nullptr)
    {
        core_log(RETRO_LOG_ERROR, "need_fullpath is false but no data was passed\n");
        return false;
    }

    // The test content starts with this marker; anything else is rejected,
    // which also exercises the host's "load failed" path.
    static const char marker[] = "MULTITAP";
    if (game->size < sizeof(marker) - 1 || std::memcmp(game->data, marker, sizeof(marker) - 1) != 0)
    {
        core_log(RETRO_LOG_ERROR, "content does not start with MULTITAP (%zu bytes)\n", game->size);
        return false;
    }

    core_log(RETRO_LOG_INFO, "content OK: %s, %zu bytes\n", game->path != nullptr ? game->path : "(no path)", game->size);

    const char* message_text = "test core: content loaded";
    retro_message message = { message_text, 60 };
    g_environment(RETRO_ENVIRONMENT_SET_MESSAGE, &message);
    return true;
}

bool retro_load_game_special(unsigned type, const retro_game_info* info, size_t count)
{
    if (type != TEST_CORE_SUBSYSTEM_LINK || count != 2 || info == nullptr)
    {
        core_log(RETRO_LOG_ERROR, "special: unexpected subsystem %u with %zu files\n", type, count);
        return false;
    }
    // Cart A comes from memory and carries the marker.
    static const char marker[] = "MULTITAP";
    const retro_game_info* cart_a = &info[0];
    if (cart_a->data == nullptr || cart_a->size < sizeof(marker) - 1 ||
        std::memcmp(cart_a->data, marker, sizeof(marker) - 1) != 0)
    {
        core_log(RETRO_LOG_ERROR, "special: cart A missing or without the marker\n");
        return false;
    }
    // Cart B, when given, comes by path only (need_fullpath); left out, all empty.
    const retro_game_info* cart_b = &info[1];
    const char* cart_b_state = "left out";
    if (cart_b->path != nullptr)
    {
        if (cart_b->data != nullptr)
        {
            core_log(RETRO_LOG_ERROR, "special: cart B came with data, it needs a path\n");
            return false;
        }
        cart_b_state = cart_b->path;
    }
    else if (cart_b->data != nullptr || cart_b->size != 0)
    {
        core_log(RETRO_LOG_ERROR, "special: cart B left out but not empty\n");
        return false;
    }
    core_log(RETRO_LOG_INFO, "special: testlink, cart A %zu bytes, cart B %s\n", cart_a->size, cart_b_state);
    std::memset(g_cart_a_ram, 0, sizeof(g_cart_a_ram));
    std::memset(g_cart_b_ram, 0, sizeof(g_cart_b_ram));
    g_special_loaded = true;
    g_special_checked = false;
    return true;
}

void retro_unload_game(void)
{
    core_log(RETRO_LOG_INFO, "unload game\n");
    g_special_loaded = false;
}

void retro_get_system_av_info(retro_system_av_info* info)
{
    info->geometry.base_width   = 320;
    info->geometry.base_height  = 240;
    info->geometry.max_width    = 320;
    info->geometry.max_height   = 240;
    info->geometry.aspect_ratio = 4.0f / 3.0f;
    info->timing.fps            = 60.0;
    info->timing.sample_rate    = 48000.0;
}

// ---------------------------------------------------------------------------
// Everything else: required exports, not used by the tests yet
// ---------------------------------------------------------------------------

void retro_set_controller_port_device(unsigned port, unsigned device)
{
    core_log(RETRO_LOG_INFO, "port %u device %u\n", port, device);
    if (port == 0)
    {
        g_port0_device = device;
        send_input_descriptors();
    }
}

void retro_reset(void)
{
    g_mix ^= 0xABCD1234u;
}

#if !defined(TEST_CORE_OMIT_RUN)
// Multitap's text input extension: the keyboard on frame 1 (KEYS), a name on
// frame 2 (TEXT), answered by the frontend between frames.
static unsigned g_frames_run = 0;

static void text_input_done(const char* text)
{
    if (text != nullptr)
    {
        core_log(RETRO_LOG_INFO, "text input answer: %s\n", text);
    }
    else
    {
        core_log(RETRO_LOG_INFO, "text input cancelled\n");
    }
}

static void ask_for_text_input(void)
{
    g_frames_run++;
    if (g_frames_run == 1)
    {
        retro_ext_text_input keys = { RETRO_EXT_TEXT_INPUT_KEYS, RETRO_EXT_TEXT_INPUT_TYPE_TEXT, nullptr, nullptr, 0, nullptr };
        bool taken = g_environment(RETRO_ENVIRONMENT_EXT_SET_TEXT_INPUT, &keys);
        core_log(RETRO_LOG_INFO, "text input KEYS: %s\n", taken ? "taken" : "not taken");
    }
    else if (g_frames_run == 2)
    {
        retro_ext_text_input name = { RETRO_EXT_TEXT_INPUT_TEXT, RETRO_EXT_TEXT_INPUT_TYPE_TEXT, "NAME", "LINK", 8, text_input_done };
        bool taken = g_environment(RETRO_ENVIRONMENT_EXT_SET_TEXT_INPUT, &name);
        core_log(RETRO_LOG_INFO, "text input TEXT: %s\n", taken ? "taken" : "not taken");
    }
}

void retro_run(void)
{
    ask_for_text_input();
    // The host loads save memory after retro_load_game_special returns: look
    // at it on the first frame, then leave our save for the next run.
    if (g_special_loaded && !g_special_checked)
    {
        g_special_checked = true;
        bool restored = std::memcmp(g_cart_a_ram, CART_A_SAVE, sizeof(CART_A_SAVE)) == 0;
        core_log(RETRO_LOG_INFO, "special: cart A save %s\n", restored ? "restored" : "new");
        std::memcpy(g_cart_a_ram, CART_A_SAVE, sizeof(CART_A_SAVE));
    }
    if (g_run_ahead_driven)
    {
        unsigned frames = 0;
        g_environment(RETRO_ENVIRONMENT_EXT_GET_RUN_AHEAD, &frames);
        if (frames != g_run_ahead_last)
        {
            core_log(RETRO_LOG_INFO, "run-ahead frames: %u\n", frames);
            g_run_ahead_last = frames;
        }
    }
    bool updated = false;
    if (g_environment(RETRO_ENVIRONMENT_GET_VARIABLE_UPDATE, &updated) && updated)
    {
        retro_variable speed = { "test_core_speed", nullptr };
        g_fast = g_environment(RETRO_ENVIRONMENT_GET_VARIABLE, &speed) && speed.value != nullptr &&
                 std::strcmp(speed.value, "fast") == 0;
    }
    uint32_t buttons = 0;
    if (g_input_poll != nullptr && g_input_state != nullptr)
    {
        g_input_poll();
        for (unsigned id = 0; id < 16; id++)
        {
            if (g_input_state(0, RETRO_DEVICE_JOYPAD, 0, id) != 0)
            {
                buttons |= 1u << id;
            }
        }
    }
    g_mix = g_mix * 31u + buttons + (g_fast ? 7u : 0u) + 1u;
    g_frame++;
    ram_from_frame();
    int av = 3;
    g_environment(RETRO_ENVIRONMENT_GET_AUDIO_VIDEO_ENABLE, &av);
    if ((av & 1) != 0 && g_video != nullptr)
    {
        uint32_t picture[8];
        for (uint32_t i = 0; i < 8; i++)
        {
            picture[i] = g_frame * 8 + i;
        }
        g_video(picture, 4, 2, 16);
    }
    int context = 0;
    if (g_environment(RETRO_ENVIRONMENT_GET_SAVESTATE_CONTEXT, &context) && context != g_context_last)
    {
        core_log(RETRO_LOG_INFO, "savestate context: %d\n", context);
        g_context_last = context;
    }
    if (g_rumble != nullptr)
    {
        g_rumble(0, RETRO_RUMBLE_STRONG, static_cast<uint16_t>(g_max_users));
        g_rumble(0, RETRO_RUMBLE_WEAK, static_cast<uint16_t>(g_capabilities & 0xFFFFu));
    }
}
#endif

size_t retro_serialize_size(void)
{
    return sizeof(g_frame) + sizeof(g_mix);
}

bool retro_serialize(void* data, size_t size)
{
    if (size < sizeof(g_frame) + sizeof(g_mix))
    {
        return false;
    }
    std::memcpy(data, &g_frame, sizeof(g_frame));
    std::memcpy(static_cast<uint8_t*>(data) + sizeof(g_frame), &g_mix, sizeof(g_mix));
    return true;
}

bool retro_unserialize(const void* data, size_t size)
{
    if (size < sizeof(g_frame) + sizeof(g_mix))
    {
        return false;
    }
    std::memcpy(&g_frame, data, sizeof(g_frame));
    std::memcpy(&g_mix, static_cast<const uint8_t*>(data) + sizeof(g_frame), sizeof(g_mix));
    ram_from_frame();
    return true;
}

void retro_cheat_reset(void)
{
}

void retro_cheat_set(unsigned index, bool enabled, const char* code)
{
    (void)index;
    (void)enabled;
    (void)code;
}

unsigned retro_get_region(void)
{
    return RETRO_REGION_NTSC;
}

void* retro_get_memory_data(unsigned id)
{
    if (g_special_loaded && id == TEST_CORE_MEMORY_CART_A)
    {
        return g_cart_a_ram;
    }
    if (g_special_loaded && id == TEST_CORE_MEMORY_CART_B)
    {
        return g_cart_b_ram;
    }
    if (!g_special_loaded && id == RETRO_MEMORY_SAVE_RAM)
    {
        return g_save_ram;
    }
    return id == RETRO_MEMORY_SYSTEM_RAM ? g_ram : nullptr;
}

size_t retro_get_memory_size(unsigned id)
{
    if (g_special_loaded && id == TEST_CORE_MEMORY_CART_A)
    {
        return sizeof(g_cart_a_ram);
    }
    if (g_special_loaded && id == TEST_CORE_MEMORY_CART_B)
    {
        return sizeof(g_cart_b_ram);
    }
    if (!g_special_loaded && id == RETRO_MEMORY_SAVE_RAM)
    {
        return sizeof(g_save_ram);
    }
    return id == RETRO_MEMORY_SYSTEM_RAM ? sizeof(g_ram) : 0;
}
