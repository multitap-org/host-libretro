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
// libretro callbacks carry no context: the interface's functions find their
// host through the host's thread_local current instance (libretro_host_callbacks.cpp).

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <mutex>

#include "libretro.h"
#include <libretro_link.h>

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
    LibretroLinkPortSeen ports[LIBRETRO_LINK_PORTS_MAX] = {};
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
};

// The bus (two consoles). False if out of memory (logged).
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
