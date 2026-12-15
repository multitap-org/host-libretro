// Development tool (link-poc): two consoles of one core and game joined by
// the link cable, headless. The leader runs on this thread, the follower on
// a std::thread of its own (or, with --fibers, on a fiber of this thread;
// with --turns, on a thread taking turns with this one),
// both through LibretroHost and the link session
// (libretro_link_session.h), as piccolo's TOOLS > SECOND CONSOLE runs them.
// The follower loads a real copy of the core file (two dlopens of one file
// would share the core's globals).
//
// Usage: libretro_link_pair <core> <content> [frames] [--leader-start | --follower-start] [--fibers | --turns] [--consoles N]
//   --turns: also a core on the direct link (else on a fiber, as piccolo runs it).
//   --consoles N: N consoles in all, 2 to 4 (3 and 4: every follower on a thread of its own).
//   --follower-start (default): the follower's START is held all along,
//   --leader-start: the leader's (with cores/smoke/gb_link.asm, the console
//   holding START clocks the transfers).
// Prints each console's first bytes of work RAM (RETRO_MEMORY_SYSTEM_RAM) at
// the end, and the link session's counters. Exit code 0 = both ran.

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include "host_fs.h"
#include "host_log.h"
#include "libretro_host.h"
#include "libretro_link_session.h"

constexpr uint32_t DEFAULT_FRAMES = 600;
constexpr uint32_t RAM_SHOWN = 4;
constexpr uint32_t MAX_CONSOLES = 4;   // a Game Boy Advance's cable

struct Follower
{
    LibretroLinkSession* session = nullptr;
    LibretroHost* host = nullptr;
    const char* core = nullptr;
    const char* content = nullptr;
    uint32_t console = 0;
    bool start_held = false;
    bool loaded = false;
    uint32_t frames = 0;
    uint8_t ram[RAM_SHOWN] = {};   // its work RAM's first bytes, kept before its game unloads
};

static void follower_run(void* user)
{
    Follower* follower = static_cast<Follower*>(user);
    LibretroHostConfig config = {};
    if (!libretro_host_load_core(follower->host, follower->core, &config) ||
        !libretro_host_load_game(follower->host, follower->content))
    {
        std::printf("FAIL the follower could not load %s\n", follower->core);
        libretro_host_unload_core(follower->host);
        return;
    }
    follower->loaded = true;
    libretro_link_session_join(follower->session, follower->console);
    LibretroInputState input = {};
    if (follower->start_held)
    {
        input.joypad_buttons[0] = static_cast<uint16_t>(1u << RETRO_DEVICE_ID_JOYPAD_START);
    }
    for (;;)
    {
        libretro_host_set_input(follower->host, &input);
        if (!libretro_host_run_frame(follower->host))
        {
            break;
        }
        follower->frames++;
    }
    const uint8_t* data = nullptr;
    size_t size = 0;
    if (libretro_host_memory(follower->host, RETRO_MEMORY_SYSTEM_RAM, &data, &size) && size >= RAM_SHOWN)
    {
        std::memcpy(follower->ram, data, RAM_SHOWN);
    }
    libretro_host_unload_game(follower->host);
    libretro_link_session_leave(follower->session, follower->console);
}

static void print_ram(const char* who, const uint8_t* data)
{
    std::printf("%s: RAM", who);
    for (uint32_t i = 0; i < RAM_SHOWN; i++)
    {
        std::printf(" %02X", data[i]);
    }
    std::printf("\n");
}

int main(int argc, char** argv)
{
    if (argc < 3)
    {
        std::printf("usage: libretro_link_pair <core> <content> [frames] [--leader-start | --follower-start] [--fibers | --turns] "
                    "[--consoles N]\n");
        return 2;
    }
    const char* core = argv[1];
    const char* content = argv[2];
    uint32_t frames = DEFAULT_FRAMES;
    bool leader_start = false;
    uint32_t consoles = 2;
    LibretroLinkRun run = LibretroLinkRun::thread;
    for (int i = 3; i < argc; i++)
    {
        if (std::strcmp(argv[i], "--fibers") == 0)
        {
            run = LibretroLinkRun::fiber;
        }
        else if (std::strcmp(argv[i], "--turns") == 0)
        {
            run = LibretroLinkRun::turns;
        }
        else if (std::strcmp(argv[i], "--consoles") == 0 && i + 1 < argc)
        {
            consoles = static_cast<uint32_t>(std::strtoul(argv[++i], nullptr, 10));
        }
        else if (std::strcmp(argv[i], "--leader-start") == 0)
        {
            leader_start = true;
        }
        else if (std::strcmp(argv[i], "--follower-start") == 0)
        {
            leader_start = false;
        }
        else
        {
            frames = static_cast<uint32_t>(std::strtoul(argv[i], nullptr, 10));
        }
    }
    if (consoles < 2 || consoles > MAX_CONSOLES)
    {
        std::printf("FAIL --consoles takes 2 to %u\n", MAX_CONSOLES);
        return 2;
    }
    uint32_t follower_count = consoles - 1;
    if (follower_count > 1 && run != LibretroLinkRun::thread)
    {
        std::printf("FAIL several followers run on threads only\n");
        return 2;
    }
    host_log_set_min_level(LogLevel::warning);

    // The copies: same folder, so the core finds what it might look for
    // next to itself. One per follower (each a library of its own).
    static std::string copies[MAX_CONSOLES];
    for (uint32_t i = 0; i < follower_count; i++)
    {
        copies[i] = std::string(core) + ".link-pair-copy" + std::to_string(i + 1);
        if (!host_fs_copy(core, copies[i].c_str()))
        {
            std::printf("FAIL could not copy %s\n", core);
            return 1;
        }
    }

    static LibretroLinkSession session;
    static LibretroHost leader;
    static LibretroHost follower_hosts[MAX_CONSOLES];
    static Follower followers[MAX_CONSOLES];
    if (!libretro_link_session_create(&session))
    {
        return 1;
    }
    leader.link = &session;
    leader.link_console = 0;
    LibretroHostConfig config = {};
    if (!libretro_host_load_core(&leader, core, &config) || !libretro_host_load_game(&leader, content))
    {
        std::printf("FAIL the leader could not load %s\n", core);
        return 1;
    }

    for (uint32_t i = 0; i < follower_count; i++)
    {
        Follower* follower = &followers[i];
        follower->session = &session;
        follower->host = &follower_hosts[i];
        follower->core = copies[i].c_str();
        follower->content = content;
        follower->console = libretro_link_session_new_follower(&session);
        follower->start_held = !leader_start;
        follower_hosts[i].link = &session;
        follower_hosts[i].link_console = follower->console;
        if (follower->console == 0)
        {
            std::printf("FAIL the session gave no console to follower %u\n", i + 1);
            return 1;
        }
    }
    // A core on the direct link takes turns (on a fiber, as piccolo runs it,
    // unless --turns).
    if (run != LibretroLinkRun::turns && libretro_link_session_follower_run(&session) != LibretroLinkRun::thread)
    {
        run = libretro_link_session_follower_run(&session);
    }
    bool started = true;
    for (uint32_t i = 0; i < follower_count && started; i++)
    {
        started = libretro_link_session_start_console(&session, followers[i].console, run, follower_run, &followers[i]);
    }
    if (!started)
    {
        std::printf("FAIL a follower could not start\n");
        return 1;
    }

    LibretroInputState input = {};
    if (leader_start)
    {
        input.joypad_buttons[0] = static_cast<uint16_t>(1u << RETRO_DEVICE_ID_JOYPAD_START);
    }
    std::chrono::steady_clock::time_point began = std::chrono::steady_clock::now();
    for (uint32_t i = 0; i < frames; i++)
    {
        libretro_host_set_input(&leader, &input);
        libretro_host_run_frame(&leader);
    }
    double elapsed_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - began).count();
    for (uint32_t i = 0; i < follower_count; i++)
    {
        libretro_link_session_finish_console(&session, followers[i].console);
    }
    const char* run_name = run == LibretroLinkRun::fiber ? "fiber" : run == LibretroLinkRun::turns ? "turns" : "thread";
    std::printf("run: %u consoles, %s%s, %.3f ms a frame (with the followers' start)\n", consoles, run_name,
                session.direct_wanted ? ", direct link" : "",
                frames > 0 ? elapsed_ms / frames : 0.0);

    std::printf("frames: leader %u, followers", frames);
    bool all_loaded = true;
    for (uint32_t i = 0; i < follower_count; i++)
    {
        std::printf(" %u", followers[i].frames);
        all_loaded = all_loaded && followers[i].loaded;
    }
    std::printf("; link: %llu advances, %llu waited, %llu sends, %llu steps\n",
                static_cast<unsigned long long>(session.stats.advances),
                static_cast<unsigned long long>(session.stats.waits), static_cast<unsigned long long>(session.stats.sends),
                static_cast<unsigned long long>(session.stats.steps));
    const uint8_t* data = nullptr;
    size_t size = 0;
    if (libretro_host_memory(&leader, RETRO_MEMORY_SYSTEM_RAM, &data, &size) && size >= RAM_SHOWN)
    {
        print_ram("leader  ", data);
    }
    for (uint32_t i = 0; i < follower_count; i++)
    {
        if (followers[i].loaded)
        {
            print_ram("follower", followers[i].ram);
        }
        libretro_host_unload_core(&follower_hosts[i]);
        host_fs_remove_file(copies[i].c_str());
    }

    libretro_host_unload_game(&leader);
    libretro_host_unload_core(&leader);
    libretro_link_session_destroy(&session);
    return all_loaded ? 0 : 1;
}
