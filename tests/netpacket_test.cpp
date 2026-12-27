// Netpacket between the consoles of a link session (libretro_netpacket.h),
// without real cores: each "core" is a few lines here that give the netpacket
// interface and, every frame, send a broadcast and a packet to one client.
// Followers run as piccolo runs them (libretro_link_session_start_console /
// finish_console). Checks that:
//   - a console alone has no session (start isn't called);
//   - once a follower joins, the leader starts as client 0 and hears it
//     connect, the follower starts as its console number, and every packet
//     arrives, in order, from the right client, and only where it was sent;
//   - two followers hear each other's broadcasts;
//   - the consoles run at free pace: a leader stopped between frames holds
//     its follower, a leader waiting inside its frame for an answer gets it
//     (the follower runs on its own clock), and the leader never waits for a
//     slow follower;
//   - a follower leaving stops its session; the leader hears it disconnect
//     and stops once none is left;
//   - a full inbox drops packets and keeps the rest; a host on no session, or
//     a hidden copy, gets no netpacket.
//
// Usage: host_libretro_netpacket_test
// Exit code 0 = all checks passed. Each failure is printed.

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <thread>

#include "host_log.h"
#include "libretro_host.h"
#include "libretro_host_internal.h"
#include "libretro_link_session.h"
#include "libretro_netpacket.h"
#include "test_check.h"

constexpr uint32_t LEADER_SOLO_FRAMES = 5;
constexpr uint32_t LINKED_FRAMES = 200;
constexpr uint32_t SLOW_FOLLOWER_MS = 2;       // a slow follower's frame
constexpr uint32_t FAST_LEADER_FRAMES = 100;   // the leader's, meanwhile
constexpr uint32_t FAKES = 4;

// A packet as the fakes send it: who, which of its packets, and whether it
// was a broadcast.
struct FakePacket
{
    uint32_t console = 0;
    uint32_t number = 0;
    uint32_t broadcast = 0;
};

// What one fake core keeps.
struct FakeNet
{
    LibretroHost host;
    uint32_t console = 0;
    uint32_t sleep_ms = 0;           // a slow follower's frame
    // From start: the functions it was given and its client_id.
    retro_netpacket_send_t send = nullptr;
    retro_netpacket_poll_receive_t poll_receive = nullptr;
    uint32_t client_id = 0xffffffffu;
    uint32_t starts = 0;
    uint32_t stops = 0;
    uint32_t connected = 0;          // by bit
    uint32_t disconnected = 0;       // by bit
    uint32_t sent = 0;
    // What it heard, from each console: how many, the next number expected,
    // and anything wrong (a sender's id not the packet's, out of order, a
    // packet meant for another console).
    uint32_t heard[LIBRETRO_LINK_CONSOLES] = {};
    uint32_t next_number[LIBRETRO_LINK_CONSOLES] = {};
    uint32_t wrong = 0;
    std::atomic<uint32_t> frames{0};   // read by the main thread while a follower runs
    std::atomic<bool> ready{false};  // a follower: it joined
};

static FakeNet g_fakes[FAKES];
static LibretroLinkSession g_session;
static thread_local FakeNet* t_fake = nullptr;   // the fake whose "core" this thread runs

static void reset_heard(FakeNet* fake)
{
    for (uint32_t i = 0; i < LIBRETRO_LINK_CONSOLES; i++)
    {
        fake->heard[i] = 0;
        fake->next_number[i] = 0;
    }
    fake->wrong = 0;
}

// The fake's netpacket callbacks (libretro's: no context, so t_fake).
static void RETRO_CALLCONV fake_start(uint16_t client_id, retro_netpacket_send_t send,
                                      retro_netpacket_poll_receive_t poll_receive)
{
    t_fake->client_id = client_id;
    t_fake->send = send;
    t_fake->poll_receive = poll_receive;
    t_fake->starts++;
}

static void RETRO_CALLCONV fake_receive(const void* buf, size_t len, uint16_t client_id)
{
    FakeNet* fake = t_fake;
    FakePacket packet = {};
    if (len != sizeof(packet) || client_id >= LIBRETRO_LINK_CONSOLES)
    {
        fake->wrong++;
        return;
    }
    std::memcpy(&packet, buf, sizeof(packet));
    // A packet to one client names it in the low bits of `broadcast`.
    bool for_me = packet.broadcast == 1 || packet.broadcast == 2 + fake->console;
    if (packet.console != client_id || !for_me || packet.number < fake->next_number[client_id])
    {
        fake->wrong++;
    }
    fake->next_number[client_id] = packet.number + 1;
    fake->heard[client_id]++;
}

static void RETRO_CALLCONV fake_stop()
{
    t_fake->send = nullptr;
    t_fake->poll_receive = nullptr;
    t_fake->stops++;
}

static bool RETRO_CALLCONV fake_connected(uint16_t client_id)
{
    t_fake->connected |= 1u << client_id;
    return true;
}

static void RETRO_CALLCONV fake_disconnected(uint16_t client_id)
{
    t_fake->disconnected |= 1u << client_id;
}

static const retro_netpacket_callback FAKE_CALLBACK = {
    fake_start, fake_receive, fake_stop, nullptr, fake_connected, fake_disconnected, "fake 1",
};

static bool fake_load(FakeNet* fake, uint32_t console)
{
    fake->host.link = &g_session;
    fake->host.link_console = console;
    fake->console = console;
    return libretro_netpacket_environment(&fake->host, &FAKE_CALLBACK);
}

// The leader's core waits inside its frame until it hears console 1 again,
// as melonDS's host waits for its clients' replies; g_waits_timed_out counts
// the waits that never ended.
static std::atomic<bool> g_leader_waits{false};
static std::atomic<uint32_t> g_waits_timed_out{0};
// The followers' game timing (libretro_link_session_set_fps); 0: none.
static double g_follower_fps = 0.0;

// One retro_run: a broadcast, and a packet to the next console (the leader
// to 1, a follower to 0), each numbered; then whatever waits, read at once.
static void fake_run(FakeNet* fake)
{
    if (fake->send != nullptr)
    {
        FakePacket packet = {fake->console, fake->sent++, 1};
        fake->send(RETRO_NETPACKET_UNRELIABLE | RETRO_NETPACKET_UNSEQUENCED, &packet, sizeof(packet),
                   RETRO_NETPACKET_BROADCAST);
        uint32_t to = fake->console == 0 ? 1 : 0;
        packet.number = fake->sent++;
        packet.broadcast = 2 + to;
        fake->send(RETRO_NETPACKET_RELIABLE, &packet, sizeof(packet), static_cast<uint16_t>(to));
        fake->send(RETRO_NETPACKET_FLUSH_HINT, nullptr, 0, RETRO_NETPACKET_BROADCAST);
        fake->poll_receive();
        if (fake->console == 0 && g_leader_waits.load())
        {
            uint32_t peer = g_fakes[1].console;
            uint32_t had = fake->heard[peer];
            auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
            while (fake->heard[peer] == had && fake->send != nullptr)
            {
                if (std::chrono::steady_clock::now() > deadline)
                {
                    g_waits_timed_out++;
                    break;
                }
                std::this_thread::yield();
                fake->poll_receive();
            }
        }
    }
    fake->frames++;
}

// As libretro_host_run_frame does it.
static bool fake_frame(FakeNet* fake)
{
    if (!libretro_link_session_frame_begin(&g_session, fake->console))
    {
        return false;
    }
    libretro_netpacket_frame(&fake->host);
    libretro_host_enter(&fake->host);
    fake_run(fake);
    libretro_host_leave(&fake->host);
    if (fake->sleep_ms != 0)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(fake->sleep_ms));
    }
    libretro_link_session_frame_end(&g_session, fake->console);
    return true;
}

// As libretro_host_unload_game does it.
static void fake_game_gone(FakeNet* fake)
{
    libretro_host_enter(&fake->host);
    libretro_netpacket_game_gone(&fake->host);
    libretro_host_leave(&fake->host);
    libretro_link_session_console_gone(&g_session, fake->console);
}

static void follower_entry(void* user)
{
    FakeNet* fake = static_cast<FakeNet*>(user);
    t_fake = fake;
    if (!fake_load(fake, fake->console))
    {
        std::printf("FAIL follower %u: netpacket refused\n", fake->console);
        g_test_failures++;
        libretro_link_session_leave(&g_session, fake->console);
        fake->ready = true;
        return;
    }
    libretro_link_session_set_fps(&g_session, fake->console, g_follower_fps);
    libretro_link_session_join(&g_session, fake->console);
    fake->ready = true;
    while (fake_frame(fake))
    {
    }
    fake_game_gone(fake);
    libretro_link_session_leave(&g_session, fake->console);
    libretro_netpacket_core_gone(&g_session, fake->console);
    t_fake = nullptr;
}

// Followers g_fakes[1..1+count): their consoles taken and their runs started.
static bool start_followers(uint32_t count, uint32_t sleep_ms)
{
    for (uint32_t i = 1; i <= count; i++)
    {
        FakeNet* fake = &g_fakes[i];
        fake->console = libretro_link_session_new_follower(&g_session);
        fake->sleep_ms = sleep_ms;
        fake->ready = false;
        if (fake->console == 0 ||
            !libretro_link_session_start_console(&g_session, fake->console, LibretroLinkRun::thread, follower_entry,
                                                 fake))
        {
            check(false, "a follower starts");
            return false;
        }
    }
    // The leader runs while they load; it joins them at a frame end.
    for (uint32_t i = 1; i <= count; i++)
    {
        while (!g_fakes[i].ready)
        {
            fake_frame(&g_fakes[0]);
            std::this_thread::yield();
        }
    }
    fake_frame(&g_fakes[0]);
    return true;
}

static void finish_followers(uint32_t count)
{
    for (uint32_t i = 1; i <= count; i++)
    {
        libretro_link_session_finish_console(&g_session, g_fakes[i].console);
    }
}

// The leader's frames while `count` followers run: on until each follower
// has run LINKED_FRAMES of its own and the leader LINKED_FRAMES more once
// every follower ran its first (or a deadline). At free pace the leader never
// waits, and a follower far behind it runs alone until it catches up: on a
// loaded machine (CI, one CPU) a fixed number of the leader's frames can all
// pass before a follower is on the net, or a follower's whole run fall
// between two of the leader's frames.
static void run_linked(uint32_t count)
{
    uint32_t before[LIBRETRO_LINK_CONSOLES] = {};
    for (uint32_t i = 1; i <= count; i++)
    {
        before[i] = g_fakes[i].frames.load();
    }
    uint32_t leader_with_all = 0;   // the leader's frames since every follower ran one
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
    while (std::chrono::steady_clock::now() < deadline)
    {
        bool all_ran = true;
        bool enough = true;
        for (uint32_t i = 1; i <= count; i++)
        {
            uint32_t ran = g_fakes[i].frames.load() - before[i];
            all_ran = all_ran && ran > 0;
            enough = enough && ran >= LINKED_FRAMES;
        }
        if (enough && leader_with_all >= LINKED_FRAMES)
        {
            break;
        }
        fake_frame(&g_fakes[0]);
        if (all_ran)
        {
            leader_with_all++;
        }
        std::this_thread::yield();
    }
}

// Each console in [0, count] heard every other one, nothing wrong.
static void check_heard(uint32_t count, const char* what)
{
    for (uint32_t i = 0; i <= count; i++)
    {
        const FakeNet* fake = &g_fakes[i];
        for (uint32_t j = 0; j <= count; j++)
        {
            uint32_t from = g_fakes[j].console;
            if (j != i && fake->heard[from] == 0)
            {
                std::printf("FAIL %s: console %u heard nothing from console %u\n", what, fake->console, from);
                g_test_failures++;
            }
        }
        if (fake->wrong != 0)
        {
            std::printf("FAIL %s: console %u got %u packets wrong (sender, order or address)\n", what, fake->console,
                        fake->wrong);
            g_test_failures++;
        }
    }
}

// The full inbox's reader: counts the packets that came whole.
static uint32_t g_big_whole = 0;

static void RETRO_CALLCONV big_receive(const void* buf, size_t len, uint16_t client_id)
{
    const uint8_t* bytes = static_cast<const uint8_t*>(buf);
    if (len == LIBRETRO_NETPACKET_MAX_BYTES && client_id == 0 && bytes[0] == 7 && bytes[len - 1] == 7)
    {
        g_big_whole++;
    }
}

// A full inbox, in a session of its own with no thread: two hosts set as a
// join leaves them.
static void check_full_inbox()
{
    static LibretroLinkSession session;
    static FakeNet sender;
    static FakeNet reader;
    check(libretro_link_session_create(&session), "inbox: the session is made");
    sender.host.link = &session;
    sender.host.link_console = 0;
    sender.console = 0;
    reader.host.link = &session;
    reader.host.link_console = 1;
    reader.console = 1;
    check(libretro_netpacket_environment(&sender.host, &FAKE_CALLBACK) &&
              libretro_netpacket_environment(&reader.host, &FAKE_CALLBACK),
          "inbox: both consoles get netpacket");
    session.consoles[1].joined = true;
    session.consoles[1].taken = true;
    // Each takes part from its first frame on: the first to run finds the
    // other not there yet, and starts at its next frame.
    t_fake = &sender;
    libretro_netpacket_frame(&sender.host);
    t_fake = &reader;
    libretro_netpacket_frame(&reader.host);
    t_fake = &sender;
    libretro_netpacket_frame(&sender.host);
    check(sender.starts == 1 && reader.starts == 1 && sender.client_id == 0 && reader.client_id == 1,
          "inbox: both started, as client 0 and 1");

    // The longest packets until the inbox is full, and some more.
    static uint8_t big[LIBRETRO_NETPACKET_MAX_BYTES];
    std::memset(big, 7, sizeof(big));
    t_fake = &sender;
    libretro_host_enter(&sender.host);
    uint32_t fit = static_cast<uint32_t>(LIBRETRO_NETPACKET_INBOX_BYTES / (LIBRETRO_NETPACKET_MAX_BYTES + 6));
    for (uint32_t i = 0; i < fit + 3; i++)
    {
        sender.send(RETRO_NETPACKET_RELIABLE, big, sizeof(big), 1);
    }
    sender.send(RETRO_NETPACKET_RELIABLE, big, sizeof(big) + 1, 1);   // past libretro's limit: dropped
    libretro_host_leave(&sender.host);
    check(session.netpacket_inbox[1].used == fit * (LIBRETRO_NETPACKET_MAX_BYTES + 6),
          "inbox: a full inbox keeps what fits, the rest dropped");

    // Read at once: fake_receive counts each one as wrong (not a FakePacket's
    // size), and big_receive checks they came whole.
    t_fake = &reader;
    libretro_host_enter(&reader.host);
    g_big_whole = 0;
    reader.host.netpacket.callback.receive = big_receive;
    reader.poll_receive();
    reader.host.netpacket.callback.receive = fake_receive;
    libretro_host_leave(&reader.host);
    check(g_big_whole == fit && session.netpacket_inbox[1].used == 0, "inbox: every packet that fit comes out, whole");

    // Room again: the next one goes in.
    t_fake = &sender;
    libretro_host_enter(&sender.host);
    FakePacket packet = {0, 0, 2 + 1};
    sender.send(RETRO_NETPACKET_RELIABLE, &packet, sizeof(packet), 1);
    libretro_host_leave(&sender.host);
    t_fake = &reader;
    reset_heard(&reader);
    libretro_netpacket_frame(&reader.host);
    check(reader.heard[0] == 1 && reader.wrong == 0, "inbox: once read, packets fit again");

    // Its game ends: stop, and nothing more comes.
    libretro_host_enter(&reader.host);
    libretro_netpacket_game_gone(&reader.host);
    libretro_host_leave(&reader.host);
    check(reader.stops == 1, "inbox: the game's end stops the session");
    t_fake = &sender;
    libretro_netpacket_frame(&sender.host);
    check(sender.stops == 1, "inbox: the other side stops with no one left");
    t_fake = nullptr;
    libretro_link_session_destroy(&session);
}

// No session, or a hidden copy: no netpacket.
static void check_refused()
{
    static LibretroLinkSession session;
    static LibretroHost alone;
    check(!libretro_netpacket_environment(&alone, &FAKE_CALLBACK), "a host on no session gets no netpacket");
    check(libretro_link_session_create(&session), "refused: the session is made");
    static LibretroHost hidden;
    hidden.link = &session;
    hidden.hidden = true;
    check(!libretro_netpacket_environment(&hidden, &FAKE_CALLBACK), "a hidden copy gets no netpacket");
    retro_netpacket_callback no_receive = FAKE_CALLBACK;
    no_receive.receive = nullptr;
    static LibretroHost bad;
    bad.link = &session;
    check(!libretro_netpacket_environment(&bad, &no_receive), "a callback with no receive is refused");
    libretro_link_session_destroy(&session);
}

int main()
{
    host_log_set_min_level(LogLevel::warning);
    check(libretro_link_session_create(&g_session), "the session is made");
    FakeNet* leader = &g_fakes[0];
    t_fake = leader;
    check(fake_load(leader, 0), "the leader gets netpacket");
    for (uint32_t i = 0; i < LEADER_SOLO_FRAMES; i++)
    {
        fake_frame(leader);
    }
    check(leader->starts == 0, "alone, the leader has no session");
    // Its core inhibits fast forward (melonDS DS does as its session starts):
    // held only while the consoles talk.
    leader->host.fast_forward_inhibited = true;
    check(!libretro_host_fast_forward_inhibited(&leader->host), "alone, a netpacket core's inhibit doesn't hold");
    check(libretro_link_session_leader_info(&g_session).netpacket_given, "the leader's info says it gave netpacket");

    // One follower.
    if (start_followers(1, 0))
    {
        run_linked(1);
        // Let the follower hear the leader's last frames. A leader stopped
        // between frames (a menu) holds it: it stops too.
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        uint32_t held_at = g_fakes[1].frames;
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        check(g_fakes[1].frames == held_at, "a leader stopped between frames holds the follower");
        finish_followers(1);
        FakeNet* one = &g_fakes[1];
        check(libretro_host_fast_forward_inhibited(&leader->host), "while the consoles talk, the inhibit holds");
        check(leader->starts == 1 && leader->client_id == 0, "the leader started once, as client 0");
        check(one->starts == 1 && one->client_id == one->console, "the follower started as its console number");
        check((leader->connected & (1u << one->console)) != 0, "the leader heard the follower connect");
        check(one->connected == 0, "a follower hears of no connections");
        check(one->stops == 1, "the follower's session stopped with its game");
        check_heard(1, "one follower");
        fake_frame(leader);
        check((leader->disconnected & (1u << one->console)) != 0, "the leader heard the follower go");
        check(leader->stops == 1, "with none left, the leader's session stopped");
    }

    // Two followers: each hears the other's broadcasts.
    for (uint32_t i = 0; i < 3; i++)
    {
        reset_heard(&g_fakes[i]);
    }
    if (start_followers(2, 0))
    {
        run_linked(2);
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        finish_followers(2);
        check(g_fakes[1].console != g_fakes[2].console, "two followers get two consoles");
        check_heard(2, "two followers");
        check(leader->starts == 2, "the leader started again with the next followers");
    }

    // A leader whose core waits inside its frame for the follower's answer,
    // as melonDS DS's host does: the follower, at the bound, runs on its own
    // clock to give it (two DS froze before: Andrés's test, 2026-12-27).
    reset_heard(&g_fakes[1]);
    g_follower_fps = 120.0;
    if (start_followers(1, 0))
    {
        g_follower_fps = 0.0;
        g_leader_waits = true;
        run_linked(1);
        g_leader_waits = false;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        finish_followers(1);
        check(g_waits_timed_out.load() == 0, "a leader waiting inside its frame always heard the follower");
        fake_frame(leader);
    }

    // A slow follower: the leader runs on without it.
    reset_heard(&g_fakes[1]);
    if (start_followers(1, SLOW_FOLLOWER_MS))
    {
        uint32_t follower_before = g_fakes[1].frames;
        for (uint32_t i = 0; i < FAST_LEADER_FRAMES; i++)
        {
            fake_frame(leader);
        }
        uint32_t follower_ran = g_fakes[1].frames - follower_before;
        finish_followers(1);
        check(follower_ran < FAST_LEADER_FRAMES / 2, "the leader didn't wait for a slow follower");
    }

    fake_frame(leader);
    fake_game_gone(leader);
    libretro_netpacket_core_gone(&g_session, 0);
    check(!libretro_link_session_leader_info(&g_session).netpacket_given, "the core gone, the leader gives none");
    t_fake = nullptr;
    libretro_link_session_destroy(&g_session);

    check_full_inbox();
    check_refused();
    return test_result("netpacket");
}
