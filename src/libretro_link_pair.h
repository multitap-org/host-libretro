#pragma once

// Two linked consoles as one game, for rollback netplay (Andrés, 2026-12-29):
// both devices run both consoles, the cable stays inside each device and only
// the pads cross. This saves, loads and runs the two and what is on their
// cable together, and gives them to the engine (libretro_rollback.h) as a
// RollbackGame.
//
// The two are hosts of one link session (libretro_link_session.h): the leader,
// which is the frontend's own game, and one follower that takes turns with it
// (LibretroLinkRun::turns: one console runs at a time, in an order that
// depends only on the game). The follower's thread only runs its frames
// (libretro_link_pair_follow): its input and its state are this module's, from
// the leader's thread between frames.
//
// Consoles are in the players' order, the same on both devices, whichever of
// the two leads there: consoles[0] is player 1's and the bus's first.

#include <cstddef>
#include <cstdint>
#include <vector>

#include "libretro_host.h"
#include "libretro_link_session.h"
#include "libretro_rollback.h"

constexpr uint32_t LIBRETRO_LINK_PAIR_CONSOLES = 2;

// Room for what is on the cable, beside the two cores' states: the messages in
// flight are few and small (a serial port's are 8 to 12 bytes).
constexpr size_t LIBRETRO_LINK_PAIR_CABLE_ROOM = 64u * 1024u;

struct LibretroLinkPair
{
    LibretroLinkSession* session = nullptr;
    LibretroHost* consoles[LIBRETRO_LINK_PAIR_CONSOLES] = {};
    // Each core's state size as last asked: some cores make a whole state to
    // answer (mGBA), and a rollback saves one every frame.
    size_t sizes[LIBRETRO_LINK_PAIR_CONSOLES] = {};
    uint32_t shown = 0;       // the console this device plays: the other one is never drawn
};

// Whether two of this game's core can be played so, asked with its game
// running as the leader: its states can be sent, it has our link cable, and it
// holds its clock while it is played (libretro_host_calendar.h). The last also
// tells the builds whose state has what is on the cable from the older ones:
// each of our link cores got both together.
bool libretro_link_pair_supported(LibretroLinkSession* session, LibretroHost* leader);

// The follower's run once its game is loaded and it joined: its frames, until
// the session stops it.
void libretro_link_pair_follow(LibretroHost* host);

// Runs frames until the follower joined and both cores ran a few: before any
// state is loaded, since cores finish setting up in their first retro_run (a
// state loaded into mGBA or SameBoy before it doesn't go on the same). False
// if it never joined.
bool libretro_link_pair_settle(LibretroLinkPair* pair);

// Starts the two over from here: each core in the state it is in (or that was
// loaded into it before the cable went in), nothing on the cable, frame 0. The
// same on both devices then. False (logged) if they don't stand at an edge.
bool libretro_link_pair_start(LibretroLinkPair* pair);

// The two states and the cable's, as one.
size_t libretro_link_pair_state_room(LibretroLinkPair* pair);
bool libretro_link_pair_save(LibretroLinkPair* pair, uint8_t* data, size_t room, size_t* written);
bool libretro_link_pair_load(LibretroLinkPair* pair, const uint8_t* data, size_t size);

// The two and the cable as they are, for another device to go on from: each
// core's save memory (not every core keeps it in its state), then the state.
// Allocates: not for every frame.
bool libretro_link_pair_snapshot(LibretroLinkPair* pair, std::vector<uint8_t>* out);
// Puts one from another device in: every size in it is checked. The two must
// have settled and started (libretro_link_pair_start puts player 1 first on the
// cable here too). False (logged) if it is malformed or a core refused it.
bool libretro_link_pair_load_snapshot(LibretroLinkPair* pair, const uint8_t* data, size_t size);

// One frame of both, each with its player's input on its port 1. A RESET
// resets that player's console.
bool libretro_link_pair_run(LibretroLinkPair* pair, const RollbackInput* inputs);

// Both consoles' RAM, hashed. False if their core shows none.
bool libretro_link_pair_hash_ram(LibretroLinkPair* pair, uint64_t* hash);

// The two for libretro_rollback_create_game (2 players); `pair` outlives it.
RollbackGame libretro_link_pair_game(LibretroLinkPair* pair);
