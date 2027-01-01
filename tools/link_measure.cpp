// Development tool: can a core's two linked consoles roll back? Runs two
// consoles of one core as rollback netplay does (libretro_link_pair.h), headless,
// and tells whether they are exact and what they cost:
//   - each console runs alone first, with no cable, and is saved there: the
//     states the two players would send each other;
//   - "again": the two loaded, linked and played twice give the same;
//   - "other side": so does a second pair where the other console leads, as on
//     the guest's device;
//   - "back 1-8": going back 1 to 8 frames and playing them again, over and
//     over in the middle of transfers, gives the same as never going back;
//   - "carried": a state of the linked pair loaded into the second pair goes on
//     the same there (what repairs a drift);
//   - the time of a frame, a save, a load and the worst rollback (a load and 8
//     frames with a save each).
// What is compared is both consoles' RAM after every frame, or their whole
// state with --state.
//
// Usage: libretro_link_measure <core> <content> [content of player 2]
//          [--frames N] [--solo N] [--reset N] [--state] [--where N] [--set KEY=VALUE]...
//   --where N: the bytes of the state that differ after N frames played twice.
//   --solo N: frames each console runs before the cable goes in.
//   --reset N: player 2 presses RESET at frame N.
// The pads are made up (the same every time): START is held by one player,
// then by the other, which is what tests/roms/*_link_mix need. The second pair's
// clock is 58 days and nine time zones away, as another device's may be. The
// hash at the end is for comparing with another processor's.
// Exit code 0 = all of it exact, 1 = something wasn't, 2 = it couldn't run.

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "host_fs.h"
#include "host_log.h"
#include "libretro_host.h"
#include "libretro_link_pair.h"
#include "libretro_link_session.h"

constexpr uint32_t PLAYERS = LIBRETRO_LINK_PAIR_CONSOLES;
constexpr uint32_t BACK_MAX = 8;
constexpr uint32_t BACK_EVERY = 5;        // frames between two rollbacks
constexpr uint32_t CARRY_EVERY = 100;     // frames between two states carried over
constexpr uint32_t START_FOR = 90;        // frames a player holds START
constexpr uint32_t OPTIONS_MAX = 16;
constexpr uint32_t RAM_SHOWN = 12;
constexpr uint32_t WHERE_SHOWN = 24;
constexpr uint32_t PAD_FROM = 200;        // no buttons before: a boot ROM may wait for them
constexpr int64_t  CLOCK_AHEAD = 5000000; // seconds the second device's clock is ahead
constexpr int32_t  ZONE_AHEAD = 9 * 3600; // and its time zone, in seconds

struct Options
{
    const char* core = nullptr;
    const char* contents[PLAYERS] = {};
    uint32_t frames = 1200;
    uint32_t solo = 300;
    uint32_t reset = UINT32_MAX;          // the frame of player 2's RESET
    bool where = false;                   // tell the differing bytes after
    uint32_t where_frames = 0;            // this many frames
    bool state = false;                   // compare the whole state, not the RAM
    LibretroOptionValue set[OPTIONS_MAX] = {};
    uint32_t set_count = 0;
};

// One device: the two consoles, the leader being the one it plays.
struct Machine
{
    const Options* options = nullptr;
    uint32_t own = 0;                     // its player: the leader
    LibretroLinkSession session;
    LibretroHost hosts[PLAYERS];          // by player
    std::string cores[PLAYERS];           // each one's copy of the core file
    uint32_t follower = 0;                // the other player's console on the session
    bool follower_loaded = false;
    LibretroLinkPair pair;
    std::vector<uint8_t> buffer;          // a state only to hash
};

static std::vector<std::string> g_copies;   // to delete at the end

static double ms_since(std::chrono::steady_clock::time_point start)
{
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
}

// A player's pad: held for a few frames, then something else. START takes
// turns between the two; no SELECT (with the others it resets some games).
static RollbackInput pad_at(uint32_t player, uint32_t frame)
{
    uint32_t span = frame / (3 + player * 2);
    uint32_t x = span * 2654435761u + player * 40503u;
    x ^= x >> 13;
    uint32_t buttons = x & 0x0FFFu;
    buttons &= ~((1u << RETRO_DEVICE_ID_JOYPAD_START) | (1u << RETRO_DEVICE_ID_JOYPAD_SELECT));
    if ((frame / START_FOR) % PLAYERS == player)
    {
        buttons |= 1u << RETRO_DEVICE_ID_JOYPAD_START;
    }
    RollbackInput input;
    input.buttons = static_cast<uint16_t>(buttons);
    return input;
}

static bool load_console(Machine* machine, uint32_t player)
{
    LibretroHostConfig config = {};
    config.saved_options = machine->options->set;
    config.saved_option_count = machine->options->set_count;
    return libretro_host_load_core(&machine->hosts[player], machine->cores[player].c_str(), &config) &&
           libretro_host_load_game(&machine->hosts[player], machine->options->contents[player]);
}

static void follower_run(void* user)
{
    Machine* machine = static_cast<Machine*>(user);
    uint32_t player = 1 - machine->own;
    LibretroHost* host = &machine->hosts[player];
    machine->follower_loaded = load_console(machine, player);
    if (machine->follower_loaded)
    {
        libretro_link_session_join(&machine->session, machine->follower);
        libretro_link_pair_follow(host);
        libretro_host_unload_game(host);
    }
    libretro_link_session_leave(&machine->session, machine->follower);
    libretro_host_unload_core(host);
}

static bool copy_core(const char* core, std::string* copy)
{
    *copy = std::string(core) + ".measure-copy" + std::to_string(g_copies.size() + 1);
    g_copies.push_back(*copy);
    return host_fs_copy(core, copy->c_str());
}

// Its leader's game, alone (no follower yet).
static bool machine_open(Machine* machine, const Options* options, uint32_t own)
{
    machine->options = options;
    machine->own = own;
    if (!libretro_link_session_create(&machine->session))
    {
        return false;
    }
    for (uint32_t i = 0; i < PLAYERS; i++)
    {
        if (!copy_core(options->core, &machine->cores[i]))
        {
            std::printf("FAIL could not copy %s\n", options->core);
            return false;
        }
    }
    machine->hosts[own].link = &machine->session;
    machine->hosts[own].link_console = 0;
    for (uint32_t i = 0; i < PLAYERS; i++)
    {
        machine->hosts[i].calendar_ahead = own == 0 ? 0 : CLOCK_AHEAD;
    }
    if (!load_console(machine, own))
    {
        std::printf("FAIL could not load %s with %s\n", options->core, options->contents[own]);
        return false;
    }
    machine->hosts[own].calendar_offset += own == 0 ? 0 : ZONE_AHEAD;
    return true;
}

// The other console, linked.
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
    if (!libretro_link_pair_settle(&machine->pair))
    {
        std::printf("FAIL the second console didn't join\n");
        return false;
    }
    machine->buffer.assign(libretro_link_pair_state_room(&machine->pair), 0);
    return !machine->buffer.empty();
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
}

// Both players' states from before the cable, then the cable.
static bool machine_begin(Machine* machine, const std::vector<uint8_t>* solo)
{
    for (uint32_t i = 0; i < PLAYERS; i++)
    {
        if (!libretro_host_unserialize_linked(&machine->hosts[i], solo[i].data(), solo[i].size()))
        {
            std::printf("FAIL player %u's state didn't load\n", i + 1);
            return false;
        }
    }
    if (!libretro_link_pair_start(&machine->pair))
    {
        return false;
    }
    // Played by the engine from its first frame: the clocks are held.
    RollbackGame game = libretro_link_pair_game(&machine->pair);
    game.set_played(game.user, true);
    return true;
}

static bool run_at(Machine* machine, uint32_t frame)
{
    RollbackInput inputs[PLAYERS] = {pad_at(0, frame), pad_at(1, frame)};
    if (frame == machine->options->reset)
    {
        inputs[1].events = ROLLBACK_EVENT_RESET;
    }
    return libretro_link_pair_run(&machine->pair, inputs);
}

static uint64_t hash_of(Machine* machine)
{
    uint64_t hash = 0;
    if (!machine->options->state && libretro_link_pair_hash_ram(&machine->pair, &hash))
    {
        return hash;
    }
    size_t size = 0;
    std::memset(machine->buffer.data(), 0, machine->buffer.size());
    libretro_link_pair_save(&machine->pair, machine->buffer.data(), machine->buffer.size(), &size);
    return libretro_rollback_hash(machine->buffer.data(), size);
}

// The first bytes of each console's RAM: the test contents count the words
// they exchanged there.
static void print_ram(Machine* machine)
{
    for (uint32_t player = 0; player < PLAYERS; player++)
    {
        const uint8_t* ram = nullptr;
        size_t size = 0;
        if (!libretro_host_memory(&machine->hosts[player], RETRO_MEMORY_SYSTEM_RAM, &ram, &size) || size < RAM_SHOWN)
        {
            continue;
        }
        std::printf("  player %u's RAM (%zu KB)", player + 1, size / 1024);
        for (uint32_t i = 0; i < RAM_SHOWN; i++)
        {
            std::printf(" %02X", ram[i]);
        }
        std::printf("\n");
    }
}

// Compares and keeps the first difference.
struct Compared
{
    const char* what = "";
    uint32_t checked = 0;
    uint32_t wrong = 0;
    uint32_t first = 0;
};

static void compare(Compared* compared, uint32_t frame, uint64_t got, uint64_t expected)
{
    compared->checked++;
    if (got != expected)
    {
        if (compared->wrong == 0)
        {
            compared->first = frame;
        }
        compared->wrong++;
    }
}

static bool told(const Compared* compared)
{
    if (compared->wrong == 0)
    {
        std::printf("  %-22s exact (%u frames)\n", compared->what, compared->checked);
        return true;
    }
    std::printf("  %-22s DIFFERS in %u of %u frames, first at %u\n", compared->what, compared->wrong, compared->checked,
                compared->first);
    return false;
}

static bool played_the_same(Machine* machine, const std::vector<uint8_t>* solo, const std::vector<uint64_t>* reference,
                            const char* what)
{
    Compared compared;
    compared.what = what;
    if (!machine_begin(machine, solo))
    {
        return false;
    }
    for (uint32_t frame = 0; frame < reference->size(); frame++)
    {
        if (!run_at(machine, frame))
        {
            std::printf("FAIL %s: frame %u didn't run\n", what, frame);
            return false;
        }
        compare(&compared, frame, hash_of(machine), (*reference)[frame]);
    }
    return told(&compared);
}

// The bytes two states of a pair differ in, by console.
static void print_difference(const std::vector<uint8_t>& a, const std::vector<uint8_t>& b, size_t size)
{
    uint32_t first = 0;
    std::memcpy(&first, a.data(), sizeof(first));   // player 1's size leads the state
    uint32_t second = 0;
    std::memcpy(&second, a.data() + sizeof(first), sizeof(second));
    size_t header = PLAYERS * 4;
    size_t starts[PLAYERS + 1] = {header, header + first, header + first + second};
    const char* names[PLAYERS + 1] = {"player 1", "player 2", "the cable"};
    uint32_t shown = 0;
    for (size_t i = 0; i < size && shown < WHERE_SHOWN; i++)
    {
        if (a[i] == b[i])
        {
            continue;
        }
        size_t end = i;
        while (end < size && a[end] != b[end])
        {
            end++;
        }
        uint32_t part = i < starts[1] ? 0 : i < starts[2] ? 1 : 2;
        std::printf("    %s +0x%zX: %zu bytes, %02X and %02X\n", names[part], i - starts[part], end - i, a[i], b[i]);
        shown++;
        i = end;
    }
}

// Where two plays of the same frames part (--where N): the bytes of the
// pair's state that differ after N frames, by console.
static void print_where(Machine* machine, const std::vector<uint8_t>* solo, uint32_t frames)
{
    std::vector<uint8_t> states[2];
    size_t sizes[2] = {};
    for (uint32_t play = 0; play < 2; play++)
    {
        states[play].assign(machine->buffer.size(), 0);
        if (!machine_begin(machine, solo))
        {
            return;
        }
        for (uint32_t frame = 0; frame < frames; frame++)
        {
            run_at(machine, frame);
        }
        libretro_link_pair_save(&machine->pair, states[play].data(), states[play].size(), &sizes[play]);
    }
    std::printf("  after %u frames:\n", frames);
    print_difference(states[0], states[1], sizes[0]);
}

// Goes back over and over, as a rollback does: shown frames keep a state,
// replayed ones are hidden and keep theirs again.
static bool goes_back(Machine* machine, const std::vector<uint8_t>* solo, const std::vector<uint64_t>* reference,
                      bool hidden)
{
    static std::vector<uint8_t> states[BACK_MAX + 1];
    size_t sizes[BACK_MAX + 1] = {};
    Compared compared;
    compared.what = hidden ? "back 1-8, hidden" : "back 1-8, drawn";
    RollbackGame game = libretro_link_pair_game(&machine->pair);
    if (!machine_begin(machine, solo))
    {
        return false;
    }
    size_t room = game.state_room(game.user);
    for (uint32_t i = 0; i <= BACK_MAX; i++)
    {
        states[i].assign(room, 0);
    }
    uint32_t depth = 1;
    bool ok = true;
    double save_ms = 0.0;
    double load_ms = 0.0;
    double worst_ms = 0.0;
    double frame_ms = 0.0;
    uint32_t saves = 0;
    uint32_t loads = 0;
    for (uint32_t frame = 0; frame < reference->size() && ok; frame++)
    {
        uint32_t slot = frame % (BACK_MAX + 1);
        std::chrono::steady_clock::time_point began = std::chrono::steady_clock::now();
        ok = game.save(game.user, states[slot].data(), room, &sizes[slot]);
        save_ms += ms_since(began);
        saves++;
        began = std::chrono::steady_clock::now();
        ok = ok && run_at(machine, frame);
        frame_ms += ms_since(began);
        compare(&compared, frame, hash_of(machine), (*reference)[frame]);
        if (!ok || frame < BACK_MAX || frame % BACK_EVERY != 0)
        {
            continue;
        }
        uint32_t from = frame + 1 - depth;
        uint32_t back = from % (BACK_MAX + 1);
        std::chrono::steady_clock::time_point all = std::chrono::steady_clock::now();
        ok = game.load(game.user, states[back].data(), sizes[back]);
        load_ms += ms_since(all);
        loads++;
        for (uint32_t again = from; again <= frame && ok; again++)
        {
            uint32_t kept = again % (BACK_MAX + 1);
            if (hidden)
            {
                game.set_output(game.user, again == frame ? RollbackOutput::replayed_last : RollbackOutput::replayed);
            }
            ok = game.save(game.user, states[kept].data(), room, &sizes[kept]) && run_at(machine, again);
        }
        game.set_output(game.user, RollbackOutput::shown);
        double took = ms_since(all);
        worst_ms = depth == BACK_MAX && took > worst_ms ? took : worst_ms;
        compare(&compared, frame, hash_of(machine), (*reference)[frame]);
        depth = depth % BACK_MAX + 1;
    }
    game.set_played(game.user, false);
    if (!ok)
    {
        std::printf("FAIL %s: a state or a frame failed\n", compared.what);
        return false;
    }
    bool exact = told(&compared);
    std::printf("  %-22s %.2f ms a frame, save %.3f, load %.3f, worst 8 back %.2f; state %zu KB\n", "",
                frame_ms / static_cast<double>(reference->size()), save_ms / saves, loads > 0 ? load_ms / loads : 0.0,
                worst_ms, sizes[0] / 1024);
    return exact;
}

// States of the linked pair taken on one side and gone on from on the other.
static bool carries(Machine* from, Machine* to, const std::vector<uint8_t>* solo, const std::vector<uint64_t>* reference)
{
    Compared compared;
    compared.what = "carried";
    std::vector<uint8_t> state(from->buffer.size(), 0);
    if (!machine_begin(from, solo) || !machine_begin(to, solo))
    {
        return false;
    }
    for (uint32_t frame = 0; frame < reference->size(); frame++)
    {
        if (frame % CARRY_EVERY == 0)
        {
            size_t size = 0;
            if (!libretro_link_pair_save(&from->pair, state.data(), state.size(), &size) ||
                !libretro_link_pair_load(&to->pair, state.data(), size))
            {
                std::printf("FAIL carried: the state of frame %u\n", frame);
                return false;
            }
        }
        if (!run_at(from, frame) || !run_at(to, frame))
        {
            return false;
        }
        if (from->options->where && frame == from->options->where_frames)
        {
            std::vector<uint8_t> other(state.size(), 0);
            size_t size = 0;
            libretro_link_pair_save(&from->pair, state.data(), state.size(), &size);
            libretro_link_pair_save(&to->pair, other.data(), other.size(), &size);
            std::printf("  carried, at frame %u:\n", frame);
            print_difference(state, other, size);
        }
        compare(&compared, frame, hash_of(to), (*reference)[frame]);
    }
    return told(&compared);
}

static bool parse(int argc, char** argv, Options* options)
{
    uint32_t contents = 0;
    for (int i = 1; i < argc; i++)
    {
        const char* argument = argv[i];
        bool more = i + 1 < argc;
        if (std::strcmp(argument, "--frames") == 0 && more)
        {
            options->frames = static_cast<uint32_t>(std::strtoul(argv[++i], nullptr, 10));
        }
        else if (std::strcmp(argument, "--solo") == 0 && more)
        {
            options->solo = static_cast<uint32_t>(std::strtoul(argv[++i], nullptr, 10));
        }
        else if (std::strcmp(argument, "--reset") == 0 && more)
        {
            options->reset = static_cast<uint32_t>(std::strtoul(argv[++i], nullptr, 10));
        }
        else if (std::strcmp(argument, "--where") == 0 && more)
        {
            options->where = true;
            options->where_frames = static_cast<uint32_t>(std::strtoul(argv[++i], nullptr, 10));
        }
        else if (std::strcmp(argument, "--state") == 0)
        {
            options->state = true;
        }
        else if (std::strcmp(argument, "--set") == 0 && more && options->set_count < OPTIONS_MAX)
        {
            char* key = argv[++i];
            char* equals = std::strchr(key, '=');
            if (equals == nullptr)
            {
                return false;
            }
            *equals = '\0';
            options->set[options->set_count].key = key;
            options->set[options->set_count].value = equals + 1;
            options->set_count++;
        }
        else if (options->core == nullptr)
        {
            options->core = argument;
        }
        else if (contents < PLAYERS)
        {
            options->contents[contents++] = argument;
        }
        else
        {
            return false;
        }
    }
    if (contents == 1)
    {
        options->contents[1] = options->contents[0];
    }
    return contents > 0;
}

int main(int argc, char** argv)
{
    static Options options;
    static Machine host_side;
    static Machine guest_side;
    if (!parse(argc, argv, &options))
    {
        std::printf("usage: libretro_link_measure <core> <content> [content of player 2] [--frames N] [--solo N] "
                    "[--reset N] [--state] [--where N] [--set KEY=VALUE]...\n");
        return 2;
    }
    host_log_set_min_level(LogLevel::warning);
    // A line as it is known: a core that isn't exact may also never come back.
    std::setvbuf(stdout, nullptr, _IOLBF, 0);

    // Each player's console alone, as before the room opens.
    std::vector<uint8_t> solo[PLAYERS];
    bool ok = machine_open(&host_side, &options, 0) && machine_open(&guest_side, &options, 1);
    Machine* sides[PLAYERS] = {&host_side, &guest_side};
    for (uint32_t p = 0; p < PLAYERS && ok; p++)
    {
        LibretroHost* host = &sides[p]->hosts[p];
        std::chrono::steady_clock::time_point began = std::chrono::steady_clock::now();
        // Not the same length: two players' consoles never are at the same frame.
        for (uint32_t frame = 0; frame < options.solo + p * 7; frame++)
        {
            LibretroInputState input;
            input.joypad_buttons[0] = frame < PAD_FROM ? 0 : pad_at(p, frame + 1000 * p).buttons;
            libretro_host_set_input(host, &input);
            libretro_host_run_frame(host);
        }
        std::printf("player %u alone: %.2f ms a frame\n", p + 1, ms_since(began) / (options.solo + p * 7));
        ok = libretro_host_serialize(host, &solo[p]);
    }
    if (!ok || !machine_link(&host_side) || !machine_link(&guest_side))
    {
        std::printf("FAIL the consoles didn't start\n");
        return 2;
    }

    bool exact = false;
    std::vector<uint64_t> reference;
    if (options.where)
    {
        print_where(&host_side, solo, options.where_frames);
    }
    if (machine_begin(&host_side, solo))
    {
        uint64_t sends = host_side.session.stats.sends;
        uint32_t changes = 0;
        for (uint32_t frame = 0; frame < options.frames && run_at(&host_side, frame); frame++)
        {
            uint64_t hash = hash_of(&host_side);
            changes += reference.empty() || hash != reference.back() ? 1u : 0u;
            reference.push_back(hash);
        }
        std::printf("%s, %zu frames%s: %llu messages on the bus, %u frames changed the %s\n",
                    host_side.hosts[0].system_info.library_name, reference.size(),
                    host_side.session.direct_wanted ? ", direct link" : "",
                    static_cast<unsigned long long>(host_side.session.stats.sends - sends), changes,
                    options.state ? "state" : "RAM");
        print_ram(&host_side);
        std::printf("  ended with %016llx\n", static_cast<unsigned long long>(reference.empty() ? 0 : reference.back()));
        bool again = played_the_same(&host_side, solo, &reference, "again");
        bool other = played_the_same(&guest_side, solo, &reference, "other side");
        bool drawn = goes_back(&host_side, solo, &reference, false);
        bool hidden = goes_back(&host_side, solo, &reference, true);
        bool carried = carries(&host_side, &guest_side, solo, &reference);
        exact = reference.size() == options.frames && again && other && drawn && hidden && carried;
    }
    machine_close(&host_side);
    machine_close(&guest_side);
    for (size_t i = 0; i < g_copies.size(); i++)
    {
        host_fs_remove_file(g_copies[i].c_str());
    }
    std::printf("%s\n", exact ? "EXACT" : "NOT EXACT");
    return exact ? 0 : 1;
}
