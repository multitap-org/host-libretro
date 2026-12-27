#pragma once

// Netpacket (RETRO_ENVIRONMENT_SET_NETPACKET_INTERFACE, env 78) between the
// consoles of one link session (libretro_link_session.h): copies of one core
// in this process, each on its own thread, that give the netpacket interface
// instead of the link bus. melonDS DS 1.4.0 does: two Nintendo DS consoles
// see each other's local wireless. gpSP does too.
//
// The session is the netpacket "server". Console 0 (the leader) is the host
// of the netpacket session, client_id 0; each follower is the client with
// its console number as client_id, as RetroArch numbers its players.
//   - A console is ON THE NET while its core gave the interface and it takes
//     part in the session: the leader always, a follower once it joined.
//   - A console's session starts (start) when another console is on the net
//     with it, and stops (stop) when none is left or its game unloads. Both
//     are called on the console's own thread, before its retro_run
//     (libretro_netpacket_frame), never in the middle of a frame.
//   - The leader is told of each follower that comes (connected) and goes
//     (disconnected), the host side's calls; followers never are.
//   - send copies the packet into the inbox of the console it names, or of
//     every other console on the net for RETRO_NETPACKET_BROADCAST, under the
//     session's lock. In one process nothing is lost or reordered, so every
//     packet travels as RETRO_NETPACKET_RELIABLE does, whatever its flags.
//   - The inbox is read on its console's thread: by poll_receive, which the
//     core calls when it wants packets at once (melonDS DS waits for a reply
//     that way, up to 25 ms), and before each retro_run. receive is called
//     outside the lock, so the core may send from inside it.
//   - Each inbox is a ring of LIBRETRO_NETPACKET_INBOX_BYTES made when the
//     core gives the interface (at retro_set_environment), never while a
//     game runs. A packet that doesn't fit is dropped, logged once until the
//     inbox empties: an inbox that full is a console that stopped reading.
//
// Consoles on netpacket and not on the bus run at their own pace
// (libretro_link_session.h, "free pace"): netpacket cores wait for each
// other in real time, as RetroArch's do across the network.
//
// The link session's own lock guards every inbox and every console's state.
// The functions given to the core find their console through the host's
// thread_local current instance (libretro_host_callbacks.cpp).

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <vector>

#include "libretro.h"

struct LibretroHost;
struct LibretroLinkSession;

// libretro: "A single packet sent via this interface can contain up to 64 KB of data."
constexpr size_t LIBRETRO_NETPACKET_MAX_BYTES = 65536;
// How long after the last packet from a peer the consoles still count as
// talking: a netpacket core's fast-forward inhibit holds only while they do
// (libretro_host_fast_forward_inhibited).
constexpr std::chrono::milliseconds LIBRETRO_NETPACKET_TALKING{3000};
// One console's inbox: room for 16 of the longest packets; melonDS DS sends
// frames of about 2 KB, a few dozen a frame.
constexpr size_t LIBRETRO_NETPACKET_INBOX_BYTES = 16 * (LIBRETRO_NETPACKET_MAX_BYTES + 8);

// What one console has waiting.
struct LibretroNetpacketInbox
{
    // A ring of records: 4 bytes of length (little end first), 2 of the
    // sender's client_id, then the packet. Made once, never grown.
    std::vector<uint8_t> ring;
    size_t first = 0;     // where the oldest record starts
    size_t used = 0;      // bytes in the ring
    // One packet taken out to hand to the core (receive is called with the
    // lock let go, so it can't point into the ring).
    std::vector<uint8_t> taken;
    bool drop_told = false;
};

// The host's side: what its core gave, and what it was last told.
struct LibretroNetpacketHost
{
    retro_netpacket_callback callback = {};
    bool     given = false;      // its core gave the interface
    bool     started = false;    // start was called, stop not yet
    uint32_t peers = 0;          // the leader: the followers it was told connected, by bit
    bool     refused_told = false;   // the leader's core refused a follower (connected false): logged once
    // When its core last got a packet from a peer (0: never): its consoles
    // talk while that is recent (LIBRETRO_NETPACKET_TALKING).
    std::chrono::steady_clock::time_point heard{};
};

// The host's core got a packet from a peer within LIBRETRO_NETPACKET_TALKING.
bool libretro_netpacket_talking(const LibretroHost* host);

// SET_NETPACKET_INTERFACE from the host's core: kept, and its inbox made.
// False when the host is on no link session or is the hidden run-ahead copy:
// the core then sees no netpacket, as before this existed.
bool libretro_netpacket_environment(LibretroHost* host, const retro_netpacket_callback* callback);

// On the console's thread, after the link session let its frame begin and
// before retro_run (libretro_host_run_frame): start or stop its session,
// tell the leader of followers that came or went, hand over what waits in
// its inbox, and call the core's poll. Calls into the core itself
// (libretro_host_enter): the caller is outside it.
void libretro_netpacket_frame(LibretroHost* host);

// Before retro_unload_game, inside the core (libretro_host_enter): stop its
// session if one runs, and empty its inbox.
void libretro_netpacket_game_gone(LibretroHost* host);

// After retro_deinit: the next core gives the interface again, or doesn't.
void libretro_netpacket_core_gone(LibretroLinkSession* session, uint32_t console);
