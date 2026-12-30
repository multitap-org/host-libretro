#pragma once

// Rollback netplay's engine (Andrés, 2026-11-21: rollback lives in
// host-libretro). No sockets: the frontend carries the inputs between
// machines and feeds them here; this decides what the core runs.
//
// What it moves is a RollbackGame: a few functions that save, load and run it.
// One core (libretro_rollback_create) or two consoles joined by a cable
// (libretro_link_pair.h).
//
// Each frame runs with every player's input for that frame. A player whose
// input hasn't arrived yet is predicted to hold what they last held (the
// last confirmed input). When the real input arrives and differs from what
// was predicted, the state saved at the start of that frame is loaded and
// the frames since are run again, hidden (no picture, no sound; or drawn
// and dropped for cores whose logic needs video, RollbackConfig's
// replay_video: snes9x on Donkey Kong Country), before the next frame is
// shown.
//
// The engine never runs more than `depth` frames past the oldest frame some
// player hasn't confirmed: libretro_rollback_can_advance says when the
// frontend must wait (a stall) instead. With depth 0 it never guesses: a frame
// runs once every input for it is here (delay mode, also for a core or a
// machine that can't go back). The depth and the input delay are each
// machine's own business: what a frame runs with depends only on the
// confirmed inputs, so two machines may use different ones.
//
// Inputs arrive per player in frame order (each packet repeats what the other
// side hasn't acknowledged, so a lost one costs nothing): a frame already
// confirmed is ignored, one past the next expected is refused.
//
// RESET is part of an input (RollbackInput::events), so it happens at the same
// frame everywhere and a replay repeats it.
//
// Frames count from 0 at create and at every restart. A restart (a player
// joining, or a desync repaired) begins at the state the core is in; the
// snapshot functions carry that state to another machine.
//
// The states are allocated once, at create (what RollbackGame::state_room says
// then): a core whose state grows later fails the next save (logged), and
// the frontend falls back. Nothing is allocated per frame.

#include <cstddef>
#include <cstdint>
#include <vector>

#include "libretro_host.h"

constexpr uint32_t ROLLBACK_MAX_PLAYERS = 4;
constexpr uint32_t ROLLBACK_MAX_DEPTH   = 16;   // frames a rollback may go back
constexpr uint32_t ROLLBACK_MAX_DELAY   = 15;   // frames a player's own input may wait
constexpr uint32_t ROLLBACK_INPUT_RING  = 128;  // frames of input kept (> 2 depths + 2 delays: what arrives early)

// RollbackInput::events bits: what a player did to the console in that frame.
constexpr uint8_t ROLLBACK_EVENT_RESET = 1u << 0;   // the reset button, pressed before the frame runs

// One player's input for one frame: a RetroPad (Andrés: "phone maps, sends
// RetroPad"; the same for netplay).
struct RollbackInput
{
    uint16_t buttons = 0;          // bit N = RETRO_DEVICE_ID_JOYPAD_N
    int16_t  analog[2][2] = {};    // [left/right stick][x/y]
    uint8_t  events = 0;           // ROLLBACK_EVENT_*; never predicted
};

struct RollbackConfig
{
    uint32_t players = 2;          // ports 0..players-1, one player each
    uint32_t depth = 8;            // 0 (delay mode: nothing guessed, no states) .. ROLLBACK_MAX_DEPTH
    bool     replay_video = false; // replays drawn (and dropped) instead of hidden
    uint32_t hash_every = 60;      // frames between two desync checks (the same on every machine)
    bool     hash_state = false;   // check the core's state even if it shows its RAM (the same on every machine)
};

struct RollbackStats
{
    uint64_t rollbacks = 0;        // times a misprediction sent it back
    uint64_t frames_replayed = 0;
    uint32_t deepest = 0;          // frames gone back at most
    uint64_t stalls = 0;           // advances refused: a player too far behind
};

// What the engine moves. Each function gets `user`; one that fails logs why.
struct RollbackGame
{
    void* user = nullptr;
    // The most bytes a state may take while it plays; 0: it can't save them.
    size_t (*state_room)(void* user) = nullptr;
    // The game as it is, in `data` (room for `room` bytes): how many it took.
    bool (*save)(void* user, uint8_t* data, size_t room, size_t* written) = nullptr;
    bool (*load)(void* user, const uint8_t* data, size_t size) = nullptr;
    // One frame with each player's input, its events included.
    bool (*run)(void* user, const RollbackInput* inputs, uint32_t players) = nullptr;
    // The RAM as it is, hashed (libretro_rollback_hash); false if it shows none.
    bool (*hash_ram)(void* user, uint64_t* hash) = nullptr;
    // It is played by the engine from now on, or no more.
    void (*set_played)(void* user, bool played) = nullptr;
    // The frames that come are replayed ones: no picture, no sound.
    void (*set_hidden)(void* user, bool hidden) = nullptr;
};

struct LibretroRollback
{
    RollbackGame   game;
    RollbackConfig config;
    uint32_t       frame = 0;      // the next frame to run

    // The state at the start of frame f lives in states[f % state_count], for
    // the frames that ran on a guess (the others are never gone back to).
    std::vector<uint8_t> states[ROLLBACK_MAX_DEPTH + 1];
    size_t         state_bytes[ROLLBACK_MAX_DEPTH + 1] = {};   // what the game wrote there
    uint32_t       state_frame[ROLLBACK_MAX_DEPTH + 1] = {};
    uint32_t       state_count = 0;   // the depth at create + 1; 0 = no states
    size_t         state_size = 0;

    // Inputs by frame (slot f % ROLLBACK_INPUT_RING): what each player
    // confirmed, and what the frame ran with (predicted or confirmed).
    RollbackInput  confirmed[ROLLBACK_INPUT_RING][ROLLBACK_MAX_PLAYERS];
    RollbackInput  used[ROLLBACK_INPUT_RING][ROLLBACK_MAX_PLAYERS];
    uint32_t       confirmed_until[ROLLBACK_MAX_PLAYERS] = {};   // every frame below is confirmed for that player
    bool           wrong = false;  // a prediction turned out wrong: replay from `wrong_from`
    uint32_t       wrong_from = 0;

    // Players that left (libretro_rollback_drop_player): nothing pressed from
    // that frame on.
    bool           dropped[ROLLBACK_MAX_PLAYERS] = {};
    uint32_t       dropped_from[ROLLBACK_MAX_PLAYERS] = {};

    // The desync check: the hash taken at the start of `hash_frame`, replaced
    // when a replay goes over it, handed out once that frame can't change.
    std::vector<uint8_t> hash_buffer;   // a state only to hash (no RAM shown, or hash_state)
    uint32_t       hash_next = 0;       // checks before this frame were handed out (a replay may start on one)
    bool           hash_taken = false;
    uint32_t       hash_frame = 0;
    uint64_t       hash_value = 0;

    RollbackStats  stats;
};

// What a core can do, asked with its game running.
enum class RollbackSupport
{
    rollback,        // its states can be kept, loaded and sent
    no_states,       // it saves no states
    state_unsendable // its states only load in the run that saved them, or aren't whole
};

RollbackSupport libretro_rollback_support(LibretroHost* host);

// Starts at the core's current state, as frame 0. False (logged) if the
// config is out of range, no game runs, or the core can't save states and
// depth isn't 0.
bool libretro_rollback_create(LibretroRollback* rollback, LibretroHost* host, const RollbackConfig* config);
// The same over any game; what `game` points to must outlive the engine.
bool libretro_rollback_create_game(LibretroRollback* rollback, const RollbackGame* game, const RollbackConfig* config);
void libretro_rollback_destroy(LibretroRollback* rollback);

// Begins again at the state the core is in now, as frame 0: every input and
// kept state is forgotten, dropped players are back, the stats go on.
void libretro_rollback_restart(LibretroRollback* rollback);

// The game as it is now, for another machine to go on from: the core's save
// RAM and clock (not every core keeps them in its state) and its state.
// False if the core can't. Allocates: not for every frame.
bool libretro_rollback_snapshot(LibretroHost* host, std::vector<uint8_t>* out);

// Puts a snapshot from another machine into the core. Every size in it is
// checked against the data and the core. False (logged) if it is malformed or
// the core refused it.
bool libretro_rollback_load_snapshot(LibretroHost* host, const uint8_t* data, size_t size);
// The same for a console of a pair (libretro_link_pair.h), whose peer is loaded
// too before either goes on: libretro_link_pair_start after both.
bool libretro_rollback_load_snapshot_linked(LibretroHost* host, const uint8_t* data, size_t size);

// Only a core's save RAM and clock, for a snapshot of more than one core: a
// size (32 bits, little endian) and the bytes of each, added to `out`, and put
// back from the start of `data` (`used`: how much of it they were). False
// (logged) if they are cut; nothing went in then.
void libretro_rollback_add_memory(LibretroHost* host, std::vector<uint8_t>* out);
bool libretro_rollback_load_memory(LibretroHost* host, const uint8_t* data, size_t size, size_t* used);

// A player's input for `frame`, from the network. Returns false for a frame
// past the next one expected from that player, or too far ahead of what runs;
// true (and ignored) for one already confirmed.
bool libretro_rollback_add_input(LibretroRollback* rollback, uint32_t player, uint32_t frame, const RollbackInput* input);

// This machine's own player, once per frame shown: `input` becomes theirs for
// the frame `delay` frames ahead of the next one, and for any frame before it
// they had none for (the first call, or a delay that grew). Nothing happens
// when that frame already has one (a stall, or a delay that shrank): true if
// the input was taken. libretro_rollback_input hands the new ones to the
// network.
bool libretro_rollback_add_local_input(LibretroRollback* rollback, uint32_t player, const RollbackInput* input, uint32_t delay);

// A confirmed input, to send it: false if that frame isn't confirmed or is no
// longer kept.
bool libretro_rollback_input(const LibretroRollback* rollback, uint32_t player, uint32_t frame, RollbackInput* input);

// Whether the next frame may run: no player is `depth` frames or more behind.
bool libretro_rollback_can_advance(const LibretroRollback* rollback);

// Replays what a late input changed (if anything), then runs the next frame
// shown. False if it may not advance (counted as a stall) or the core failed
// (libretro_rollback_can_advance tells them apart).
bool libretro_rollback_advance(LibretroRollback* rollback);

// Only the replay: brings the frames already run in line with every input
// confirmed so far, without running a new one (advance does it first).
bool libretro_rollback_correct(LibretroRollback* rollback);

// How far it may guess from now on, up to the depth at create; 0 switches to
// delay mode. Frames already guessed are still put right. False if there is no
// room for that many states.
bool libretro_rollback_set_depth(LibretroRollback* rollback, uint32_t depth);

// A player left: from `from` on they press nothing and nobody waits for them.
// Every machine must use the same frame: the first one the host has no input
// for. False if this machine already has their input for that frame.
bool libretro_rollback_drop_player(LibretroRollback* rollback, uint32_t player, uint32_t from);

// The next desync check, once per `hash_every` frames (frame 0 included):
// the frame, and a hash of the game at its start, when every input before it
// is confirmed. Both machines get the same frames, so the frontend sends each
// one and compares it with the other's. False if there is none (yet). The hash
// is over the core's RAM if it shows it, over its state if not (some cores put
// bytes that aren't the game in their states); a core with neither has none.
bool libretro_rollback_take_hash(LibretroRollback* rollback, uint32_t* frame, uint64_t* hash);

// The desync check's hash (FNV-1a 64's steps, over 8 bytes at a time).
uint64_t libretro_rollback_hash(const uint8_t* data, size_t size);
// The same, going on from the hash of what came before.
uint64_t libretro_rollback_hash_more(uint64_t hash, const uint8_t* data, size_t size);

// --- Time sync --------------------------------------------------------------
//
// Two machines' clocks are never the same: the faster one would run ahead
// until it stalls, over and over, and every one of its frames would be a deep
// guess. Each side says in its packets which frame it is at and how far ahead
// of the other it sees itself. Both numbers include the trip, so half their
// difference is how far ahead it really is, whatever the ping. When it is, the
// frontend waits one frame.

struct RollbackSync
{
    int32_t  local_advantage = 0;    // my frame - the other's, when their last packet came (goes in my packets)
    int32_t  ahead_256 = 0;          // the average of half the difference, in 1/256 frames
    uint32_t heard = 0;              // packets averaged
    uint32_t frames_since_wait = 0;
};

// A packet from the other side: the frame it was at, and its local_advantage.
void libretro_rollback_sync_heard(RollbackSync* sync, uint32_t my_frame, uint32_t their_frame, int32_t their_advantage);

// Asked before each frame: true if this side should let one go by (a whole
// frame ahead on average, and not twice in a row).
bool libretro_rollback_sync_wait(RollbackSync* sync);
