// Two linked consoles as one game (libretro_link_pair.h).

#include "libretro_link_pair.h"

#include <cstring>

#include "host_log.h"

// A state: each console's size (32 bits, little endian), the two cores' states,
// then the cable's.
constexpr size_t PAIR_HEADER = LIBRETRO_LINK_PAIR_CONSOLES * 4;

// Frames the two run together before a state is loaded, and how many of the
// leader's a follower may take to join (its core and game are loaded by then).
constexpr uint32_t SETTLE_FRAMES = 3;
constexpr uint32_t SETTLE_FRAMES_MAX = 60;

static LibretroHost* leader_of(const LibretroLinkPair* pair)
{
    return pair->consoles[0]->link_console == 0 ? pair->consoles[0] : pair->consoles[1];
}

bool libretro_link_pair_supported(LibretroLinkSession* session, LibretroHost* leader)
{
    bool cable = libretro_link_session_leader_info(session).interface_given ||
                 libretro_link_session_follower_run(session) == LibretroLinkRun::turns;
    return cable && leader->calendar_asked && libretro_rollback_support(leader) == RollbackSupport::rollback;
}

void libretro_link_pair_follow(LibretroHost* host)
{
    bool runs = true;
    while (runs)
    {
        runs = libretro_host_run_frame(host);
    }
}

bool libretro_link_pair_settle(LibretroLinkPair* pair)
{
    // Frames until the follower has joined, then its first ones.
    uint32_t together = 0;
    for (uint32_t i = 0; i < SETTLE_FRAMES_MAX && together < SETTLE_FRAMES; i++)
    {
        if (!libretro_host_run_frame(leader_of(pair)))
        {
            return false;
        }
        together += libretro_link_session_at_edge(pair->session) ? 1u : 0u;
    }
    return together == SETTLE_FRAMES;
}

bool libretro_link_pair_start(LibretroLinkPair* pair)
{
    // Player 1's console is the bus's first on every device.
    return libretro_link_session_start_over(pair->session, pair->consoles[0]->link_console != 0);
}

// ---------------------------------------------------------------------------
// State
// ---------------------------------------------------------------------------

size_t libretro_link_pair_state_room(LibretroLinkPair* pair)
{
    size_t room = PAIR_HEADER + LIBRETRO_LINK_PAIR_CABLE_ROOM;
    for (uint32_t i = 0; i < LIBRETRO_LINK_PAIR_CONSOLES; i++)
    {
        pair->sizes[i] = libretro_host_state_size(pair->consoles[i]);
        if (pair->sizes[i] == 0)
        {
            return 0;
        }
        room += pair->sizes[i];
    }
    return room;
}

// With the size it had; a state that no longer fits it (mGBA's grows once the
// game shows which save it has) asks again.
static bool save_console(LibretroLinkPair* pair, uint32_t console, uint8_t* data, size_t room)
{
    LibretroHost* host = pair->consoles[console];
    size_t size = pair->sizes[console];
    if (size != 0 && size <= room && libretro_host_serialize_to(host, data, size))
    {
        return true;
    }
    pair->sizes[console] = libretro_host_state_size(host);
    size = pair->sizes[console];
    return size != 0 && size <= room && libretro_host_serialize_to(host, data, size);
}

bool libretro_link_pair_save(LibretroLinkPair* pair, uint8_t* data, size_t room, size_t* written)
{
    size_t at = PAIR_HEADER;
    if (room < PAIR_HEADER)
    {
        return false;
    }
    for (uint32_t i = 0; i < LIBRETRO_LINK_PAIR_CONSOLES; i++)
    {
        if (!save_console(pair, i, data + at, room - at))
        {
            host_log(LogLevel::error, "Link pair: console %u's state can't be saved (%zu bytes, %zu left)", i + 1,
                     pair->sizes[i], room - at);
            return false;
        }
        size_t size = pair->sizes[i];
        for (uint32_t byte = 0; byte < 4; byte++)
        {
            data[i * 4 + byte] = static_cast<uint8_t>(size >> (8 * byte));
        }
        at += size;
    }
    size_t cable = 0;
    if (!libretro_link_session_save_state(pair->session, data + at, room - at, &cable))
    {
        host_log(LogLevel::error, "Link pair: the cable's state can't be saved (%zu bytes left)", room - at);
        return false;
    }
    *written = at + cable;
    return true;
}

bool libretro_link_pair_load(LibretroLinkPair* pair, const uint8_t* data, size_t size)
{
    size_t sizes[LIBRETRO_LINK_PAIR_CONSOLES] = {};
    size_t at = PAIR_HEADER;
    if (size < PAIR_HEADER)
    {
        return false;
    }
    for (uint32_t i = 0; i < LIBRETRO_LINK_PAIR_CONSOLES; i++)
    {
        for (uint32_t byte = 0; byte < 4; byte++)
        {
            sizes[i] |= static_cast<size_t>(data[i * 4 + byte]) << (8 * byte);
        }
        if (sizes[i] > size - at)
        {
            host_log(LogLevel::error, "Link pair: a malformed state (%zu bytes)", size);
            return false;
        }
        at += sizes[i];
    }
    at = PAIR_HEADER;
    for (uint32_t i = 0; i < LIBRETRO_LINK_PAIR_CONSOLES; i++)
    {
        if (!libretro_host_unserialize_linked(pair->consoles[i], data + at, sizes[i]))
        {
            host_log(LogLevel::error, "Link pair: console %u's core refused its state (%zu bytes)", i + 1, sizes[i]);
            return false;
        }
        at += sizes[i];
    }
    return libretro_link_session_load_state(pair->session, data + at, size - at);
}

bool libretro_link_pair_snapshot(LibretroLinkPair* pair, std::vector<uint8_t>* out)
{
    out->clear();
    for (uint32_t i = 0; i < LIBRETRO_LINK_PAIR_CONSOLES; i++)
    {
        libretro_rollback_add_memory(pair->consoles[i], out);
    }
    size_t room = libretro_link_pair_state_room(pair);
    if (room == 0)
    {
        host_log(LogLevel::error, "Link pair: a core has no state to send");
        return false;
    }
    size_t at = out->size();
    out->resize(at + room, 0);
    size_t written = 0;
    if (!libretro_link_pair_save(pair, out->data() + at, room, &written))
    {
        return false;
    }
    out->resize(at + written);
    return true;
}

bool libretro_link_pair_load_snapshot(LibretroLinkPair* pair, const uint8_t* data, size_t size)
{
    size_t at = 0;
    for (uint32_t i = 0; i < LIBRETRO_LINK_PAIR_CONSOLES; i++)
    {
        size_t used = 0;
        if (!libretro_rollback_load_memory(pair->consoles[i], data + at, size - at, &used))
        {
            return false;
        }
        at += used;
    }
    return libretro_link_pair_load(pair, data + at, size - at);
}

bool libretro_link_pair_hash_ram(LibretroLinkPair* pair, uint64_t* hash)
{
    uint64_t both = 0;
    for (uint32_t i = 0; i < LIBRETRO_LINK_PAIR_CONSOLES; i++)
    {
        const uint8_t* data = nullptr;
        size_t size = 0;
        if (!libretro_host_memory(pair->consoles[i], RETRO_MEMORY_SYSTEM_RAM, &data, &size))
        {
            return false;
        }
        both = i == 0 ? libretro_rollback_hash(data, size) : libretro_rollback_hash_more(both, data, size);
    }
    *hash = both;
    return true;
}

// ---------------------------------------------------------------------------
// Frames
// ---------------------------------------------------------------------------

bool libretro_link_pair_run(LibretroLinkPair* pair, const RollbackInput* inputs)
{
    for (uint32_t i = 0; i < LIBRETRO_LINK_PAIR_CONSOLES; i++)
    {
        LibretroInputState state;
        state.joypad_buttons[0] = inputs[i].buttons;
        std::memcpy(state.analog[0], inputs[i].analog, sizeof(inputs[i].analog));
        if ((inputs[i].events & ROLLBACK_EVENT_RESET) != 0)
        {
            libretro_host_reset(pair->consoles[i]);
        }
        libretro_host_set_input(pair->consoles[i], &state);
    }
    // The leader's frame has the follower's inside it, and ends once both did.
    return libretro_host_run_frame(leader_of(pair)) && libretro_link_session_at_edge(pair->session);
}

// ---------------------------------------------------------------------------
// As a RollbackGame
// ---------------------------------------------------------------------------

static size_t game_state_room(void* user)
{
    return libretro_link_pair_state_room(static_cast<LibretroLinkPair*>(user));
}

static bool game_save(void* user, uint8_t* data, size_t room, size_t* written)
{
    return libretro_link_pair_save(static_cast<LibretroLinkPair*>(user), data, room, written);
}

static bool game_load(void* user, const uint8_t* data, size_t size)
{
    return libretro_link_pair_load(static_cast<LibretroLinkPair*>(user), data, size);
}

static bool game_run(void* user, const RollbackInput* inputs, uint32_t players)
{
    return players == LIBRETRO_LINK_PAIR_CONSOLES && libretro_link_pair_run(static_cast<LibretroLinkPair*>(user), inputs);
}

static bool game_hash_ram(void* user, uint64_t* hash)
{
    return libretro_link_pair_hash_ram(static_cast<LibretroLinkPair*>(user), hash);
}

// The console this device doesn't play is never drawn: nobody sees it.
static void game_set_output(void* user, RollbackOutput output)
{
    LibretroLinkPair* pair = static_cast<LibretroLinkPair*>(user);
    for (uint32_t i = 0; i < LIBRETRO_LINK_PAIR_CONSOLES; i++)
    {
        if (i == pair->shown)
        {
            libretro_rollback_host_output(pair->consoles[i], output);
        }
        else
        {
            libretro_host_set_hidden(pair->consoles[i], true);
        }
    }
}

static void game_set_played(void* user, bool played)
{
    LibretroLinkPair* pair = static_cast<LibretroLinkPair*>(user);
    for (uint32_t i = 0; i < LIBRETRO_LINK_PAIR_CONSOLES; i++)
    {
        LibretroHost* host = pair->consoles[i];
        libretro_host_set_savestate_context(host, played ? RETRO_SAVESTATE_CONTEXT_ROLLBACK_NETPLAY
                                                         : RETRO_SAVESTATE_CONTEXT_NORMAL);
        host->rolls_back = played;
        libretro_host_set_hidden(host, played && i != pair->shown);
    }
}

RollbackGame libretro_link_pair_game(LibretroLinkPair* pair)
{
    RollbackGame game;
    game.user = pair;
    game.state_room = game_state_room;
    game.save = game_save;
    game.load = game_load;
    game.run = game_run;
    game.hash_ram = game_hash_ram;
    game.set_played = game_set_played;
    game.set_output = game_set_output;
    return game;
}
