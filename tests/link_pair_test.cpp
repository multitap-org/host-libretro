// Checks libretro_link_pair.h, two linked consoles moved by the rollback engine,
// with a core whose RAM shows any word of the cable lost, repeated or landed
// at another tick (test_link_core.cpp). As netplay plays it: two machines, both
// with both consoles; on the first one player 1's console leads, on the second
// player 2's. Checks that:
//   - from the two players' own states, both machines play every frame alike,
//     and end with the hash CMake gives, the same on every processor;
//   - each player's input late by 0..6 frames on the other machine: both end as
//     if every input had been on time, the engine's checks the same;
//   - RESET starts one player's console over, not the other's;
//   - a state of one machine loaded in the other goes on the same there;
//   - a state cut short or with wrong sizes is refused;
//   - the other player's console draws nothing.
//
// Usage: host_libretro_link_pair_test <core> <where to put its copies> <the hash it ends with>
// Exit code 0 = all checks passed. Each failure is printed.

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "host_fs.h"
#include "host_log.h"
#include "libretro_host.h"
#include "libretro_link_pair.h"
#include "libretro_link_session.h"
#include "test_check.h"

constexpr uint32_t PLAYERS     = LIBRETRO_LINK_PAIR_CONSOLES;
constexpr uint32_t MACHINES    = 2;
constexpr uint32_t FRAMES      = 300;
constexpr uint32_t RESET_FRAME = 150;
constexpr uint32_t HASH_EVERY  = 30;
constexpr uint32_t LATE_MAX    = 7;

struct Machine
{
    uint32_t             own = 0;            // its player, whose console leads
    LibretroLinkSession  session;
    LibretroHost         hosts[PLAYERS];     // by player
    std::string          cores[PLAYERS];     // a core is one instance per file
    uint32_t             follower = 0;
    LibretroLinkPair     pair;
    LibretroRollback     rollback;
};

static Machine g_machines[MACHINES];

static RollbackInput input_of(uint32_t player, uint32_t frame)
{
    uint32_t span = frame / (3 + player * 2);
    uint32_t x = span * 2654435761u + player * 40503u;
    x ^= x >> 13;
    RollbackInput input;
    input.buttons = static_cast<uint16_t>(x & 0x0FFFu);
    if (player == 1 && frame == RESET_FRAME)
    {
        input.events = ROLLBACK_EVENT_RESET;
    }
    return input;
}

// How late a player's input for `frame` gets to the other machine, in frames.
static uint32_t lateness(uint32_t player, uint32_t frame)
{
    uint32_t x = (frame + player * 7919u) * 2246822519u;
    x ^= x >> 15;
    return x % LATE_MAX;
}

static bool load_console(Machine* machine, uint32_t player)
{
    LibretroHostConfig config = {};
    return libretro_host_load_core(&machine->hosts[player], machine->cores[player].c_str(), &config) &&
           libretro_host_load_game(&machine->hosts[player], nullptr);
}

static void follower_run(void* user)
{
    Machine* machine = static_cast<Machine*>(user);
    uint32_t player = 1 - machine->own;
    LibretroHost* host = &machine->hosts[player];
    if (load_console(machine, player))
    {
        libretro_link_session_join(&machine->session, machine->follower);
        libretro_link_pair_follow(host);
        libretro_host_unload_game(host);
    }
    libretro_link_session_leave(&machine->session, machine->follower);
    libretro_host_unload_core(host);
}

static bool machine_open(Machine* machine, uint32_t own, const char* core, const std::string& copies)
{
    machine->own = own;
    for (uint32_t i = 0; i < PLAYERS; i++)
    {
        machine->cores[i] = copies + "-" + std::to_string(own * PLAYERS + i) + ".so";
        if (!host_fs_copy(core, machine->cores[i].c_str()))
        {
            return false;
        }
    }
    if (!libretro_link_session_create(&machine->session))
    {
        return false;
    }
    machine->hosts[own].link = &machine->session;
    machine->hosts[own].link_console = 0;
    return load_console(machine, own);
}

static bool machine_link(Machine* machine)
{
    uint32_t other = 1 - machine->own;
    machine->follower = libretro_link_session_new_follower(&machine->session);
    machine->hosts[other].link = &machine->session;
    machine->hosts[other].link_console = machine->follower;
    if (machine->follower == 0 || !libretro_link_session_start_console(&machine->session, machine->follower,
                                                                       LibretroLinkRun::turns, follower_run, machine))
    {
        return false;
    }
    machine->pair.session = &machine->session;
    machine->pair.consoles[0] = &machine->hosts[0];
    machine->pair.consoles[1] = &machine->hosts[1];
    machine->pair.shown = machine->own;
    return libretro_link_pair_settle(&machine->pair);
}

static void machine_close(Machine* machine)
{
    if (machine->follower != 0)
    {
        libretro_link_session_finish_console(&machine->session, machine->follower);
    }
    libretro_host_unload_game(&machine->hosts[machine->own]);
    libretro_host_unload_core(&machine->hosts[machine->own]);
    libretro_link_session_destroy(&machine->session);
    for (uint32_t i = 0; i < PLAYERS; i++)
    {
        host_fs_remove_file(machine->cores[i].c_str());
    }
}

// Both players' own states, then the cable: what netplay starts with.
static bool machine_begin(Machine* machine, const std::vector<uint8_t>* solo)
{
    for (uint32_t i = 0; i < PLAYERS; i++)
    {
        if (!libretro_host_unserialize_linked(&machine->hosts[i], solo[i].data(), solo[i].size()))
        {
            return false;
        }
    }
    return libretro_link_pair_start(&machine->pair);
}

static uint64_t ram_hash(Machine* machine)
{
    uint64_t hash = 0;
    check(libretro_link_pair_hash_ram(&machine->pair, &hash), "both consoles show their RAM");
    return hash;
}

static uint32_t ram_word(Machine* machine, uint32_t player, uint32_t index)
{
    const uint8_t* data = nullptr;
    size_t size = 0;
    uint32_t word = 0;
    if (libretro_host_memory(&machine->hosts[player], RETRO_MEMORY_SYSTEM_RAM, &data, &size))
    {
        std::memcpy(&word, data + index * sizeof(word), sizeof(word));
    }
    return word;
}

// Every input on time: the hash after each frame, the reference for the rest.
static bool play_on_time(Machine* machine, const std::vector<uint8_t>* solo, std::vector<uint64_t>* hashes)
{
    hashes->clear();
    if (!machine_begin(machine, solo))
    {
        return false;
    }
    for (uint32_t frame = 0; frame < FRAMES; frame++)
    {
        RollbackInput inputs[PLAYERS] = { input_of(0, frame), input_of(1, frame) };
        if (frame == RESET_FRAME)
        {
            check(ram_word(machine, 0, 0) > 500 && ram_word(machine, 1, 0) > 500, "words went both ways all along");
        }
        if (!libretro_link_pair_run(&machine->pair, inputs))
        {
            return false;
        }
        if (frame == RESET_FRAME)
        {
            check(ram_word(machine, 0, 0) > 500 && ram_word(machine, 1, 0) < 100, "RESET is that player's console only");
        }
        hashes->push_back(ram_hash(machine));
    }
    return true;
}

// What a player pressed reaches the other machine some frames late.
static void hand_over_inputs(uint32_t tick)
{
    for (uint32_t player = 0; player < PLAYERS; player++)
    {
        for (uint32_t frame = tick >= LATE_MAX ? tick - LATE_MAX : 0; frame <= tick && frame < FRAMES; frame++)
        {
            // In order: an input waits for the ones before it.
            uint32_t arrives = 0;
            for (uint32_t before = frame >= LATE_MAX ? frame - LATE_MAX : 0; before <= frame; before++)
            {
                uint32_t at = before + lateness(player, before);
                arrives = at > arrives ? at : arrives;
            }
            if (arrives == tick)
            {
                RollbackInput input = input_of(player, frame);
                libretro_rollback_add_input(&g_machines[1 - player].rollback, player, frame, &input);
            }
        }
    }
}

static void test_late_inputs(const std::vector<uint8_t>* solo, uint64_t reference)
{
    RollbackConfig config;
    config.depth = 8;
    config.hash_every = HASH_EVERY;
    for (uint32_t i = 0; i < MACHINES; i++)
    {
        RollbackGame game = libretro_link_pair_game(&g_machines[i].pair);
        check(machine_begin(&g_machines[i], solo), "late inputs: both states loaded");
        check(libretro_rollback_create_game(&g_machines[i].rollback, &game, &config), "late inputs: the engine takes the pair");
    }
    uint32_t checks = 0;
    for (uint32_t tick = 0; tick < FRAMES + LATE_MAX * 2; tick++)
    {
        hand_over_inputs(tick);
        uint32_t frames[MACHINES] = {};
        uint64_t hashes[MACHINES] = {};
        bool taken[MACHINES] = {};
        for (uint32_t i = 0; i < MACHINES; i++)
        {
            LibretroRollback* rollback = &g_machines[i].rollback;
            if (rollback->frame < FRAMES)
            {
                RollbackInput input = input_of(i, rollback->frame);
                libretro_rollback_add_input(rollback, i, rollback->frame, &input);
                check(libretro_rollback_advance(rollback) == RollbackAdvance::ran, "late inputs: no input is later than the depth");
            }
            taken[i] = libretro_rollback_take_hash(rollback, &frames[i], &hashes[i]);
        }
        // Each takes its check when that frame is confirmed there: compared by frame.
        static uint64_t seen[FRAMES / HASH_EVERY + 1][MACHINES] = {};
        for (uint32_t i = 0; i < MACHINES; i++)
        {
            uint32_t slot = frames[i] / HASH_EVERY;
            if (taken[i] && slot <= FRAMES / HASH_EVERY)
            {
                seen[slot][i] = hashes[i];
                checks += seen[slot][0] != 0 && seen[slot][1] != 0 ? 1u : 0u;
                check(seen[slot][1 - i] == 0 || seen[slot][0] == seen[slot][1], "late inputs: the engine's checks agree");
            }
        }
    }
    check(checks >= FRAMES / HASH_EVERY - 1, "late inputs: the engine checked all along");
    for (uint32_t i = 0; i < MACHINES; i++)
    {
        check(libretro_rollback_correct(&g_machines[i].rollback), "late inputs: brought in line");
        check(ram_hash(&g_machines[i]) == reference, "late inputs: the end of an on-time play");
        check(g_machines[i].rollback.stats.rollbacks > 20, "late inputs: it did go back");
        std::printf("machine %u: %llu rollbacks, %u frames at most\n", i + 1,
                    static_cast<unsigned long long>(g_machines[i].rollback.stats.rollbacks),
                    g_machines[i].rollback.stats.deepest);
        libretro_rollback_destroy(&g_machines[i].rollback);
    }
}

// A state carried to the other machine, as a drift is repaired.
static void test_carried(const std::vector<uint8_t>* solo, const std::vector<uint64_t>& hashes)
{
    Machine* from = &g_machines[0];
    Machine* to = &g_machines[1];
    std::vector<uint8_t> state(libretro_link_pair_state_room(&from->pair), 0);
    size_t size = 0;
    check(machine_begin(from, solo) && machine_begin(to, solo), "carried: both begin");
    for (uint32_t frame = 0; frame < 100; frame++)
    {
        RollbackInput inputs[PLAYERS] = { input_of(0, frame), input_of(1, frame) };
        libretro_link_pair_run(&from->pair, inputs);
        RollbackInput wrong[PLAYERS] = {};
        libretro_link_pair_run(&to->pair, wrong);
    }
    check(ram_hash(from) != ram_hash(to), "carried: they had drifted apart");
    check(libretro_link_pair_save(&from->pair, state.data(), state.size(), &size) && size > 0, "carried: saved");
    check(libretro_link_pair_load(&to->pair, state.data(), size), "carried: loaded in the other machine");
    bool same = true;
    for (uint32_t frame = 100; frame < FRAMES; frame++)
    {
        RollbackInput inputs[PLAYERS] = { input_of(0, frame), input_of(1, frame) };
        same = libretro_link_pair_run(&to->pair, inputs) && ram_hash(to) == hashes[frame] && same;
    }
    check(same, "carried: it goes on the same there");

    // Another machine sent it: nothing in it is taken on trust
    // (each refusal is logged as an error).
    check(!libretro_link_pair_load(&to->pair, state.data(), 4), "a state of 4 bytes is refused");
    check(!libretro_link_pair_load(&to->pair, state.data(), size / 2), "half a state is refused");
    check(!libretro_link_pair_load(&to->pair, state.data(), size - 1), "a state without its last byte is refused");
    std::vector<uint8_t> broken(state);
    std::memset(broken.data(), 0xFF, 8);
    check(!libretro_link_pair_load(&to->pair, broken.data(), size), "sizes out of range are refused");
    size_t written = 0;
    check(!libretro_link_pair_save(&from->pair, broken.data(), 100, &written), "no room for the state: refused");
}

// Everything another device needs: the save memory too, which this core's state hasn't.
static void test_snapshot(const std::vector<uint8_t>* solo, const std::vector<uint64_t>& hashes)
{
    Machine* from = &g_machines[0];
    Machine* to = &g_machines[1];
    check(libretro_link_pair_supported(&from->session, &from->hosts[from->own]), "a core that can be played so");
    check(machine_begin(from, solo) && machine_begin(to, solo), "snapshot: both begin");
    for (uint32_t player = 0; player < PLAYERS; player++)
    {
        const uint8_t* save = nullptr;
        size_t size = 0;
        check(libretro_host_memory(&from->hosts[player], RETRO_MEMORY_SAVE_RAM, &save, &size), "snapshot: a save memory");
        std::memset(const_cast<uint8_t*>(save), static_cast<int>(0x40 + player), size);
    }
    for (uint32_t frame = 0; frame < 100; frame++)
    {
        RollbackInput inputs[PLAYERS] = { input_of(0, frame), input_of(1, frame) };
        libretro_link_pair_run(&from->pair, inputs);
    }
    std::vector<uint8_t> snapshot;
    check(libretro_link_pair_snapshot(&from->pair, &snapshot), "snapshot: taken");
    bool refused = true;
    for (size_t size = 0; size < snapshot.size(); size += 1 + size / 8)
    {
        refused = !libretro_link_pair_load_snapshot(&to->pair, snapshot.data(), size) && refused;
    }
    check(refused, "snapshot: a cut one is refused");
    check(libretro_link_pair_load_snapshot(&to->pair, snapshot.data(), snapshot.size()), "snapshot: loaded in the other machine");
    for (uint32_t player = 0; player < PLAYERS; player++)
    {
        const uint8_t* save = nullptr;
        size_t size = 0;
        check(libretro_host_memory(&to->hosts[player], RETRO_MEMORY_SAVE_RAM, &save, &size) && save[0] == 0x40 + player &&
                  save[size - 1] == 0x40 + player,
              "snapshot: each console's own save");
    }
    bool same = true;
    for (uint32_t frame = 100; frame < FRAMES; frame++)
    {
        RollbackInput inputs[PLAYERS] = { input_of(0, frame), input_of(1, frame) };
        same = libretro_link_pair_run(&to->pair, inputs) && ram_hash(to) == hashes[frame] && same;
    }
    check(same, "snapshot: it goes on the same there");
}

static void test_hidden(const std::vector<uint8_t>* solo)
{
    Machine* machine = &g_machines[1];
    RollbackGame game = libretro_link_pair_game(&machine->pair);
    check(machine_begin(machine, solo), "hidden: begins");
    game.set_played(game.user, true);
    check(machine->hosts[0].hidden && !machine->hosts[1].hidden, "the other player's console is hidden");
    game.set_output(game.user, RollbackOutput::replayed);
    check(machine->hosts[0].hidden && machine->hosts[1].hidden, "a frame run again shows neither");
    game.set_output(game.user, RollbackOutput::replayed_last);
    check(machine->hosts[1].hidden && machine->hosts[1].hidden_picture == LibretroHiddenPicture::drawn &&
              machine->hosts[0].hidden_picture == LibretroHiddenPicture::dropped,
          "the last one run again draws one's own, never the other's");
    game.set_output(game.user, RollbackOutput::shown);
    check(machine->hosts[0].hidden && !machine->hosts[1].hidden, "and after it, one's own again");
    game.set_played(game.user, false);
    check(!machine->hosts[0].hidden && !machine->hosts[1].hidden, "none once it isn't played");
}

// Netplay over: the player's console, the bus's second on machine 1, is its
// first again, and a new follower plays with it.
static void test_numbers_back()
{
    Machine* machine = &g_machines[1];
    check(machine->session.bus_numbers[0] == 1, "numbers: player 2's console was the bus's second");
    const link_bus* before = machine->session.bus;
    libretro_link_session_finish_console(&machine->session, machine->follower);
    machine->follower = 0;
    bool own = true;
    for (uint32_t i = 0; i < LIBRETRO_LINK_CONSOLES; i++)
    {
        own = own && machine->session.bus_numbers[i] == i;
    }
    check(own && machine->session.bus != before, "numbers: alone, every console has its own again, on a new bus");
    bool runs = true;
    for (uint32_t i = 0; i < 10; i++)
    {
        runs = runs && libretro_host_run_frame(&machine->hosts[machine->own]);
    }
    check(runs, "numbers: its game goes on alone");
    check(machine_link(machine), "numbers: and a new follower links with it");
    uint32_t words = ram_word(machine, machine->own, 0);
    for (uint32_t i = 0; i < 30; i++)
    {
        runs = runs && libretro_host_run_frame(&machine->hosts[machine->own]);
    }
    check(runs && ram_word(machine, machine->own, 0) != words, "numbers: words go through the new cable");
}

int main(int argc, char** argv)
{
    if (argc < 4)
    {
        std::printf("FAIL usage: host_libretro_link_pair_test <core> <where to put its copies> <the hash it ends with>\n");
        return 1;
    }
    host_log_set_min_level(LogLevel::warning);

    // Each player plays alone first, a different time.
    bool ready = true;
    std::vector<uint8_t> solo[PLAYERS];
    for (uint32_t i = 0; i < MACHINES; i++)
    {
        Machine* machine = &g_machines[i];
        ready = ready && machine_open(machine, i, argv[1], argv[2]);
        for (uint32_t frame = 0; ready && frame < 40 + i * 13; frame++)
        {
            ready = libretro_host_run_frame(&machine->hosts[i]);
        }
        ready = ready && libretro_host_serialize(&machine->hosts[i], &solo[i]);
    }
    for (uint32_t i = 0; i < MACHINES; i++)
    {
        ready = ready && machine_link(&g_machines[i]);
    }
    check(ready, "two machines with two linked consoles each");
    if (ready)
    {
        std::vector<uint64_t> hashes[MACHINES];
        check(play_on_time(&g_machines[0], solo, &hashes[0]) && play_on_time(&g_machines[1], solo, &hashes[1]),
              "both play every frame");
        check(hashes[0] == hashes[1], "both machines alike, whichever console leads");
        char ended[32] = {};
        std::snprintf(ended, sizeof(ended), "%016llx", static_cast<unsigned long long>(hashes[0].empty() ? 0 : hashes[0].back()));
        std::printf("ended with %s\n", ended);
        check(std::strcmp(ended, argv[3]) == 0, "the end is the one every processor gets");
        if (!hashes[0].empty())
        {
            test_late_inputs(solo, hashes[0].back());
            test_carried(solo, hashes[0]);
            test_snapshot(solo, hashes[0]);
        }
        test_hidden(solo);
        test_numbers_back();
    }
    for (uint32_t i = 0; i < MACHINES; i++)
    {
        machine_close(&g_machines[i]);
    }
    return test_result("link pair");
}
