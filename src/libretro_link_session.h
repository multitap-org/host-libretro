#pragma once

// A link session: two LibretroHosts in one process whose cores emulate
// consoles joined by a cable (the link interface, RETRO_ENVIRONMENT_GET_LINK_INTERFACE,
// env 109, experimental: RetroArch pull request #20167; src/link/ holds its
// header part and its link bus, MIT). PROOF OF CONCEPT (link-poc).
//
// Console 0 is the LEADER: the frontend's own game, run on the frontend's
// thread as always. Console 1 is a FOLLOWER: a second host running the same
// core and game on an OS thread of its own (std::thread), joined with
// libretro_link_session_join. Each host points at the session
// (host->link, host->link_console) before its core loads.
//
// The link bus (src/link/link_bus.c) never waits: it only says whether an
// advance can be granted. Upstream runs every console on a libco cothread of
// one OS thread and parks an advance that can't be granted yet. Here each
// console has its own OS thread, so:
//   - every bus call is made under `lock`, taken by spinning first (a
//     contended std::mutex sleeps at once, and the consoles meet up to a few
//     thousand times a frame);
//   - an advance that can't be granted yet waits on `changed` until a peer
//     publishes, sends or ends a frame (each of those notifies), or the bus is
//     released. Grants still come only from what peers published: no host
//     time, no time-out.
//   - frames run in lockstep. The follower starts frame k only once the leader
//     has started frame k, and the leader's frame k ends (libretro_host_run_frame
//     returns) only once the follower has finished frame k too; then the step
//     ends (link_bus_step_end) with both consoles at a frame edge. So between
//     two leader frames both consoles stand at an edge, and the frontend can
//     stop the follower there.
//
// The follower runs one of two ways (LibretroLinkRun), chosen when it starts:
//   - thread: the above, both consoles at once on two cores. Best while the
//     consoles meet rarely (an idle cable meets about 34 times a frame).
//   - fiber: a libco cothread of the leader's thread, as upstream does. One
//     console runs at a time, and a console that would wait switches to the
//     other instead (tens of nanoseconds, no lock handed between cores).
//     Best while they meet often: the Game Boy Color's fast serial port meets
//     about 1100 times a frame, each after about a microsecond of emulation,
//     and two threads spend most of that frame handing the lock over.
//
// The direct link (RETRO_ENVIRONMENT_EXT_GET_DIRECT_LINK, libretro_extensions.h;
// EXPERIMENT, feature-link-cable-direct): a core that asks for it at load is
// joined without the bus. Only with fibers: the leader's core asking makes
// the follower start on a fiber (libretro_link_session_follower_run), and the
// consoles take turns on the leader's thread. Each tells the session where it
// stands at every yield; the session switches to the other only when it is
// behind what it was allowed, and a console that waits at a frame edge lets
// the other run up to its own bound past that edge. Messages go straight
// into the other's queue. Neither the bus nor its frame calls are used.
//
// libretro callbacks carry no context: the interface's functions find their
// host through the host's thread_local current instance (libretro_host_callbacks.cpp);
// a fiber switch carries it over.

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <mutex>
#include <thread>
#include <vector>

#include "libretro.h"
#include <libretro_link.h>

#include "libretro_extensions.h"

struct link_bus;

// The bus's consoles: 0 is the leader; each follower started takes the next
// one (a fresh console every time: the bus keeps a console's place on its
// timeline, so a new follower never reuses an old one's). So a session
// starts at most LIBRETRO_LINK_CONSOLES - 1 followers.
constexpr uint32_t LIBRETRO_LINK_CONSOLES = 8;
constexpr uint32_t LIBRETRO_LINK_PORTS_MAX = 4;         // per console, the ones auto-cabled
constexpr uint32_t LIBRETRO_LINK_PROTOCOL_MAX = 32;     // "gb-sio"

// A port a console's core attached, as the session tracks it to cable it.
struct LibretroLinkPortSeen
{
    uint32_t port = 0;
    char     protocol_id[LIBRETRO_LINK_PROTOCOL_MAX] = {};
    bool     attached = false;
};

struct LibretroLinkConsole
{
    bool     interface_given = false;   // its core asked for the interface (frames go to the bus)
    // The most consoles its cable joins, from its port list: the largest
    // max_ports of its ports (2 for a Game Boy cable, 4 for a Game Boy
    // Advance one; 255 for "no limit"); 0 when it gave no list.
    uint32_t max_consoles = 0;
    bool     joined = false;            // a follower taking part in the lockstep
    bool     in_frame = false;
    uint64_t frames_started = 0;        // frames begun since the session was made
    uint64_t frames_done = 0;           // frames finished
    uint64_t first_frame = 0;           // a follower: the leader frame it runs first
    bool     stop = false;              // a follower: leave at its next frame start (stop_console)
    LibretroLinkPortSeen ports[LIBRETRO_LINK_PORTS_MAX] = {};
};

struct LibretroLinkSession;

// A console on the direct link: the handle its core gets (retro_ext_direct_link::link).
struct LibretroLinkDirect
{
    LibretroLinkSession* session = nullptr;
    uint32_t console = 0;
    bool     asked = false;     // its core took the direct link at load
    uint64_t now = 0;           // where it stood at its last yield (session ticks)
    uint64_t allow = 0;         // how far it may run, as the other last said
    uint64_t bound = 0;         // how far past itself it last let the other run
    uint64_t frame = 0;         // the session's frame its retro_run covers
    std::deque<std::vector<uint8_t>> inbox;   // from the other console
};

// How the follower runs (see the top of this file).
enum class LibretroLinkRun
{
    thread,
    fiber,
};

struct LibretroLinkStats
{
    uint64_t advances = 0;   // advance / advance_multi calls
    uint64_t waits = 0;      // advances that had to wait for a peer
    uint64_t sends = 0;
    uint64_t steps = 0;      // link_bus_step_end calls
};

struct LibretroLinkSession
{
    std::mutex              lock;
    std::condition_variable changed;    // anything a waiting console might be waiting for
    // Bumped (under `lock`) with every notify: a waiting advance spins on it a
    // little before it sleeps, since two consoles in step wake each other
    // thousands of times a second and a sleep costs more than the wait.
    std::atomic<uint64_t>   serial{0};

    link_bus* bus = nullptr;            // made by libretro_link_session_create
    uint32_t  follower = 0;             // the follower's console; 0 = none
    uint32_t  next_console = 1;         // the next follower's
    LibretroLinkConsole consoles[LIBRETRO_LINK_CONSOLES] = {};
    bool released = false;              // link_bus_release ran: every advance returns UNBOUNDED
    bool stop_follower = false;         // the follower leaves at its next frame start
    LibretroLinkStats stats = {};

    // The follower's run (libretro_link_session_start_follower).
    LibretroLinkRun run = LibretroLinkRun::thread;
    void (*follower_entry)(void* user) = nullptr;
    void* follower_user = nullptr;
    bool follower_running = false;      // started and not yet finished
    std::thread follower_thread;        // run == thread
    void* leader_fiber = nullptr;       // run == fiber: libco's cothread_t of the leader's thread
    void* follower_fiber = nullptr;     // the follower's cothread
    std::thread threads[LIBRETRO_LINK_CONSOLES];   // start_console's followers (several, threads only)
    bool follower_done = false;         // its entry returned (the fiber waits to be deleted)

    // The direct link (see the top of this file). direct_wanted: the
    // leader's core took it, so followers start on a fiber.
    LibretroLinkDirect direct[LIBRETRO_LINK_CONSOLES] = {};
    bool direct_wanted = false;
};

// The bus (two consoles). False if out of memory (logged).
// (Also readies the direct link's handles.)
bool libretro_link_session_create(LibretroLinkSession* session);
// Releases the bus (every advance returns) and frees it. Both hosts must have
// unloaded their games (their threads joined) first.
void libretro_link_session_destroy(LibretroLinkSession* session);

// What GET_LINK_INTERFACE answers to the core of `console`. Called from the
// environment callback.
bool libretro_link_session_environment(LibretroLinkSession* session, uint32_t console, retro_link_interface* link);

// Around each retro_run of `console` (libretro_host_run_frame). begin: the
// follower waits for the leader to start the same frame; false = it was told
// to stop (or the bus was released while it waited): don't run. end: the
// leader waits for the follower to finish the same frame, then ends the step.
bool libretro_link_session_frame_begin(LibretroLinkSession* session, uint32_t console);
void libretro_link_session_frame_end(LibretroLinkSession* session, uint32_t console);

// What EXT_GET_DIRECT_LINK answers to the core of `console`: false where
// there are no fibers (the core stays on the link interface).
bool libretro_link_session_direct(LibretroLinkSession* session, uint32_t console, retro_ext_direct_link* link);

// How a follower should run: on a fiber when the leader's core took the
// direct link, else on a thread.
LibretroLinkRun libretro_link_session_follower_run(const LibretroLinkSession* session);

// What the frontend needs to offer more consoles: whether the leader's core
// asked for the interface, the most consoles its cable joins (0: it gave no
// port list) and its first port's protocol ("gb-sio", "gba-sio"; "" for none
// seen yet). Any thread.
struct LibretroLinkLeaderInfo
{
    bool     interface_given = false;
    uint32_t max_consoles = 0;
    char     protocol_id[LIBRETRO_LINK_PROTOCOL_MAX] = {};
};
LibretroLinkLeaderInfo libretro_link_session_leader_info(LibretroLinkSession* session);

// After the console's retro_unserialize or retro_reset (at a frame edge):
// its ticks may have jumped, and the bus pairs them with the timeline again.
void libretro_link_session_renumbered(LibretroLinkSession* session, uint32_t console);

// After the console's retro_unload_game: its ports leave the bus.
void libretro_link_session_console_gone(LibretroLinkSession* session, uint32_t console);

// A follower is running (started and not yet finished): the consoles are
// linked. From the leader's thread.
bool libretro_link_session_has_follower(const LibretroLinkSession* session);

// After the console's core was unloaded (retro_deinit): it no longer has the
// interface; the next core asks again, or doesn't.
void libretro_link_session_core_gone(LibretroLinkSession* session, uint32_t console);

// A console for a new follower (set host->link_console to it before its core
// loads); 0 when the session has none left.
uint32_t libretro_link_session_new_follower(LibretroLinkSession* session);

// The follower takes part from the leader's next frame on: call from its
// thread once its game is loaded, before its first run_frame. Its ports are
// cabled to the leader's of the same number and protocol.
void libretro_link_session_join(LibretroLinkSession* session, uint32_t console);
// Asks the follower to stop at its next frame start (its frame_begin returns
// false). From the leader's thread, between leader frames.
void libretro_link_session_stop_follower(LibretroLinkSession* session);
// The follower's thread is done (after its unload): its cables come out and
// the leader no longer waits.
void libretro_link_session_leave(LibretroLinkSession* session, uint32_t console);

// Runs entry(user), the follower's whole life (load, join, frames until
// run_frame returns false, unload, leave), on a thread or a fiber. From the
// leader's thread. A fiber only starts at the leader's next frame end, and
// its load runs inside that frame. False (logged) if it couldn't start;
// fiber falls back to thread where libco isn't built (the browser).
bool libretro_link_session_start_follower(LibretroLinkSession* session, LibretroLinkRun run,
                                          void (*entry)(void* user), void* user);
// Stops the follower (libretro_link_session_stop_follower) and waits for its
// entry to return. From the leader's thread, between leader frames.
void libretro_link_session_finish_follower(LibretroLinkSession* session);

// Several followers (3 more consoles on a Game Boy Advance's cable), each on
// a thread of its own: as start_follower with LibretroLinkRun::thread, but
// for `console` (from new_follower), any number at once. The leader's frame
// ends once every joined follower has ended the same frame. Not with fibers
// or the direct link, which pair the leader with one follower (new_follower
// gives no second console there). stop asks `console` alone to leave at its
// next frame start; finish stops it and waits for its entry to return. From
// the leader's thread, between leader frames.
bool libretro_link_session_start_console(LibretroLinkSession* session, uint32_t console, void (*entry)(void* user),
                                         void* user);
void libretro_link_session_stop_console(LibretroLinkSession* session, uint32_t console);
void libretro_link_session_finish_console(LibretroLinkSession* session, uint32_t console);
