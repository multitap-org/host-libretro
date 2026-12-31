#include "libretro_rollback.h"

#include <cstring>

#include "host_log.h"
#include "libretro_host_internal.h"

// No state is kept in this slot.
constexpr uint32_t NO_FRAME = UINT32_MAX;

static uint32_t state_slot(const LibretroRollback* rollback, uint32_t frame)
{
    return frame % rollback->state_count;
}

static uint32_t input_slot(uint32_t frame)
{
    return frame % ROLLBACK_INPUT_RING;
}

// Every frame below this one can't change for that player. One who left and
// whose last inputs are all here is never waited for again.
static uint32_t player_confirmed_until(const LibretroRollback* rollback, uint32_t player)
{
    if (rollback->dropped[player] && rollback->confirmed_until[player] >= rollback->dropped_from[player])
    {
        return UINT32_MAX;
    }
    return rollback->confirmed_until[player];
}

static uint32_t oldest_unconfirmed(const LibretroRollback* rollback)
{
    uint32_t oldest = UINT32_MAX;
    for (uint32_t p = 0; p < rollback->config.players; p++)
    {
        uint32_t until = player_confirmed_until(rollback, p);
        if (until < oldest)
        {
            oldest = until;
        }
    }
    return oldest;
}

static bool same_input(const RollbackInput* a, const RollbackInput* b)
{
    return a->buttons == b->buttons && a->events == b->events && a->analog[0][0] == b->analog[0][0] &&
           a->analog[0][1] == b->analog[0][1] && a->analog[1][0] == b->analog[1][0] &&
           a->analog[1][1] == b->analog[1][1];
}

// `frame` ran with a guess that was wrong: replay from it (or from an earlier one).
static void mark_wrong(LibretroRollback* rollback, uint32_t frame)
{
    if (!rollback->wrong || frame < rollback->wrong_from)
    {
        rollback->wrong_from = frame;
    }
    rollback->wrong = true;
}

uint64_t libretro_rollback_hash(const uint8_t* data, size_t size)
{
    return libretro_rollback_hash_more(0xcbf29ce484222325ull, data, size);
}

uint64_t libretro_rollback_hash_more(uint64_t hash, const uint8_t* data, size_t size)
{
    size_t at = 0;
    for (; at + sizeof(uint64_t) <= size; at += sizeof(uint64_t))
    {
        uint64_t word = 0;
        std::memcpy(&word, data + at, sizeof(word));
        hash ^= word;
        hash *= 0x100000001b3ull;
        hash ^= hash >> 32;   // the product only carries upwards: bring the high bits down
    }
    for (; at < size; at++)
    {
        hash ^= data[at];
        hash *= 0x100000001b3ull;
    }
    return hash;
}

RollbackSupport libretro_rollback_support(LibretroHost* host)
{
    if (libretro_host_state_size(host) == 0)
    {
        return RollbackSupport::no_states;
    }
    constexpr uint64_t UNSENDABLE = RETRO_SERIALIZATION_QUIRK_INCOMPLETE | RETRO_SERIALIZATION_QUIRK_SINGLE_SESSION;
    if ((host->serialization_quirks & UNSENDABLE) != 0)
    {
        return RollbackSupport::state_unsendable;
    }
    return RollbackSupport::rollback;
}

// ---------------------------------------------------------------------------
// One core as a RollbackGame (`user` is its LibretroHost)
// ---------------------------------------------------------------------------

static size_t core_state_room(void* user)
{
    return libretro_host_state_size(static_cast<LibretroHost*>(user));
}

static bool core_save(void* user, uint8_t* data, size_t room, size_t* written)
{
    LibretroHost* host = static_cast<LibretroHost*>(user);
    size_t size = libretro_host_state_size(host);
    if (size == 0 || size > room || !libretro_host_serialize_to(host, data, size))
    {
        return false;
    }
    *written = size;
    return true;
}

static bool core_load(void* user, const uint8_t* data, size_t size)
{
    return libretro_host_unserialize(static_cast<LibretroHost*>(user), data, size);
}

static bool core_run(void* user, const RollbackInput* inputs, uint32_t players)
{
    LibretroHost* host = static_cast<LibretroHost*>(user);
    LibretroInputState state;
    uint8_t events = 0;
    for (uint32_t p = 0; p < players; p++)
    {
        state.joypad_buttons[p] = inputs[p].buttons;
        std::memcpy(state.analog[p], inputs[p].analog, sizeof(inputs[p].analog));
        events |= inputs[p].events;
    }
    if ((events & ROLLBACK_EVENT_RESET) != 0)
    {
        libretro_host_reset(host);
    }
    libretro_host_set_input(host, &state);
    return libretro_host_run_frame(host);
}

static bool core_hash_ram(void* user, uint64_t* hash)
{
    const uint8_t* data = nullptr;
    size_t size = 0;
    if (!libretro_host_memory(static_cast<LibretroHost*>(user), RETRO_MEMORY_SYSTEM_RAM, &data, &size))
    {
        return false;
    }
    *hash = libretro_rollback_hash(data, size);
    return true;
}

static void core_set_played(void* user, bool played)
{
    LibretroHost* host = static_cast<LibretroHost*>(user);
    libretro_host_set_savestate_context(host, played ? RETRO_SAVESTATE_CONTEXT_ROLLBACK_NETPLAY
                                                     : RETRO_SAVESTATE_CONTEXT_NORMAL);
    host->rolls_back = played;
}

static void core_set_hidden(void* user, bool hidden)
{
    libretro_host_set_hidden(static_cast<LibretroHost*>(user), hidden);
}

// ---------------------------------------------------------------------------
// Create, restart, destroy
// ---------------------------------------------------------------------------

void libretro_rollback_restart(LibretroRollback* rollback)
{
    rollback->frame = 0;
    for (uint32_t i = 0; i <= ROLLBACK_MAX_DEPTH; i++)
    {
        rollback->state_frame[i] = NO_FRAME;
    }
    for (uint32_t p = 0; p < ROLLBACK_MAX_PLAYERS; p++)
    {
        rollback->confirmed_until[p] = 0;
        rollback->dropped[p] = false;
        rollback->dropped_from[p] = 0;
    }
    rollback->wrong = false;
    rollback->wrong_from = 0;
    rollback->hash_next = 0;
    rollback->hash_taken = false;
}

bool libretro_rollback_create(LibretroRollback* rollback, LibretroHost* host, const RollbackConfig* config)
{
    if (!host->game_loaded)
    {
        host_log(LogLevel::error, "Rollback: no game is running");
        return false;
    }
    RollbackGame game;
    game.user = host;
    game.state_room = core_state_room;
    game.save = core_save;
    game.load = core_load;
    game.run = core_run;
    game.hash_ram = core_hash_ram;
    game.set_played = core_set_played;
    game.set_hidden = core_set_hidden;
    return libretro_rollback_create_game(rollback, &game, config);
}

bool libretro_rollback_create_game(LibretroRollback* rollback, const RollbackGame* game, const RollbackConfig* config)
{
    // A check waits for its frame to be confirmed, at most a depth later: the
    // next one must not come before (there is room for one).
    bool hash_ok = config->hash_every == 0 || config->hash_every > ROLLBACK_MAX_DEPTH;
    if (config->players == 0 || config->players > ROLLBACK_MAX_PLAYERS || config->depth > ROLLBACK_MAX_DEPTH || !hash_ok)
    {
        host_log(LogLevel::error, "Rollback: %u players, depth %u, a check every %u frames: out of range", config->players,
                 config->depth, config->hash_every);
        return false;
    }
    size_t size = game->state_room(game->user);
    if (size == 0 && config->depth > 0)
    {
        host_log(LogLevel::error, "Rollback: the core can't save states");
        return false;
    }
    rollback->game = *game;
    rollback->config = *config;
    rollback->state_size = size;
    rollback->state_count = config->depth > 0 ? config->depth + 1 : 0;
    for (uint32_t i = 0; i < rollback->state_count; i++)
    {
        rollback->states[i].assign(size, 0);   // once: never grown afterwards
    }
    rollback->hash_buffer.assign(size, 0);
    rollback->stats = RollbackStats{};
    libretro_rollback_restart(rollback);
    game->set_played(game->user, true);
    host_log(LogLevel::info, "Rollback: %u players, depth %u, state %zu bytes%s", config->players, config->depth, size,
             config->replay_video ? ", replays drawn" : "");
    return true;
}

void libretro_rollback_destroy(LibretroRollback* rollback)
{
    if (rollback->game.user != nullptr)
    {
        rollback->game.set_hidden(rollback->game.user, false);
        rollback->game.set_played(rollback->game.user, false);
    }
    for (uint32_t i = 0; i <= ROLLBACK_MAX_DEPTH; i++)
    {
        rollback->states[i].clear();
        rollback->states[i].shrink_to_fit();
    }
    rollback->hash_buffer.clear();
    rollback->hash_buffer.shrink_to_fit();
    rollback->state_count = 0;
    rollback->game = RollbackGame{};
}

// ---------------------------------------------------------------------------
// The game carried to another machine
// ---------------------------------------------------------------------------
//
// Three sizes (32 bits, little endian), then the bytes in the same order: the
// save RAM, the clock (RTC), the state.

constexpr uint32_t SNAPSHOT_PARTS = 3;
constexpr size_t   SNAPSHOT_HEADER = SNAPSHOT_PARTS * 4;

// The core's memory areas a snapshot carries, before the state.
static const unsigned SNAPSHOT_MEMORY[SNAPSHOT_PARTS - 1] = { RETRO_MEMORY_SAVE_RAM, RETRO_MEMORY_RTC };

static void put_u32(uint8_t* out, uint32_t value)
{
    for (uint32_t i = 0; i < 4; i++)
    {
        out[i] = static_cast<uint8_t>(value >> (8 * i));
    }
}

static uint32_t get_u32(const uint8_t* data)
{
    uint32_t value = 0;
    for (uint32_t i = 0; i < 4; i++)
    {
        value |= static_cast<uint32_t>(data[i]) << (8 * i);
    }
    return value;
}

bool libretro_rollback_snapshot(LibretroHost* host, std::vector<uint8_t>* out)
{
    size_t state_size = libretro_host_state_size(host);
    if (state_size == 0)
    {
        host_log(LogLevel::error, "Rollback: the core has no state to send");
        return false;
    }
    out->assign(SNAPSHOT_HEADER, 0);
    for (uint32_t part = 0; part + 1 < SNAPSHOT_PARTS; part++)
    {
        const uint8_t* data = nullptr;
        size_t size = 0;
        if (libretro_host_memory(host, SNAPSHOT_MEMORY[part], &data, &size))
        {
            put_u32(out->data() + part * 4, static_cast<uint32_t>(size));
            out->insert(out->end(), data, data + size);
        }
    }
    size_t at = out->size();
    out->resize(at + state_size, 0);
    put_u32(out->data() + (SNAPSHOT_PARTS - 1) * 4, static_cast<uint32_t>(state_size));
    if (!libretro_host_serialize_to(host, out->data() + at, state_size))
    {
        host_log(LogLevel::error, "Rollback: the core couldn't save the state to send");
        out->clear();   // half a snapshot is none
        return false;
    }
    return true;
}

// `size` bytes from another machine into one of the core's memory areas. An
// area of another size is left alone: some cores learn their save's size as
// the game runs, and their state has it too.
static void load_memory(LibretroHost* host, unsigned id, const uint8_t* data, size_t size)
{
    size_t memory_size = 0;
    void* memory = libretro_host_memory_region(host, id, &memory_size);
    if (memory == nullptr || memory_size != size)
    {
        host_log(LogLevel::warning, "Rollback: memory %u is %zu bytes here and %zu there: only the state has it", id,
                 memory != nullptr ? memory_size : 0, size);
        return;
    }
    std::memcpy(memory, data, size);
}

static bool load_snapshot(LibretroHost* host, const uint8_t* data, size_t size, bool linked)
{
    if (!host->game_loaded || size < SNAPSHOT_HEADER)
    {
        host_log(LogLevel::error, "Rollback: no game for the state received, or it is cut (%zu bytes)", size);
        return false;
    }
    size_t sizes[SNAPSHOT_PARTS] = {};
    uint64_t total = SNAPSHOT_HEADER;
    for (uint32_t part = 0; part < SNAPSHOT_PARTS; part++)
    {
        sizes[part] = get_u32(data + part * 4);
        total += sizes[part];
    }
    if (total != size || sizes[SNAPSHOT_PARTS - 1] == 0)
    {
        host_log(LogLevel::error, "Rollback: the state received is malformed (%zu bytes, it says %llu)", size,
                 static_cast<unsigned long long>(total));
        return false;
    }
    size_t at = SNAPSHOT_HEADER;
    for (uint32_t part = 0; part + 1 < SNAPSHOT_PARTS; part++)
    {
        if (sizes[part] > 0)
        {
            load_memory(host, SNAPSHOT_MEMORY[part], data + at, sizes[part]);
        }
        at += sizes[part];
    }
    size_t state_size = sizes[SNAPSHOT_PARTS - 1];
    if (linked ? !libretro_host_unserialize_linked(host, data + at, state_size)
               : !libretro_host_unserialize(host, data + at, state_size))
    {
        host_log(LogLevel::error, "Rollback: the core refused the state received (%zu bytes)", state_size);
        return false;
    }
    return true;
}

bool libretro_rollback_load_snapshot(LibretroHost* host, const uint8_t* data, size_t size)
{
    return load_snapshot(host, data, size, false);
}

bool libretro_rollback_load_snapshot_linked(LibretroHost* host, const uint8_t* data, size_t size)
{
    return load_snapshot(host, data, size, true);
}

void libretro_rollback_add_memory(LibretroHost* host, std::vector<uint8_t>* out)
{
    for (uint32_t part = 0; part + 1 < SNAPSHOT_PARTS; part++)
    {
        const uint8_t* data = nullptr;
        size_t size = 0;
        bool there = libretro_host_memory(host, SNAPSHOT_MEMORY[part], &data, &size);
        uint8_t bytes[4] = {};
        put_u32(bytes, there ? static_cast<uint32_t>(size) : 0);
        out->insert(out->end(), bytes, bytes + sizeof(bytes));
        if (there)
        {
            out->insert(out->end(), data, data + size);
        }
    }
}

bool libretro_rollback_load_memory(LibretroHost* host, const uint8_t* data, size_t size, size_t* used)
{
    size_t at[SNAPSHOT_PARTS - 1] = {};
    size_t sizes[SNAPSHOT_PARTS - 1] = {};
    size_t end = 0;
    for (uint32_t part = 0; part + 1 < SNAPSHOT_PARTS; part++)
    {
        at[part] = end + 4;
        sizes[part] = size - end >= 4 ? get_u32(data + end) : 0;
        if (size - end < 4 || sizes[part] > size - at[part])
        {
            host_log(LogLevel::error, "Rollback: the save memory received is cut (%zu bytes)", size);
            return false;
        }
        end = at[part] + sizes[part];
    }
    for (uint32_t part = 0; part + 1 < SNAPSHOT_PARTS; part++)
    {
        if (sizes[part] > 0)
        {
            load_memory(host, SNAPSHOT_MEMORY[part], data + at[part], sizes[part]);
        }
    }
    *used = end;
    return true;
}

// ---------------------------------------------------------------------------
// Inputs
// ---------------------------------------------------------------------------

bool libretro_rollback_add_input(LibretroRollback* rollback, uint32_t player, uint32_t frame, const RollbackInput* input)
{
    if (player >= rollback->config.players)
    {
        return false;
    }
    uint32_t expected = rollback->confirmed_until[player];
    if (frame < expected)
    {
        return true;   // a repeat (each packet carries what wasn't acknowledged)
    }
    if (frame > expected)
    {
        return false;   // a gap: the frames before it come first
    }
    if (rollback->dropped[player] && frame >= rollback->dropped_from[player])
    {
        return true;   // they left before this one
    }
    // The ring holds the frames still needed: from the oldest one a rollback
    // may go back to.
    uint32_t keep_from = rollback->frame > ROLLBACK_MAX_DEPTH ? rollback->frame - ROLLBACK_MAX_DEPTH : 0;
    uint32_t oldest = oldest_unconfirmed(rollback);
    if (oldest < keep_from)
    {
        keep_from = oldest;
    }
    if (frame - keep_from >= ROLLBACK_INPUT_RING)
    {
        return false;
    }
    uint32_t slot = input_slot(frame);
    rollback->confirmed[slot][player] = *input;
    rollback->confirmed_until[player] = frame + 1;
    if (frame < rollback->frame && !same_input(&rollback->used[slot][player], input))
    {
        mark_wrong(rollback, frame);
    }
    return true;
}

bool libretro_rollback_add_local_input(LibretroRollback* rollback, uint32_t player, const RollbackInput* input, uint32_t delay)
{
    if (player >= rollback->config.players || delay > ROLLBACK_MAX_DELAY)
    {
        return false;
    }
    uint32_t target = rollback->frame + delay;
    bool taken = false;
    while (rollback->confirmed_until[player] <= target)
    {
        uint32_t frame = rollback->confirmed_until[player];
        RollbackInput filled = *input;
        if (frame != target)
        {
            filled.events = 0;   // once: an event isn't something held
        }
        if (!libretro_rollback_add_input(rollback, player, frame, &filled) ||
            rollback->confirmed_until[player] == frame)
        {
            return false;   // no room, or that player left
        }
        taken = true;
    }
    return taken;
}

bool libretro_rollback_input(const LibretroRollback* rollback, uint32_t player, uint32_t frame, RollbackInput* input)
{
    if (player >= rollback->config.players || frame >= rollback->confirmed_until[player] ||
        rollback->confirmed_until[player] - frame > ROLLBACK_INPUT_RING)
    {
        return false;
    }
    *input = rollback->confirmed[input_slot(frame)][player];
    return true;
}

bool libretro_rollback_drop_player(LibretroRollback* rollback, uint32_t player, uint32_t from)
{
    if (player >= rollback->config.players || from < rollback->confirmed_until[player])
    {
        return false;
    }
    rollback->dropped[player] = true;
    rollback->dropped_from[player] = from;
    // What ran since on a guess that wasn't "nothing pressed" is replayed.
    RollbackInput nothing;
    for (uint32_t frame = from; frame < rollback->frame; frame++)
    {
        if (!same_input(&rollback->used[input_slot(frame)][player], &nothing))
        {
            mark_wrong(rollback, frame);
            break;
        }
    }
    return true;
}

// The input `frame` runs with for that player: the confirmed one, or the last
// confirmed one again.
static RollbackInput player_input(const LibretroRollback* rollback, uint32_t player, uint32_t frame)
{
    RollbackInput input;
    uint32_t until = rollback->confirmed_until[player];
    if (rollback->dropped[player] && frame >= rollback->dropped_from[player])
    {
        return input;
    }
    if (frame < until)
    {
        return rollback->confirmed[input_slot(frame)][player];
    }
    if (until > 0)
    {
        input = rollback->confirmed[input_slot(until - 1)][player];   // predicted: still holding it
        input.events = 0;
    }
    return input;
}

// ---------------------------------------------------------------------------
// Frames
// ---------------------------------------------------------------------------

bool libretro_rollback_can_advance(const LibretroRollback* rollback)
{
    uint32_t oldest = oldest_unconfirmed(rollback);
    // Written as a difference: `oldest` may be the largest number.
    return rollback->frame < oldest || rollback->frame - oldest < rollback->config.depth;
}

bool libretro_rollback_set_depth(LibretroRollback* rollback, uint32_t depth)
{
    if (depth > 0 && depth + 1 > rollback->state_count)
    {
        return false;
    }
    if (depth != rollback->config.depth)
    {
        host_log(LogLevel::info, "Rollback: depth %u, was %u", depth, rollback->config.depth);
        rollback->config.depth = depth;
    }
    return true;
}

static bool save_state(LibretroRollback* rollback, uint32_t frame)
{
    uint32_t slot = state_slot(rollback, frame);
    size_t size = 0;
    if (!rollback->game.save(rollback->game.user, rollback->states[slot].data(), rollback->state_size, &size))
    {
        host_log(LogLevel::error, "Rollback: the state of frame %u can't be kept (room for %zu bytes)", frame,
                 rollback->state_size);
        rollback->state_frame[slot] = NO_FRAME;
        return false;
    }
    rollback->state_frame[slot] = frame;
    rollback->state_bytes[slot] = size;
    return true;
}

// The desync check of the frame about to run, over the game as it is now.
static void take_hash(LibretroRollback* rollback, uint32_t frame)
{
    uint64_t hash = 0;
    rollback->hash_taken = false;
    if (rollback->config.hash_state || !rollback->game.hash_ram(rollback->game.user, &hash))
    {
        if (rollback->hash_buffer.empty())
        {
            return;
        }
        // Bytes a core leaves unwritten must be the same on both machines.
        size_t size = 0;
        std::memset(rollback->hash_buffer.data(), 0, rollback->hash_buffer.size());
        if (!rollback->game.save(rollback->game.user, rollback->hash_buffer.data(), rollback->hash_buffer.size(), &size))
        {
            return;
        }
        hash = libretro_rollback_hash(rollback->hash_buffer.data(), size);
    }
    rollback->hash_frame = frame;
    rollback->hash_value = hash;
    rollback->hash_taken = true;
}

// Before `frame` runs (or runs again): what may be needed of the game as it is
// at its start. `kept`: its state is already there.
static bool frame_start(LibretroRollback* rollback, uint32_t frame, bool kept)
{
    if (rollback->config.hash_every > 0 && frame % rollback->config.hash_every == 0 && frame >= rollback->hash_next)
    {
        take_hash(rollback, frame);
    }
    // A frame every player confirmed never runs again: no state for it.
    if (kept || frame < oldest_unconfirmed(rollback))
    {
        return true;
    }
    return save_state(rollback, frame);
}

static bool run_frame(LibretroRollback* rollback, uint32_t frame)
{
    uint32_t slot = input_slot(frame);
    for (uint32_t p = 0; p < rollback->config.players; p++)
    {
        rollback->used[slot][p] = player_input(rollback, p, frame);
    }
    return rollback->game.run(rollback->game.user, rollback->used[slot], rollback->config.players);
}

bool libretro_rollback_correct(LibretroRollback* rollback)
{
    if (!rollback->wrong)
    {
        return true;
    }
    rollback->wrong = false;
    uint32_t from = rollback->wrong_from;
    uint32_t slot = rollback->state_count > 0 ? state_slot(rollback, from) : 0;
    if (rollback->state_count == 0 || rollback->state_frame[slot] != from ||
        !rollback->game.load(rollback->game.user, rollback->states[slot].data(), rollback->state_bytes[slot]))
    {
        host_log(LogLevel::error, "Rollback: no state for frame %u: can't go back", from);
        return false;
    }
    uint32_t back = rollback->frame - from;
    rollback->stats.rollbacks++;
    rollback->stats.frames_replayed += back;
    if (back > rollback->stats.deepest)
    {
        rollback->stats.deepest = back;
    }
    rollback->game.set_hidden(rollback->game.user, !rollback->config.replay_video);
    bool ok = true;
    for (uint32_t frame = from; frame < rollback->frame && ok; frame++)
    {
        // The replayed timeline replaces the old one, states and check included.
        ok = frame_start(rollback, frame, frame == from) && run_frame(rollback, frame);
    }
    rollback->game.set_hidden(rollback->game.user, false);
    return ok;
}

bool libretro_rollback_advance(LibretroRollback* rollback)
{
    if (!libretro_rollback_can_advance(rollback))
    {
        rollback->stats.stalls++;
        return false;
    }
    if (!libretro_rollback_correct(rollback) || !frame_start(rollback, rollback->frame, false) ||
        !run_frame(rollback, rollback->frame))
    {
        return false;
    }
    rollback->frame++;
    return true;
}

bool libretro_rollback_take_hash(LibretroRollback* rollback, uint32_t* frame, uint64_t* hash)
{
    // The start of frame f is the result of every frame before it: f's own
    // input needn't be confirmed, only those before.
    if (!rollback->hash_taken || rollback->hash_frame > oldest_unconfirmed(rollback) ||
        (rollback->wrong && rollback->wrong_from < rollback->hash_frame))
    {
        return false;
    }
    *frame = rollback->hash_frame;
    *hash = rollback->hash_value;
    rollback->hash_next = rollback->hash_frame + 1;
    rollback->hash_taken = false;
    return true;
}

// ---------------------------------------------------------------------------
// Time sync
// ---------------------------------------------------------------------------

constexpr int32_t  SYNC_ONE_FRAME = 256;     // RollbackSync::ahead_256's unit
constexpr int32_t  SYNC_AVERAGE = 32;        // packets the average leans on
constexpr int32_t  SYNC_MAX_DIFFERENCE = 64; // frames: a packet can't claim more
constexpr uint32_t SYNC_FRAMES_BETWEEN = 10; // frames shown between two waits at least

static int32_t sync_clamp(int32_t value)
{
    if (value > SYNC_MAX_DIFFERENCE)
    {
        return SYNC_MAX_DIFFERENCE;
    }
    return value < -SYNC_MAX_DIFFERENCE ? -SYNC_MAX_DIFFERENCE : value;
}

void libretro_rollback_sync_heard(RollbackSync* sync, uint32_t my_frame, uint32_t their_frame, int32_t their_advantage)
{
    int64_t difference = static_cast<int64_t>(my_frame) - static_cast<int64_t>(their_frame);
    if (difference > SYNC_MAX_DIFFERENCE || difference < -SYNC_MAX_DIFFERENCE)
    {
        difference = difference > 0 ? SYNC_MAX_DIFFERENCE : -SYNC_MAX_DIFFERENCE;
    }
    sync->local_advantage = static_cast<int32_t>(difference);
    int32_t sample = (sync->local_advantage - sync_clamp(their_advantage)) * SYNC_ONE_FRAME / 2;
    if (sync->heard < static_cast<uint32_t>(SYNC_AVERAGE))
    {
        sync->heard++;
    }
    sync->ahead_256 += (sample - sync->ahead_256) / static_cast<int32_t>(sync->heard);
}

bool libretro_rollback_sync_wait(RollbackSync* sync)
{
    sync->frames_since_wait++;
    if (sync->heard < static_cast<uint32_t>(SYNC_AVERAGE) || sync->ahead_256 < SYNC_ONE_FRAME ||
        sync->frames_since_wait <= SYNC_FRAMES_BETWEEN)
    {
        return false;
    }
    sync->ahead_256 -= SYNC_ONE_FRAME;
    sync->frames_since_wait = 0;
    return true;
}
