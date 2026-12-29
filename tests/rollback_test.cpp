// Checks libretro_rollback.h with the test core (its state and its RAM mix both
// ports' buttons every frame, so any input applied to the wrong frame
// changes them):
//   - a reference run with every input on time, then the same inputs with the
//     second player's 0..6 frames late (guessed meanwhile, replayed when they
//     differ): byte for byte the same end, the checks' hashes too; a silent
//     player stalls it; gaps refused, repeats ignored;
//   - two machines (two copies of the core) over a network that delays, loses
//     and shuffles packets: a snapshot starts the second one, both end the
//     same with other depths and delays each, RESET, delay mode, a switch to
//     it while playing, a longer delay while playing;
//   - a desync is seen, and a restart from a snapshot repairs it;
//   - a player who leaves is not waited for any more;
//   - snapshots cut or with wrong sizes are refused;
//   - time sync: the faster clock waits and stops stalling.
//
// Usage: host_libretro_rollback_test <test core> <where to put its second copy>
// Exit code 0 = all checks passed. Each failure is printed.

#include <cstdio>
#include <cstring>
#include <vector>

#include "host_fs.h"
#include "host_log.h"
#include "libretro_host.h"
#include "libretro_rollback.h"
#include "test_check.h"

constexpr uint32_t FRAMES = 300;

// A player's buttons over time: held for a few frames, then something else
// (like hands on a pad), from a small fixed generator.
static uint16_t buttons_at(uint32_t player, uint32_t frame)
{
    uint32_t span = frame / (3 + player * 2);
    uint32_t x = span * 2654435761u + player * 40503u;
    x ^= x >> 13;
    return static_cast<uint16_t>(x & 0x0FFFu);
}

// How late player 1's input for `frame` arrives (frames), 0..6.
static uint32_t lateness(uint32_t frame)
{
    uint32_t x = frame * 2246822519u;
    x ^= x >> 15;
    return x % 7;
}

static RollbackInput input_of(uint32_t player, uint32_t frame)
{
    RollbackInput input;
    input.buttons = buttons_at(player, frame);
    return input;
}

static uint64_t ram_hash(LibretroHost* host)
{
    const uint8_t* data = nullptr;
    size_t size = 0;
    check(libretro_host_memory(host, RETRO_MEMORY_SYSTEM_RAM, &data, &size), "the core shows its RAM");
    return libretro_rollback_hash(data, size);
}

// ---------------------------------------------------------------------------
// One machine: late inputs against a run with every input on time
// ---------------------------------------------------------------------------

static void test_late_inputs(LibretroHost* host, bool hash_state)
{
    std::vector<uint8_t> start;
    check(libretro_host_serialize(host, &start), "start state");

    // The reference, with the hash of every frame's start.
    std::vector<uint64_t> reference_hash(FRAMES + 1, 0);
    std::vector<uint8_t> state;
    for (uint32_t frame = 0; frame < FRAMES; frame++)
    {
        libretro_host_serialize(host, &state);
        reference_hash[frame] = hash_state ? libretro_rollback_hash(state.data(), state.size()) : ram_hash(host);
        LibretroInputState input;
        input.joypad_buttons[0] = buttons_at(0, frame);
        input.joypad_buttons[1] = buttons_at(1, frame);
        libretro_host_set_input(host, &input);
        libretro_host_run_frame(host);
    }
    std::vector<uint8_t> reference;
    check(libretro_host_serialize(host, &reference), "reference end state");

    check(libretro_host_unserialize(host, start.data(), start.size()), "back to the start");
    LibretroRollback* rollback = new LibretroRollback{};
    RollbackConfig config;
    config.hash_every = 20;
    config.hash_state = hash_state;
    check(libretro_rollback_create(rollback, host, &config), "rollback created");

    RollbackInput first = input_of(1, 0);
    check(!libretro_rollback_add_input(rollback, 1, 1, &first), "a gap is refused");
    check(!libretro_rollback_add_input(rollback, 2, 0, &first), "no third player");

    uint32_t delivered = 0;   // player 1's inputs handed over so far (frames 0..delivered-1)
    uint32_t hashes_checked = 0;
    bool hash_ok = true;
    for (uint32_t tick = 0; rollback->frame < FRAMES && tick < FRAMES * 4; tick++)
    {
        // Player 1's inputs whose time has come (in order: a late one holds
        // back the ones after it).
        while (delivered < FRAMES && delivered + lateness(delivered) <= rollback->frame)
        {
            RollbackInput input = input_of(1, delivered);
            check(libretro_rollback_add_input(rollback, 1, delivered, &input), "player 1's input taken");
            delivered++;
        }
        if (delivered > 0)
        {
            RollbackInput again;   // not even the same buttons: what is confirmed stays
            check(libretro_rollback_add_input(rollback, 1, delivered - 1, &again), "a repeat is ignored");
        }
        RollbackInput local = input_of(0, rollback->frame);
        libretro_rollback_add_input(rollback, 0, rollback->frame, &local);
        libretro_rollback_advance(rollback);
        uint32_t frame = 0;
        uint64_t hash = 0;
        if (libretro_rollback_take_hash(rollback, &frame, &hash))
        {
            hash_ok = hash_ok && frame == hashes_checked * config.hash_every && hash == reference_hash[frame];
            hashes_checked++;
        }
    }
    check(rollback->frame == FRAMES, "every frame ran");
    while (delivered < FRAMES)
    {
        RollbackInput input = input_of(1, delivered);
        libretro_rollback_add_input(rollback, 1, delivered, &input);
        delivered++;
    }
    check(libretro_rollback_correct(rollback), "the last late inputs replayed");
    std::vector<uint8_t> result;
    check(libretro_host_serialize(host, &result), "rollback end state");
    check(result == reference, "rollback ends exactly where on-time inputs do");
    check(rollback->stats.rollbacks > 0 && rollback->stats.deepest > 0 && rollback->stats.deepest <= 8,
          "it did go back (and never past its depth)");
    check(hashes_checked == FRAMES / config.hash_every && hash_ok, "every check matches the reference, in order");
    std::printf("rollbacks %llu, frames replayed %llu, deepest %u\n",
                static_cast<unsigned long long>(rollback->stats.rollbacks),
                static_cast<unsigned long long>(rollback->stats.frames_replayed), rollback->stats.deepest);

    // A player that stops sending: `depth` frames on a guess, then a stall.
    uint32_t stalled_at = rollback->frame;
    uint64_t stalls = rollback->stats.stalls;
    for (uint32_t i = 0; i < 20; i++)
    {
        RollbackInput local = input_of(0, rollback->frame);
        libretro_rollback_add_input(rollback, 0, rollback->frame, &local);
        libretro_rollback_advance(rollback);
    }
    check(rollback->frame == stalled_at + 8 && !libretro_rollback_can_advance(rollback),
          "a silent player stalls it after depth frames");
    check(rollback->stats.stalls == stalls + 12, "the refused advances counted");
    RollbackInput late = input_of(1, delivered);
    check(libretro_rollback_add_input(rollback, 1, delivered, &late) && libretro_rollback_can_advance(rollback),
          "its input arrives: it goes on");

    libretro_rollback_destroy(rollback);
    delete rollback;
}

// ---------------------------------------------------------------------------
// Two machines
// ---------------------------------------------------------------------------

constexpr uint32_t PACKET_INPUTS = 64;
constexpr uint32_t MAX_HASHES = 32;

struct Packet
{
    uint32_t      arrives = 0;   // the tick
    uint32_t      frame = 0;
    int32_t       advantage = 0;
    uint32_t      ack = 0;       // the next input of the receiver's the sender waits for
    uint32_t      first = 0;
    uint32_t      count = 0;
    RollbackInput inputs[PACKET_INPUTS];
};

struct Machine
{
    LibretroHost      host;
    LibretroRollback  rollback;
    RollbackSync      sync;
    uint32_t          player = 0;
    uint32_t          delay = 1;
    uint32_t          acked = 0;       // of its own inputs, what the other has
    uint32_t          reset_at = UINT32_MAX;
    uint32_t          waits = 0;       // frames let go by for the time sync
    std::vector<Packet> inbox;
    uint32_t          hash_count = 0;
    uint32_t          hash_frames[MAX_HASHES] = {};
    uint64_t          hashes[MAX_HASHES] = {};
};

struct Network
{
    uint32_t random = 12345;
    uint32_t latency = 3;    // ticks
    uint32_t jitter = 3;     // up to this many more: packets overtake each other
    uint32_t loss = 10;      // percent
};

static uint32_t next_random(Network* network)
{
    network->random = network->random * 1664525u + 1013904223u;
    return network->random >> 8;
}

static void send_packet(Machine* from, Machine* to, Network* network, uint32_t tick)
{
    if (next_random(network) % 100 < network->loss)
    {
        return;
    }
    Packet packet;
    packet.arrives = tick + network->latency + (network->jitter > 0 ? next_random(network) % (network->jitter + 1) : 0);
    packet.frame = from->rollback.frame;
    packet.advantage = from->sync.local_advantage;
    packet.ack = from->rollback.confirmed_until[to->player];
    packet.first = from->acked;
    while (packet.count < PACKET_INPUTS && libretro_rollback_input(&from->rollback, from->player,
                                                                   packet.first + packet.count, &packet.inputs[packet.count]))
    {
        packet.count++;
    }
    to->inbox.push_back(packet);
}

static void receive_packets(Machine* machine, uint32_t other_player, uint32_t tick)
{
    for (size_t i = 0; i < machine->inbox.size();)
    {
        if (machine->inbox[i].arrives > tick)
        {
            i++;
            continue;
        }
        const Packet* packet = &machine->inbox[i];
        for (uint32_t k = 0; k < packet->count; k++)
        {
            libretro_rollback_add_input(&machine->rollback, other_player, packet->first + k, &packet->inputs[k]);
        }
        if (packet->ack > machine->acked)
        {
            machine->acked = packet->ack;
        }
        libretro_rollback_sync_heard(&machine->sync, machine->rollback.frame, packet->frame, packet->advantage);
        machine->inbox.erase(machine->inbox.begin() + static_cast<std::ptrdiff_t>(i));
    }
}

// One turn of a machine's loop, as a frontend does it: what arrived, its own
// pad, one frame, what it has to say.
static void machine_tick(Machine* machine, Machine* other, Network* network, uint32_t tick, uint32_t until, bool sync)
{
    receive_packets(machine, other->player, tick);
    if (machine->rollback.frame < until)
    {
        // Buttons by the tick, not the frame: a pad doesn't know about frames.
        RollbackInput input = input_of(machine->player, tick);
        if (machine->rollback.frame >= machine->reset_at)
        {
            input.events = ROLLBACK_EVENT_RESET;
            if (libretro_rollback_add_local_input(&machine->rollback, machine->player, &input, machine->delay))
            {
                machine->reset_at = UINT32_MAX;
            }
        }
        else
        {
            libretro_rollback_add_local_input(&machine->rollback, machine->player, &input, machine->delay);
        }
        if (sync && libretro_rollback_sync_wait(&machine->sync))
        {
            machine->waits++;
        }
        else
        {
            libretro_rollback_advance(&machine->rollback);
        }
    }
    uint32_t frame = 0;
    uint64_t hash = 0;
    if (libretro_rollback_take_hash(&machine->rollback, &frame, &hash) && machine->hash_count < MAX_HASHES)
    {
        machine->hash_frames[machine->hash_count] = frame;
        machine->hashes[machine->hash_count] = hash;
        machine->hash_count++;
    }
    send_packet(machine, other, network, tick);
}

// Both back to nothing received, for another game.
static void machines_reset(Machine* a, Machine* b)
{
    Machine* machines[2] = { a, b };
    for (uint32_t i = 0; i < 2; i++)
    {
        machines[i]->sync = RollbackSync{};
        machines[i]->player = i;
        machines[i]->acked = 0;
        machines[i]->reset_at = UINT32_MAX;
        machines[i]->waits = 0;
        machines[i]->inbox.clear();
        machines[i]->hash_count = 0;
    }
}

// The second machine starts where the first one is.
static void send_game(Machine* from, Machine* to)
{
    std::vector<uint8_t> snapshot;
    check(libretro_rollback_snapshot(&from->host, &snapshot), "snapshot taken");
    check(libretro_rollback_load_snapshot(&to->host, snapshot.data(), snapshot.size()), "snapshot loaded");
}

// Runs until both have shown `frames` frames, then brings both in line with
// every input. False if one never got there.
static bool play(Machine* a, Machine* b, Network* network, uint32_t frames, uint32_t* ticks)
{
    uint32_t tick = *ticks;
    uint32_t end = tick + frames * 20;
    while ((a->rollback.frame < frames || b->rollback.frame < frames) && tick < end)
    {
        machine_tick(a, b, network, tick, frames, false);
        machine_tick(b, a, network, tick, frames, false);
        tick++;
    }
    bool arrived = a->rollback.frame == frames && b->rollback.frame == frames;
    for (uint32_t i = 0; i < 100; i++)   // what is still on the way
    {
        machine_tick(a, b, network, tick, 0, false);
        machine_tick(b, a, network, tick, 0, false);
        tick++;
    }
    *ticks = tick;
    return arrived && libretro_rollback_correct(&a->rollback) && libretro_rollback_correct(&b->rollback);
}

static bool same_state(Machine* a, Machine* b)
{
    std::vector<uint8_t> state_a;
    std::vector<uint8_t> state_b;
    return libretro_host_serialize(&a->host, &state_a) && libretro_host_serialize(&b->host, &state_b) && state_a == state_b;
}

// How many checks both took, or 0 if one differs.
static uint32_t same_hashes(const Machine* a, const Machine* b)
{
    uint32_t count = a->hash_count < b->hash_count ? a->hash_count : b->hash_count;
    for (uint32_t i = 0; i < count; i++)
    {
        if (a->hash_frames[i] != b->hash_frames[i] || a->hashes[i] != b->hashes[i])
        {
            return 0;
        }
    }
    return count;
}

static void create_both(Machine* a, Machine* b, uint32_t depth_a, uint32_t depth_b)
{
    machines_reset(a, b);
    RollbackConfig config;
    config.hash_every = 30;
    config.depth = depth_a;
    check(libretro_rollback_create(&a->rollback, &a->host, &config), "first machine created");
    config.depth = depth_b;
    check(libretro_rollback_create(&b->rollback, &b->host, &config), "second machine created");
}

static void destroy_both(Machine* a, Machine* b)
{
    libretro_rollback_destroy(&a->rollback);
    libretro_rollback_destroy(&b->rollback);
}

static void test_two_machines(Machine* a, Machine* b)
{
    // The first one has played on alone before the second joins.
    for (uint32_t i = 0; i < 50; i++)
    {
        libretro_host_run_frame(&a->host);
    }
    send_game(a, b);
    check(same_state(a, b), "the second starts where the first is");

    Network network;
    uint32_t ticks = 0;
    create_both(a, b, 8, 5);
    a->delay = 1;
    b->delay = 2;
    a->reset_at = 40;
    check(play(a, b, &network, FRAMES, &ticks), "both played every frame");
    check(same_state(a, b), "rollback: both end the same");
    check(same_hashes(a, b) == FRAMES / 30, "rollback: every check the same");
    check(a->rollback.stats.rollbacks > 0 && b->rollback.stats.rollbacks > 0, "rollback: both went back");
    check(a->rollback.stats.deepest <= 8 && b->rollback.stats.deepest <= 5, "rollback: each within its depth");
    std::printf("two machines: %llu and %llu rollbacks, %llu and %llu stalls\n",
                static_cast<unsigned long long>(a->rollback.stats.rollbacks),
                static_cast<unsigned long long>(b->rollback.stats.rollbacks),
                static_cast<unsigned long long>(a->rollback.stats.stalls),
                static_cast<unsigned long long>(b->rollback.stats.stalls));
    destroy_both(a, b);

    // RESET is in its own frame only, and the core gets it there: the machine
    // that had none ends somewhere else.
    send_game(a, b);
    create_both(a, b, 8, 8);
    RollbackInput pressed;
    pressed.events = ROLLBACK_EVENT_RESET;
    check(libretro_rollback_add_local_input(&a->rollback, 0, &pressed, 3), "a reset three frames ahead");
    pressed.events = 0;
    check(libretro_rollback_add_local_input(&b->rollback, 0, &pressed, 3), "the same without it");
    RollbackInput read;
    check(libretro_rollback_input(&a->rollback, 0, 2, &read) && read.events == 0 &&
              libretro_rollback_input(&a->rollback, 0, 3, &read) && read.events == ROLLBACK_EVENT_RESET,
          "the reset is in its frame only");
    check(!libretro_rollback_input(&a->rollback, 0, 4, &read), "no input past the last one");
    for (uint32_t i = 0; i < 4; i++)
    {
        check(same_state(a, b), "the same until the reset");
        check(libretro_rollback_advance(&a->rollback) && libretro_rollback_advance(&b->rollback), "a frame each");
    }
    check(!same_state(a, b), "the core was reset");
    destroy_both(a, b);
}

static void test_delay_mode(Machine* a, Machine* b)
{
    Network network;
    uint32_t ticks = 1000;
    send_game(a, b);
    create_both(a, b, 0, 0);
    a->delay = 7;
    b->delay = 7;
    check(play(a, b, &network, FRAMES, &ticks) && same_state(a, b), "delay mode: both end the same");
    check(same_hashes(a, b) == FRAMES / 30, "delay mode: every check the same");
    check(a->rollback.stats.rollbacks == 0 && b->rollback.stats.rollbacks == 0, "delay mode: nothing guessed");
    check(!libretro_rollback_set_depth(&a->rollback, 1), "delay mode has no room for states");
    destroy_both(a, b);

    // Rollback, then delay mode while playing; the second machine switches
    // later, when the news arrives.
    send_game(a, b);
    create_both(a, b, 8, 8);
    a->delay = 1;
    b->delay = 1;
    check(play(a, b, &network, 100, &ticks), "switch: rollback first");
    uint64_t rollbacks = a->rollback.stats.rollbacks;
    check(rollbacks > 0, "switch: it did go back");
    check(libretro_rollback_set_depth(&a->rollback, 0), "switch: the first one");
    a->delay = 8;
    check(play(a, b, &network, 110, &ticks), "switch: one of each");
    check(libretro_rollback_set_depth(&b->rollback, 0), "switch: the second one");
    b->delay = 8;
    check(play(a, b, &network, FRAMES, &ticks) && same_state(a, b), "switch: both end the same");
    check(same_hashes(a, b) == FRAMES / 30, "switch: every check the same");
    check(!libretro_rollback_set_depth(&a->rollback, 9), "no deeper than at create");
    destroy_both(a, b);
}

static void test_desync(Machine* a, Machine* b)
{
    Network network;
    uint32_t ticks = 2000;
    send_game(a, b);
    create_both(a, b, 8, 8);
    a->delay = 1;
    b->delay = 1;
    check(play(a, b, &network, 70, &ticks) && same_hashes(a, b) == 3, "desync: fine until frame 70");
    libretro_host_reset(&b->host);   // something no input says
    check(play(a, b, &network, 130, &ticks) && !same_state(a, b), "desync: they part");
    check(a->hash_count == b->hash_count && same_hashes(a, b) == 0, "desync: the checks say so");

    send_game(a, b);
    machines_reset(a, b);
    libretro_rollback_restart(&a->rollback);
    libretro_rollback_restart(&b->rollback);
    check(play(a, b, &network, FRAMES, &ticks) && same_state(a, b), "desync: a restart repairs it");
    check(same_hashes(a, b) == FRAMES / 30, "desync: every check the same again");
    destroy_both(a, b);
}

static void test_drop(Machine* a, Machine* b)
{
    Network network;
    uint32_t ticks = 3000;
    send_game(a, b);
    create_both(a, b, 8, 8);
    a->delay = 1;
    b->delay = 1;
    check(play(a, b, &network, 60, &ticks), "drop: two players");
    // The second one goes silent, holding something.
    RollbackInput held;
    held.buttons = 0x0F0F;
    check(libretro_rollback_add_input(&a->rollback, 1, a->rollback.confirmed_until[1], &held), "drop: its last input");
    for (uint32_t i = 0; i < 30; i++)
    {
        RollbackInput input = input_of(0, i);
        libretro_rollback_add_local_input(&a->rollback, 0, &input, 0);
        libretro_rollback_advance(&a->rollback);
    }
    check(!libretro_rollback_can_advance(&a->rollback), "drop: it stalls");
    uint32_t from = a->rollback.confirmed_until[1];
    check(!libretro_rollback_drop_player(&a->rollback, 1, from - 1), "drop: not before what it has");
    uint64_t rollbacks = a->rollback.stats.rollbacks;
    check(libretro_rollback_drop_player(&a->rollback, 1, from) && libretro_rollback_can_advance(&a->rollback),
          "drop: nobody waits any more");
    check(libretro_rollback_correct(&a->rollback) && a->rollback.stats.rollbacks == rollbacks + 1,
          "drop: the guesses since are replayed with nothing pressed");
    uint32_t before = a->rollback.frame;
    for (uint32_t i = 0; i < 50; i++)
    {
        RollbackInput input = input_of(0, i);
        libretro_rollback_add_local_input(&a->rollback, 0, &input, 0);
        check(libretro_rollback_advance(&a->rollback), "drop: it plays on alone");
    }
    check(a->rollback.frame == before + 50, "drop: every frame");
    check(libretro_rollback_add_input(&a->rollback, 1, from, &held) && a->rollback.confirmed_until[1] == from,
          "drop: a late packet of theirs changes nothing");
    destroy_both(a, b);
}

static void test_snapshots(Machine* a, Machine* b)
{
    std::vector<uint8_t> snapshot;
    check(libretro_rollback_support(&a->host) == RollbackSupport::rollback, "the test core can");
    check(libretro_rollback_snapshot(&a->host, &snapshot), "snapshot taken again");
    for (size_t size = 0; size < snapshot.size(); size++)
    {
        check(!libretro_rollback_load_snapshot(&b->host, snapshot.data(), size), "a cut snapshot is refused");
    }
    for (size_t part = 0; part < 3; part++)
    {
        std::vector<uint8_t> wrong = snapshot;
        wrong[part * 4 + 3] = 0xFF;
        check(!libretro_rollback_load_snapshot(&b->host, wrong.data(), wrong.size()), "a wrong size is refused");
    }
    std::vector<uint8_t> longer = snapshot;
    longer.push_back(0);
    check(!libretro_rollback_load_snapshot(&b->host, longer.data(), longer.size()), "extra bytes are refused");
    check(libretro_rollback_load_snapshot(&b->host, snapshot.data(), snapshot.size()), "the whole one is taken");

    LibretroRollback rollback;
    RollbackConfig config;
    config.players = 5;
    check(!libretro_rollback_create(&rollback, &a->host, &config), "five players refused");
    config.players = 2;
    config.depth = ROLLBACK_MAX_DEPTH + 1;
    check(!libretro_rollback_create(&rollback, &a->host, &config), "too deep refused");
    config.depth = 8;
    config.hash_every = 8;
    check(!libretro_rollback_create(&rollback, &a->host, &config), "checks too close refused");
}

// The first machine's clock is faster: it gets an extra turn every 25.
// Counts the stalls of the second half, when the sync had time to settle.
static uint64_t stalls_with_a_faster_clock(Machine* a, Machine* b, bool sync, uint32_t ticks)
{
    Network network;
    network.loss = 0;
    send_game(a, b);
    create_both(a, b, 8, 8);
    a->delay = 1;
    b->delay = 1;
    uint64_t stalls = 0;
    for (uint32_t i = 0; i < 2000; i++)
    {
        if (i == 1000)
        {
            stalls = a->rollback.stats.stalls;
        }
        machine_tick(a, b, &network, ticks + i, UINT32_MAX, sync);
        if (i % 25 == 0)
        {
            machine_tick(a, b, &network, ticks + i, UINT32_MAX, sync);
        }
        machine_tick(b, a, &network, ticks + i, UINT32_MAX, sync);
    }
    stalls = a->rollback.stats.stalls - stalls;
    check(b->waits < 10, "time sync: the slower clock hardly waits");
    destroy_both(a, b);
    return stalls;
}

static void test_time_sync(Machine* a, Machine* b)
{
    uint64_t without = stalls_with_a_faster_clock(a, b, false, 10000);
    uint64_t with = stalls_with_a_faster_clock(a, b, true, 20000);
    std::printf("faster clock: %llu stalls without the sync, %llu with it (%u frames let go by)\n",
                static_cast<unsigned long long>(without), static_cast<unsigned long long>(with), a->waits);
    check(without > 30 && with == 0, "time sync: the faster clock waits instead of stalling");

    RollbackSync sync;
    libretro_rollback_sync_heard(&sync, 0, UINT32_MAX, INT32_MIN);
    libretro_rollback_sync_heard(&sync, UINT32_MAX, 0, INT32_MAX);
    check(sync.local_advantage == 64 && sync.ahead_256 > -64 * 256 && sync.ahead_256 < 64 * 256, "time sync: wild numbers are cut");
}

int main(int argc, char** argv)
{
    if (argc < 3)
    {
        std::printf("FAIL usage: host_libretro_rollback_test <test core> <where to put its second copy>\n");
        return 1;
    }
    host_log_set_min_level(LogLevel::warning);

    // Two instances need two files: a core is one global instance per library.
    uint8_t* core = nullptr;
    size_t core_size = 0;
    check(host_fs_read_file(argv[1], &core, &core_size) && host_fs_write_file(argv[2], core, core_size), "second copy written");
    delete[] core;

    Machine* a = new Machine{};
    Machine* b = new Machine{};
    LibretroHostConfig config;
    check(libretro_host_load_core(&a->host, argv[1], &config) && libretro_host_load_game(&a->host, nullptr), "test core loaded");
    check(libretro_host_load_core(&b->host, argv[2], &config) && libretro_host_load_game(&b->host, nullptr), "its copy loaded");
    if (g_test_failures == 0)
    {
        test_late_inputs(&a->host, false);
        test_late_inputs(&a->host, true);
        test_two_machines(a, b);
        test_delay_mode(a, b);
        test_desync(a, b);
        test_drop(a, b);
        test_snapshots(a, b);
        test_time_sync(a, b);
    }
    libretro_host_unload_game(&a->host);
    libretro_host_unload_core(&a->host);
    libretro_host_unload_game(&b->host);
    libretro_host_unload_core(&b->host);
    delete a;
    delete b;
    return test_result("rollback");
}
