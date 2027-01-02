#pragma once

// A link session: LibretroHosts in one process whose cores emulate
// consoles joined by a cable (the link interface, RETRO_ENVIRONMENT_GET_LINK_INTERFACE,
// env 109; src/link/ holds its header part and its link bus, MIT). Experimental:
// env 109 is a draft upstream (RetroArch pull request #20167).
//
// Console 0 is the LEADER: the frontend's own game, run on the frontend's
// thread as always. Each other console is a FOLLOWER: another host running
// the same core on an OS thread of its own (std::thread), up to
// LIBRETRO_LINK_CONSOLES - 1 at once, each joined with libretro_link_session_join.
// Each host points at the session (host->link, host->link_console) before its
// core loads.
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
//   - frames run in lockstep. A follower starts frame k only once the leader
//     has started frame k, and the leader's frame k ends (libretro_host_run_frame
//     returns) only once every joined follower has finished frame k too; then
//     the step ends (link_bus_step_end) with every console at a frame edge. So
//     between two leader frames all stand at an edge, and the frontend can
//     stop a follower there.
//   - free pace, instead, when the leader's core gives netpacket and not the
//     bus nor the direct link (libretro_netpacket.h): the leader never waits
//     for a follower, and a follower keeps its own clock: one frame each
//     1/fps of its core (libretro_link_session_set_fps), as a console on its
//     own does, no more than LIBRETRO_LINK_FREE_LEAD frames ahead of the
//     leader, except while the leader is inside a frame. Netpacket cores wait
//     for each other in real time (melonDS DS's host waits inside its frame
//     for its clients' replies), as RetroArch's do across the network, which
//     keeps no frames in step at all (Andrés, 2026-12-27: "ritmo libre"). A
//     follower held at the bound while the leader waited inside its frame for
//     its answer never gave it: two DS froze (Andrés's test, 2026-12-27). A
//     leader stopped between frames (a menu over the game) stops its
//     followers a few frames later.
//
// A follower runs one of two ways (LibretroLinkRun), chosen when it starts:
//   - thread: the above, the consoles at once on several cores. Best while the
//     consoles meet rarely (an idle cable meets about 34 times a frame).
//   - turns: one follower only, on a thread of its own, but one console runs
//     at a time: a console that would wait hands the turn to the other (an
//     atomic, spun on, then a condition variable). Best while they meet often:
//     the Game Boy Color's fast serial port meets about 1100 times a frame,
//     each after about a microsecond of emulation, and two threads running at
//     once spend most of that frame handing the lock over. No libco
//     (Andrés, 2026-12-15: no fibers anywhere).
//
// The direct link (RETRO_ENVIRONMENT_EXT_GET_DIRECT_LINK), Multitap's own
// extension (libretro_extensions.h), experimental too: a core that asks for it
// at load is joined without the bus. Only while the consoles take turns: the leader's
// core asking makes the follower start with turns
// (libretro_link_session_follower_run). Each tells the session where it
// stands at every yield; the session switches to the other only when it is
// behind what it was allowed, and a console that waits at a frame edge lets
// the other run up to where it stands. Messages go straight
// into the other's queue. Neither the bus nor its frame calls are used.
//
// libretro callbacks carry no context: the interface's functions find their
// host through the host's thread_local current instance (libretro_host_callbacks.cpp);
// each console has its own thread.

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <thread>
#include <vector>

#include "libretro.h"
#include <libretro_link.h>

#include "libretro_extensions.h"
#include "libretro_netpacket.h"

struct link_bus;

// The bus's consoles: 0 is the leader; each follower takes the lowest free
// one (libretro_link_session_new_follower), and gives it back when its run is
// over (libretro_link_session_finish_console). Its ports left the bus when its
// game unloaded, as the leader's do between two games, so the next follower
// on it starts afresh. At most LIBRETRO_LINK_CONSOLES - 1 followers at once.
constexpr uint32_t LIBRETRO_LINK_CONSOLES = 8;
constexpr uint32_t LIBRETRO_LINK_PORTS_MAX = 4;         // per console, the ones auto-cabled
constexpr uint32_t LIBRETRO_LINK_PROTOCOL_MAX = 32;     // "gb-sio"
// Free pace (see the top of this file): how many frames a follower may run
// ahead of the leader's latest frame start, on its own clock.
constexpr uint64_t LIBRETRO_LINK_FREE_LEAD = 8;

// A port a console's core attached, as the session tracks it to cable it. Its
// address is the handle the core gets, not the bus's own one, so the bus can
// be made again under a running core (libretro_link_session_start_over).
struct LibretroLinkPortSeen
{
    uint32_t port = 0;
    char     protocol_id[LIBRETRO_LINK_PROTOCOL_MAX] = {};
    bool     attached = false;      // the core attached it since its game loaded
    bool     detached = false;      // ...and took it off again
    uint64_t clock_rate = 0;
    retro_link_port_t* bus_port = nullptr;   // the bus's handle
};

// An entry of a core's port list, kept to give it to a bus made again.
struct LibretroLinkPortListed
{
    uint32_t port = 0;
    char     protocol_id[LIBRETRO_LINK_PROTOCOL_MAX] = {};
    uint64_t clock_rate = 0;
    uint32_t max_ports = 0;
    uint32_t flags = 0;
    uint64_t idle_ticks = 0;
};

struct LibretroLinkConsole
{
    bool     interface_given = false;   // its core asked for the interface (frames go to the bus)
    // The most consoles its cable joins, from its port list: the largest
    // max_ports of its ports (2 for a Game Boy cable, 4 for a Game Boy
    // Advance one; 255 for "no limit"); 0 when it gave no list.
    uint32_t max_consoles = 0;
    bool     taken = false;             // a follower: given by new_follower, not yet freed by finish_console
    bool     join_asked = false;        // a follower: join was called, the leader joins it at its frame end
    bool     joined = false;            // a follower taking part in the lockstep
    uint64_t frames_started = 0;        // frames begun since the session was made
    uint64_t first_frame = 0;           // a follower: the leader frame it runs first
    bool     stop = false;              // a follower: leave at its next frame start (stop_console)
    bool     netpacket_given = false;   // its core gave the netpacket interface (libretro_netpacket.h)
    bool     netpacket_in_game = false; // and its game runs (from its first frame to its unload)
    // Free pace: a follower's own frame clock (set_fps; 0: none, it runs as
    // the bound lets it), and when its next frame is due.
    uint64_t frame_ns = 0;
    std::chrono::steady_clock::time_point due{};
    bool     in_frame = false;          // between its frame_begin and frame_end
    LibretroLinkPortSeen ports[LIBRETRO_LINK_PORTS_MAX] = {};
    LibretroLinkPortListed listed[LIBRETRO_LINK_PORTS_MAX] = {};
    uint32_t listed_count = 0;
    uint32_t bus_flags = 0;             // its core's (retro_link_interface::flags)
};

struct LibretroLinkSession;

// Messages a console on the direct link can have waiting. It takes them all
// each time it gets its turn back, and a core sends a few a turn (mGBA Test
// itself keeps at most 64 to apply later), so a full inbox is a broken core.
constexpr uint32_t LIBRETRO_LINK_DIRECT_INBOX_MAX = 256;

// A message waiting in a direct link's inbox.
struct LibretroLinkMessage
{
    uint32_t size = 0;
    uint8_t  bytes[RETRO_LINK_MAX_PAYLOAD] = {};
};

// A console on the direct link: the handle its core gets (retro_ext_direct_link::link).
struct LibretroLinkDirect
{
    LibretroLinkSession* session = nullptr;
    uint32_t console = 0;
    bool     asked = false;     // its core took the direct link at load
    uint64_t now = 0;           // where it stood at its last yield (session ticks)
    uint64_t allow = 0;         // how far it may run, as the other last said
    uint64_t frame = 0;         // the session's frame its retro_run covers
    // From the other console: a ring of LIBRETRO_LINK_DIRECT_INBOX_MAX slots,
    // made when the core takes the direct link (1 MiB, so not in every
    // console) and never resized while a game runs: send and recv are called
    // inside retro_run.
    std::vector<LibretroLinkMessage> inbox;
    uint32_t inbox_first = 0;   // the slot of the oldest message
    uint32_t inbox_count = 0;
    bool     inbox_drop_told = false;   // a message didn't fit: logged once a pair
};

// How a follower runs (see the top of this file).
enum class LibretroLinkRun
{
    thread,
    turns,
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
    // Each console's number on the bus: its own, until the consoles start over
    // with the follower first (libretro_link_session_start_over).
    uint32_t  bus_numbers[LIBRETRO_LINK_CONSOLES] = {};
    // A joined follower (0 = none): the one the direct link pairs with the
    // leader, when it is the only one.
    uint32_t  follower = 0;
    LibretroLinkConsole consoles[LIBRETRO_LINK_CONSOLES] = {};
    bool released = false;              // link_bus_release ran: every advance returns UNBOUNDED
    LibretroLinkStats stats = {};

    // The followers' runs (libretro_link_session_start_console). run is turns
    // while one follower takes turns with the leader (the turn follower), else
    // thread.
    LibretroLinkRun run = LibretroLinkRun::thread;
    std::thread threads[LIBRETRO_LINK_CONSOLES];   // thread and turns: each follower's
    void (*turn_entry)(void* user) = nullptr;      // run == turns: the turn follower's entry
    void* turn_user = nullptr;
    uint32_t turn_console = 0;          // the turn follower
    bool turn_done = false;             // its entry returned (its thread waits to be joined)
    // run == turns: whose turn it is (0 the leader, 1 the follower), and a
    // side asleep waiting for it.
    std::thread::id         leader_thread;
    std::atomic<uint32_t>   turn{0};
    std::atomic<bool>       turn_sleeping[2] = {};
    std::mutex              turn_lock;
    std::condition_variable turn_changed;

    // The direct link (see the top of this file). direct_wanted: the
    // leader's core took it, so followers start taking turns.
    LibretroLinkDirect direct[LIBRETRO_LINK_CONSOLES] = {};
    bool direct_wanted = false;

    // Netpacket (libretro_netpacket.h): each console's inbox, under `lock`.
    LibretroNetpacketInbox netpacket_inbox[LIBRETRO_LINK_CONSOLES];
    // And the network's remote consoles, under `lock` too.
    LibretroNetpacketNet netpacket_net;

    // EXT_LINK_WANTED from the leader's core: the game tried the cable with
    // nobody on it (libretro_link_session_wanted).
    std::atomic<uint64_t> wanted{0};
};

// The bus (LIBRETRO_LINK_CONSOLES consoles). False if out of memory (logged).
// (Also readies the direct link's handles.)
bool libretro_link_session_create(LibretroLinkSession* session);
// Releases the bus (every advance returns) and frees it. Every host must have
// unloaded its game (every follower finished) first.
void libretro_link_session_destroy(LibretroLinkSession* session);

// What GET_LINK_INTERFACE answers to the core of `console`. Called from the
// environment callback.
bool libretro_link_session_environment(LibretroLinkSession* session, uint32_t console, retro_link_interface* link);

// Around each retro_run of `console` (libretro_host_run_frame). begin: a
// follower waits for the leader to start the same frame; false = it was told
// to stop (or the bus was released while it waited): don't run. end: the
// leader waits for every joined follower to finish the same frame, then ends
// the step.
bool libretro_link_session_frame_begin(LibretroLinkSession* session, uint32_t console);
void libretro_link_session_frame_end(LibretroLinkSession* session, uint32_t console);
// frame_begin's wait alone, for a tool that times a follower's frames
// without that wait (tools/bench.cpp): returns once the leader started the
// frame the follower runs next; false as frame_begin's. From the follower's run.
bool libretro_link_session_wait_leader(LibretroLinkSession* session, uint32_t console);

// What EXT_GET_DIRECT_LINK answers to the core of `console` (false only for
// a bad console).
bool libretro_link_session_direct(LibretroLinkSession* session, uint32_t console, retro_ext_direct_link* link);

// How a follower should run: taking turns when the leader's core took the
// direct link, else on a thread.
LibretroLinkRun libretro_link_session_follower_run(const LibretroLinkSession* session);

// What the frontend needs to offer more consoles: whether the leader's core
// asked for the interface or gave netpacket, the most consoles its cable
// joins (0: it gave no port list) and its first port's protocol ("gb-sio",
// "gba-sio"; "" for none seen yet). Any thread.
struct LibretroLinkLeaderInfo
{
    bool     interface_given = false;
    bool     netpacket_given = false;
    uint32_t max_consoles = 0;
    char     protocol_id[LIBRETRO_LINK_PROTOCOL_MAX] = {};
};
LibretroLinkLeaderInfo libretro_link_session_leader_info(LibretroLinkSession* session);

// A console's core runs at `fps` (its game's timing): at free pace a
// follower runs a frame each 1/fps. The host calls it when a game loads and
// when its core changes its speed (SET_SYSTEM_AV_INFO).
void libretro_link_session_set_fps(LibretroLinkSession* session, uint32_t console, double fps);

// The leader's core said the game tried the cable with nobody on it
// (RETRO_ENVIRONMENT_EXT_LINK_WANTED). Called from the environment callback;
// a follower's call is ignored (only the game asks for more consoles).
void libretro_link_session_link_wanted(LibretroLinkSession* session, uint32_t console);
// How many times it did, since the session was made: the frontend compares
// with what it saw last. Any thread.
uint64_t libretro_link_session_wanted(const LibretroLinkSession* session);

// After the console's retro_unserialize or retro_reset (at a frame edge):
// its ticks may have jumped, and the bus pairs them with the timeline again.
void libretro_link_session_renumbered(LibretroLinkSession* session, uint32_t console);

// After the console's retro_unload_game: its ports leave the bus.
void libretro_link_session_console_gone(LibretroLinkSession* session, uint32_t console);

// A follower has joined the lockstep (its game loaded) and not left yet: the
// consoles are linked. One still loading, or one whose core or game failed,
// doesn't count. Any thread.
bool libretro_link_session_has_follower(LibretroLinkSession* session);

// After the console's core was unloaded (retro_deinit): it no longer has the
// interface; the next core asks again, or doesn't.
void libretro_link_session_core_gone(LibretroLinkSession* session, uint32_t console);

// A console for a new follower (set host->link_console to it before its core
// loads): the lowest free one. 0 when none is free, or when a follower taking
// turns or the direct link (one follower only) already has one. Free it with
// libretro_link_session_finish_console, started or not.
uint32_t libretro_link_session_new_follower(LibretroLinkSession* session);

// The follower takes part in the lockstep: call from its thread once its game
// is loaded, before its first run_frame. The leader joins it at its next frame
// end, where every console stands at an edge; its ports are cabled to the
// leader's of the same number and protocol there, and it runs from the
// leader's next frame on (its first frame_begin waits for that).
void libretro_link_session_join(LibretroLinkSession* session, uint32_t console);
// The follower's run is done (after its unload): its cables come out and
// the leader no longer waits.
void libretro_link_session_leave(LibretroLinkSession* session, uint32_t console);

// Runs entry(user), follower `console`'s whole life (load, join, frames until
// run_frame returns false, unload, leave), on a thread of its own, running
// at once with the others (run thread) or taking turns with the leader (run
// turns: one follower only). One taking turns only starts at the leader's
// next frame end, and its load runs inside that frame. The leader's frame
// ends once every joined follower has ended the same frame. False
// (logged) if it couldn't start. stop asks `console` to leave at its next
// frame start; finish stops it, waits for its entry to return and frees the
// console (also one never started). From the leader's thread, between leader
// frames.
bool libretro_link_session_start_console(LibretroLinkSession* session, uint32_t console, LibretroLinkRun run,
                                         void (*entry)(void* user), void* user);
void libretro_link_session_stop_console(LibretroLinkSession* session, uint32_t console);
void libretro_link_session_finish_console(LibretroLinkSession* session, uint32_t console);

// Follower `console` joined and waits for the leader's next frame, asked from
// the leader's thread between two of its own: nothing of its core runs until
// then, so its save memory may be read from there. False at free pace, where a
// follower runs on by itself.
bool libretro_link_session_waits(LibretroLinkSession* session, uint32_t console);

// --- The consoles' state together (rollback over two linked consoles) --------
//
// For the leader and one follower taking turns, called from the leader's
// thread between two of its frames: both stand at a frame edge then, and the
// follower's thread waits for its turn, so its core may be used from here.

// The cable starts over: a bus made afresh, the frames counted from 0 and
// nothing in flight, with the same cables. Two machines that do it with the
// same two states in their cores go on alike. follower_first: the follower is
// console 1 on the bus and runs first each frame, the leader console 2 (a
// cable may give its first console a part of its own: a Game Boy Advance's
// clocks the transfers). False (logged) if they don't stand so, or out of memory.
bool libretro_link_session_start_over(LibretroLinkSession* session, bool follower_first);

// The two stand as said above: the leader runs no frame, the follower is
// joined and takes turns.
bool libretro_link_session_at_edge(LibretroLinkSession* session);

// What is on the cable: the bus (link_bus_save) or the direct link, and the
// frame count. With each core's own state of the same edge it is the whole
// pair's. The size changes with the messages in flight: false if `size` bytes
// aren't enough for it, or if they don't stand at an edge.
bool libretro_link_session_save_state(LibretroLinkSession* session, uint8_t* data, size_t size, size_t* written);
// After both cores loaded theirs. False (logged) if it is malformed or
// another pair's; the cable is as it was then.
bool libretro_link_session_load_state(LibretroLinkSession* session, const uint8_t* data, size_t size);
