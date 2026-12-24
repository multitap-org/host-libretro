// Checks the host's savestates in memory and hidden frames (rollback and
// run-ahead's base) with the test core, whose state is a frame counter kept
// as its system RAM: a state saved and loaded brings the RAM back, hidden
// frames draw nothing, the core's quirks are kept and GET_SAVESTATE_CONTEXT
// answers what the frontend set; a state in memory loaded as the player's
// load is heard by the event listener. A linked console loads none, and the
// log says only that.
//
// Usage: host_libretro_state_memory_test <test core> <a log file to write>
// Exit code 0 = all checks passed. Each failure is printed.

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "host_fs.h"
#include "host_log.h"
#include "libretro_host.h"
#include "libretro_link_session.h"
#include "test_check.h"

// What the event listener heard.
static uint32_t          g_events      = 0;
static LibretroHostEvent g_last_event  = LibretroHostEvent::reset;
static uint8_t           g_last_data[512] = {};
static uint32_t          g_last_size   = 0;

static void heard(void* userdata, LibretroHostEvent event, const uint8_t* data, uint32_t size)
{
    (void)userdata;
    g_events++;
    g_last_event = event;
    g_last_size  = size <= sizeof(g_last_data) ? size : 0;
    if (g_last_size > 0)
    {
        std::memcpy(g_last_data, data, g_last_size);
    }
}

static uint32_t ram_frame(LibretroHost* host)
{
    const uint8_t* ram = nullptr;
    size_t size = 0;
    if (!libretro_host_memory(host, RETRO_MEMORY_SYSTEM_RAM, &ram, &size) || size < 4)
    {
        return 0xFFFFFFFFu;
    }
    // The test core keeps byte i = (frame >> 8 * (i % 4)) + i * 7.
    uint32_t frame = 0;
    for (uint32_t i = 0; i < 4; i++)
    {
        frame |= static_cast<uint32_t>(static_cast<uint8_t>(ram[i] - i * 7)) << (8 * i);
    }
    return frame;
}

static size_t huge_state_size(void)
{
    return SIZE_MAX / 2;
}

// The same load while the console is linked: refused before the core is
// asked, so the log gives that one reason and not that the core refused it.
static void check_linked(LibretroHost* host, const std::vector<uint8_t>* state, const char* log_path)
{
    static LibretroLinkSession session;
    check(libretro_link_session_create(&session), "linked: the session is made");
    session.consoles[1].joined = true;   // as a follower's join leaves it
    host->link = &session;
    host_log_file_open(log_path);
    check(!libretro_host_load_state_memory(host, state->data(), state->size()), "linked: no state is loaded");
    host_log_file_close();
    host->link = nullptr;
    session.consoles[1].joined = false;
    libretro_link_session_destroy(&session);

    uint8_t* data = nullptr;
    size_t size = 0;
    check(host_fs_read_file(log_path, &data, &size), "linked: read the log");
    std::string text(static_cast<const char*>(static_cast<const void*>(data)), size);
    delete[] data;
    check(text.find("is linked") != std::string::npos, "linked: the log says why");
    check(text.find("refused") == std::string::npos, "linked: the log doesn't blame the core");
}

int main(int argc, char** argv)
{
    if (argc < 3)
    {
        std::printf("FAIL usage: host_libretro_state_memory_test <test core> <a log file to write>\n");
        return 1;
    }
    host_log_set_min_level(LogLevel::warning);
    LibretroHost* host = new LibretroHost{};
    LibretroHostConfig config;
    check(libretro_host_load_core(host, argv[1], &config) && libretro_host_load_game(host, nullptr), "test core loaded");
    check(host->serialization_quirks == RETRO_SERIALIZATION_QUIRK_ENDIAN_DEPENDENT, "the core's quirks are kept");

    for (int i = 0; i < 10; i++)
    {
        libretro_host_run_frame(host);
    }
    check(ram_frame(host) == 10, "the core's RAM is readable");
    check(libretro_host_state_size(host) == 8, "state size");
    std::vector<uint8_t> state;
    check(libretro_host_serialize(host, &state) && state.size() == 8, "state saved in memory");
    for (int i = 0; i < 5; i++)
    {
        libretro_host_run_frame(host);
    }
    check(ram_frame(host) == 15, "ran on");
    check(libretro_host_unserialize(host, state.data(), state.size()) && ram_frame(host) == 10,
          "state loaded from memory: the RAM is back");

    // A core that reports an absurd state size: no state, no allocation attempt
    // (before the cap this resized a vector to the size and terminated).
    size_t (*real_size)(void) = host->core.retro_serialize_size;
    host->core.retro_serialize_size = huge_state_size;
    std::vector<uint8_t> none;
    check(libretro_host_state_size(host) == 0, "an absurd state size reads as no states");
    check(!libretro_host_serialize(host, &none), "serialize refused for an absurd size");
    host->core.retro_serialize_size = real_size;
    check(libretro_host_state_size(host) == 8, "the real size is back");

    // Hidden frames: no picture copied.
    uint64_t pictures = host->stats.video_frames;
    libretro_host_set_hidden(host, true);
    libretro_host_set_savestate_context(host, RETRO_SAVESTATE_CONTEXT_ROLLBACK_NETPLAY);
    for (int i = 0; i < 3; i++)
    {
        libretro_host_run_frame(host);
    }
    check(host->stats.video_frames == pictures, "hidden frames draw nothing");
    check(ram_frame(host) == 13, "but they run");
    libretro_host_set_hidden(host, false);
    libretro_host_run_frame(host);
    check(host->stats.video_frames == pictures + 1, "a shown frame draws again");

    // Into memory the caller holds, no allocation.
    uint8_t raw[16] = {};
    check(!libretro_host_serialize_to(host, raw, 4), "serialize_to: too small refused");
    check(libretro_host_serialize_to(host, raw, sizeof(raw)), "serialize_to");
    check(libretro_host_serialize(host, &state) && std::memcmp(raw, state.data(), 8) == 0, "serialize_to: same bytes");

    // Events: heard after they reach the core, and given back by replay.
    libretro_host_set_event_listener(host, heard, nullptr);
    check(libretro_host_set_option(host, "test_core_speed", "fast"), "option set");
    check(g_events == 1 && g_last_event == LibretroHostEvent::option && g_last_size == 21 &&
          std::memcmp(g_last_data, "test_core_speed\0fast\0", 21) == 0, "option heard");
    uint8_t  option_event[64] = {};
    uint32_t option_size      = g_last_size;
    std::memcpy(option_event, g_last_data, option_size);
    libretro_host_reset(host);
    check(g_events == 2 && g_last_event == LibretroHostEvent::reset && g_last_size == 0, "reset heard");
    check(libretro_host_set_option(host, "test_core_speed", "normal"), "option back");
    check(libretro_host_replay_event(host, LibretroHostEvent::option, option_event, option_size) &&
          g_last_event == LibretroHostEvent::option &&
              std::strcmp(static_cast<const char*>(static_cast<const void*>(g_last_data)) + 16, "fast") == 0,
          "option replayed");
    check(!libretro_host_replay_event(host, LibretroHostEvent::option, option_event, 10), "malformed option refused");
    check(!libretro_host_replay_event(host, LibretroHostEvent::keyboard, option_event, 3), "malformed keyboard refused");
    uint32_t events = g_events;
    check(libretro_host_replay_event(host, LibretroHostEvent::reset, nullptr, 0) && g_events == events + 1,
          "reset replayed");

    // A state in memory loaded as the player's load (UNDO LOAD STATE): the
    // RAM is back and the listener hears state_loaded; unserialize stays silent.
    std::vector<uint8_t> kept;
    check(libretro_host_serialize(host, &kept), "state kept for a load from memory");
    uint32_t kept_frame = ram_frame(host);
    libretro_host_run_frame(host);
    events = g_events;
    check(libretro_host_unserialize(host, kept.data(), kept.size()) && g_events == events,
          "unserialize isn't an event");
    libretro_host_run_frame(host);
    check(libretro_host_load_state_memory(host, kept.data(), kept.size()) && ram_frame(host) == kept_frame,
          "load from memory: the RAM is back");
    check(g_events == events + 1 && g_last_event == LibretroHostEvent::state_loaded, "load from memory heard");
    check(!libretro_host_load_state_memory(host, kept.data(), 0), "load from memory: nothing refused");
    check_linked(host, &kept, argv[2]);

    events = g_events;
    libretro_host_set_event_listener(host, nullptr, nullptr);
    libretro_host_reset(host);
    check(g_events == events, "no listener, nothing heard");

    libretro_host_unload_core(host);
    delete host;
    return test_result("state memory");
}
