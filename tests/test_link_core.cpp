// A minimal libretro core with a link cable, for link_pair_test.cpp. Not an
// emulator: a console whose RAM mixes its pad and every word that comes down
// the cable at the very tick it lands, so a word lost, repeated or landed
// elsewhere (a state that leaves something out, a frame run twice) changes it.
// It sends a word every 40 to 103 ticks, when its RAM says so.
//
// Build variants (CMake):
//   test_link_core         on the link interface (env 109)
//   test_link_core_direct  built with TEST_LINK_DIRECT: on the direct link
//                          (RETRO_ENVIRONMENT_EXT_GET_DIRECT_LINK)
//
// It only does something at multiples of STEP it was granted, so what it does
// doesn't depend on which of the two consoles runs first.
//
// Global state is normal for a libretro core (the API has no instance
// pointer), so this file uses file-local statics on purpose.

#include <cstdint>
#include <cstring>

#include "libretro.h"
#include "libretro_calendar.h"
#include "libretro_extensions.h"
#include "libretro_link.h"

constexpr uint64_t SPAN       = 1024;    // ticks per retro_run
constexpr uint64_t HORIZON    = 64;      // ticks a word is on the way
constexpr uint64_t STEP       = 8;       // ticks between two things it does
constexpr uint64_t CLOCK_RATE = SPAN * 60;
constexpr uint32_t RAM_WORDS  = 256;     // [0]: words heard, [1]: words sent
constexpr uint32_t RAM_FIRST  = 2;       // the rest is mixed
constexpr uint32_t PENDING    = 32;
constexpr unsigned WIDTH      = 16;
constexpr unsigned HEIGHT     = 16;

struct Word
{
    uint64_t tick;
    uint64_t value;
};

// The whole console: a savestate is these bytes (no padding).
struct Console
{
    uint64_t clock;                      // its ticks since it was turned on
    uint64_t promise;                    // the latest one given on the bus
    uint64_t next_send;                  // on its clock
    uint32_t ram[RAM_WORDS];
    Word     pending[PENDING];           // on the way in, by the port's ticks
    uint64_t pending_count;
};

static Console g_console;
static uint32_t g_picture[WIDTH * HEIGHT];
static retro_environment_t   g_environment = nullptr;
static retro_video_refresh_t g_video       = nullptr;
static retro_input_poll_t    g_poll        = nullptr;
static retro_input_state_t   g_input       = nullptr;
#ifdef TEST_LINK_DIRECT
static retro_ext_direct_link g_direct = {};
static bool                  g_linked = false;
#else
static retro_link_interface  g_link = {};
static retro_link_port_t*    g_port = nullptr;
#endif

// The cartridge's save, which the frontend fills and this core only keeps: it
// isn't in the state, as in some cores.
static uint8_t  g_save[64] = {};
// The option's value as the game loaded, into everything its RAM does.
static uint32_t g_salt = 0;

static uint32_t mix(uint32_t value, uint32_t with)
{
    value = (value ^ with) * 2654435761u;
    return value ^ (value >> 15);
}

static void keep_word(uint64_t tick, uint32_t value)
{
    if (g_console.pending_count < PENDING)
    {
        g_console.pending[g_console.pending_count] = Word{ tick, value };
        g_console.pending_count++;
    }
}

// What the console does at a tick of the port: hears the words that landed,
// mixes its RAM and may send one. True: `word` goes out.
static bool do_step(uint64_t port_tick, uint32_t pad, uint32_t* word)
{
    uint32_t at = RAM_FIRST + static_cast<uint32_t>(g_console.clock / STEP) % (RAM_WORDS - RAM_FIRST);
    uint32_t value = mix(g_console.ram[at], pad + static_cast<uint32_t>(g_console.clock) + g_salt);
    uint64_t kept = 0;
    for (uint64_t i = 0; i < g_console.pending_count; i++)
    {
        if (g_console.pending[i].tick > port_tick)
        {
            g_console.pending[kept] = g_console.pending[i];
            kept++;
            continue;
        }
        value = mix(value, static_cast<uint32_t>(g_console.pending[i].value));
        g_console.ram[0]++;
    }
    for (uint64_t i = kept; i < g_console.pending_count; i++)
    {
        g_console.pending[i] = Word{ 0, 0 };
    }
    g_console.pending_count = kept;
    g_console.ram[at] = value;
    if (g_console.clock < g_console.next_send)
    {
        return false;
    }
    g_console.next_send = g_console.clock + 40 + value % 64;
    g_console.ram[1]++;
    *word = value;
    return true;
}

// ---------------------------------------------------------------------------
// The cable: both variants give how far the console may run
// ---------------------------------------------------------------------------

#ifdef TEST_LINK_DIRECT

static uint64_t frame_first_tick()
{
    return g_linked ? g_direct.frame(g_direct.link) * SPAN : g_console.clock;
}

static uint64_t cable_advance(uint64_t now, bool frame_ends)
{
    if (!g_linked)
    {
        return UINT64_MAX;
    }
    uint64_t until = g_direct.yield(g_direct.link, now, frame_ends ? now : now + HORIZON);
    Word word = {};
    while (g_direct.recv(g_direct.link, &word, sizeof(word)) == sizeof(word))
    {
        keep_word(word.tick, static_cast<uint32_t>(word.value));
    }
    return until;
}

static void cable_send(uint64_t now, uint32_t value)
{
    if (g_linked)
    {
        Word word = { now + HORIZON, value };
        g_direct.send(g_direct.link, &word, sizeof(word));
    }
}

static void cable_attach()
{
    g_direct = retro_ext_direct_link{};
    g_direct.protocol = "test-sio";
    g_linked = g_environment(RETRO_ENVIRONMENT_EXT_GET_DIRECT_LINK, &g_direct);
}

static void cable_detach()
{
    g_linked = false;
}

#else

static uint64_t frame_first_tick()
{
    return g_console.clock;
}

static uint64_t cable_advance(uint64_t now, bool frame_ends)
{
    if (g_port == nullptr)
    {
        return RETRO_LINK_UNBOUNDED;
    }
    if (g_console.promise < now + HORIZON)
    {
        g_console.promise = now + HORIZON;
    }
    uint64_t until = g_link.advance(g_port, now, g_console.promise, frame_ends ? now : now + HORIZON, nullptr);
    uint64_t tick = 0;
    unsigned from = 0;
    uint32_t value = 0;
    size_t size = sizeof(value);
    while (g_link.recv_msg(g_port, &tick, &from, &value, &size))
    {
        keep_word(tick, value);
        size = sizeof(value);
    }
    return until;
}

static void cable_send(uint64_t now, uint32_t value)
{
    // Never before what was promised already.
    uint64_t lands = g_console.promise > now + HORIZON ? g_console.promise : now + HORIZON;
    if (g_port != nullptr)
    {
        g_link.send_msg(g_port, lands, RETRO_LINK_BROADCAST, &value, sizeof(value));
    }
}

static void cable_attach()
{
    g_link = retro_link_interface{};
    g_link.interface_version = RETRO_LINK_INTERFACE_VERSION;
    g_port = nullptr;
    if (g_environment(RETRO_ENVIRONMENT_GET_LINK_INTERFACE, &g_link))
    {
        g_port = g_link.attach(0, "test-sio", CLOCK_RATE);
    }
}

static void cable_detach()
{
    if (g_port != nullptr)
    {
        g_link.detach(g_port);
        g_port = nullptr;
    }
}

#endif

// ---------------------------------------------------------------------------
// libretro
// ---------------------------------------------------------------------------

void retro_run(void)
{
    g_poll();
    uint32_t pad = 0;
    for (unsigned id = 0; id < 12; id++)
    {
        pad |= g_input(0, RETRO_DEVICE_JOYPAD, 0, id) != 0 ? 1u << id : 0u;
    }
    uint64_t now = frame_first_tick();
    uint64_t end = now + SPAN;
    uint64_t until = cable_advance(now, false);
    while (now < end)
    {
        if (now >= until)
        {
            until = cable_advance(now, false);
            continue;
        }
        if (now % STEP == 0)
        {
            uint32_t word = 0;
            if (do_step(now, pad, &word))
            {
                cable_send(now, word);
            }
        }
        uint64_t next = (now / STEP + 1) * STEP;
        next = next < until ? next : until;
        next = next < end ? next : end;
        g_console.clock += next - now;
        now = next;
    }
    cable_advance(end, true);
    for (uint32_t i = 0; i < WIDTH * HEIGHT; i++)
    {
        g_picture[i] = g_console.ram[i % RAM_WORDS] & 0x00FFFFFFu;
    }
    g_video(g_picture, WIDTH, HEIGHT, WIDTH * sizeof(uint32_t));
}

void retro_reset(void)
{
    // The clock goes on (the bus's ticks never go back); the rest starts again.
    uint64_t clock = g_console.clock;
    uint64_t promise = g_console.promise;
    g_console = Console{};
    g_console.clock = clock;
    g_console.promise = promise;
}

size_t retro_serialize_size(void)
{
    return sizeof(Console);
}

bool retro_serialize(void* data, size_t size)
{
    if (size < sizeof(Console))
    {
        return false;
    }
    std::memcpy(data, &g_console, sizeof(Console));
    return true;
}

bool retro_unserialize(const void* data, size_t size)
{
    if (size < sizeof(Console))
    {
        return false;
    }
    std::memcpy(&g_console, data, sizeof(Console));
    return true;
}

void* retro_get_memory_data(unsigned id)
{
    if (id == RETRO_MEMORY_SAVE_RAM)
    {
        return g_save;
    }
    return id == RETRO_MEMORY_SYSTEM_RAM ? g_console.ram : nullptr;
}

size_t retro_get_memory_size(unsigned id)
{
    if (id == RETRO_MEMORY_SAVE_RAM)
    {
        return sizeof(g_save);
    }
    return id == RETRO_MEMORY_SYSTEM_RAM ? sizeof(g_console.ram) : 0;
}

bool retro_load_game(const retro_game_info*)
{
    retro_pixel_format format = RETRO_PIXEL_FORMAT_XRGB8888;
    if (!g_environment(RETRO_ENVIRONMENT_SET_PIXEL_FORMAT, &format))
    {
        return false;
    }
    // Asked as the link cores do, to be one that holds its clock (it reads none).
    retro_calendar_time_interface calendar = {};
    calendar.interface_version = RETRO_CALENDAR_TIME_INTERFACE_VERSION;
    g_environment(RETRO_ENVIRONMENT_GET_CALENDAR_TIME_INTERFACE, &calendar);
    retro_variable salt = { "test_link_salt", nullptr };
    g_salt = 0;
    if (g_environment(RETRO_ENVIRONMENT_GET_VARIABLE, &salt) && salt.value != nullptr)
    {
        g_salt = static_cast<uint32_t>(salt.value[0] - '0');
    }
    g_console = Console{};
    cable_attach();
    return true;
}

void retro_unload_game(void)
{
    cable_detach();
}

void retro_set_environment(retro_environment_t callback)
{
    g_environment = callback;
    static const retro_variable OPTIONS[] = { { "test_link_salt", "Salt; 0|1|2" }, { nullptr, nullptr } };
    g_environment(RETRO_ENVIRONMENT_SET_VARIABLES, const_cast<retro_variable*>(OPTIONS));
    bool no_game = true;
    callback(RETRO_ENVIRONMENT_SET_SUPPORT_NO_GAME, &no_game);
}

void retro_get_system_info(retro_system_info* info)
{
    *info = retro_system_info{};
    info->library_name = "Test Link Core";
    info->library_version = "1";
    info->valid_extensions = "bin";
}

void retro_get_system_av_info(retro_system_av_info* info)
{
    *info = retro_system_av_info{};
    info->geometry.base_width = WIDTH;
    info->geometry.base_height = HEIGHT;
    info->geometry.max_width = WIDTH;
    info->geometry.max_height = HEIGHT;
    info->geometry.aspect_ratio = 1.0f;
    info->timing.fps = 60.0;
    info->timing.sample_rate = 48000.0;
}

unsigned retro_api_version(void) { return RETRO_API_VERSION; }
void retro_init(void) {}
void retro_deinit(void) {}
void retro_set_video_refresh(retro_video_refresh_t callback) { g_video = callback; }
void retro_set_audio_sample(retro_audio_sample_t) {}
void retro_set_audio_sample_batch(retro_audio_sample_batch_t) {}
void retro_set_input_poll(retro_input_poll_t callback) { g_poll = callback; }
void retro_set_input_state(retro_input_state_t callback) { g_input = callback; }
void retro_set_controller_port_device(unsigned, unsigned) {}
void retro_cheat_reset(void) {}
void retro_cheat_set(unsigned, bool, const char*) {}
bool retro_load_game_special(unsigned, const retro_game_info*, size_t) { return false; }
unsigned retro_get_region(void) { return RETRO_REGION_NTSC; }
