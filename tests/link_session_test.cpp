// The link session (libretro_link_session.h) without real cores: each
// "core" is a few lines here that follow the link interface's rules (a
// frame-start advance, advances as it runs, a frame-end publish; messages
// stamped at its promise). Followers run as piccolo runs them
// (libretro_link_session_start_console / finish_console). Checks that:
//   - a console alone (cabled to nothing) is granted UNBOUNDED;
//   - once a follower joins, both run in lockstep and every message one
//     sends reaches the other, at a landing tick inside a later grant;
//   - the follower stops at a frame edge when told, and another follower
//     can join after it, on the same console number (cabled again), more
//     times than the session has consoles;
//   - two followers run at once, each in step with the leader;
//   - a follower taking turns runs in step too, no second one is given a
//     console beside it, and followers on threads link again after it;
//   - the direct link's messages arrive whole and in order, around the end of
//     the inbox too, and one that doesn't fit is dropped, the rest kept.
//
// Usage: host_libretro_link_session_test
// Exit code 0 = all checks passed. Each failure is printed.

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <thread>

#include "host_log.h"
#include "libretro_host.h"
#include "libretro_host_internal.h"
#include "libretro_link_session.h"
#include "test_check.h"

constexpr uint64_t SPAN = 1000;           // ticks per retro_run
constexpr uint64_t HORIZON = 64;          // promise ahead of the local tick
constexpr uint64_t STEP = 7;              // ticks an "instruction" takes
constexpr uint64_t CLOCK_RATE = 60000;    // SPAN ticks = one frame at 60 Hz
constexpr uint32_t LEADER_SOLO_FRAMES = 10;
constexpr uint32_t LINKED_FRAMES = 200;

// What one fake core keeps.
struct FakeCore
{
    LibretroHost         host;
    retro_link_interface link = {};
    retro_link_port_t*   handle = nullptr;
    uint64_t frame_start = 0;
    uint64_t promise = 0;
    uint64_t grant = 0;
    uint64_t sent = 0;
    uint64_t received = 0;
    uint64_t late = 0;              // a message handed out at or past the grant (must stay 0)
    uint64_t unbounded_grants = 0;
    uint32_t frames = 0;
    uint64_t joined_at = 0;         // a follower: the leader frame it ran first
    std::atomic<bool> ready{false}; // a follower: it joined the lockstep, or failed to load
};

static FakeCore g_leader;
static FakeCore g_follower;
static FakeCore g_second_follower;
static FakeCore g_third_follower;
static LibretroLinkSession g_session;

// Starts again from nothing (a FakeCore holds atomics: no copy).
static void fake_reset(FakeCore* core)
{
    core->host.link = nullptr;
    core->link = retro_link_interface{};
    core->handle = nullptr;
    core->frame_start = 0;
    core->promise = 0;
    core->grant = 0;
    core->sent = 0;
    core->received = 0;
    core->late = 0;
    core->unbounded_grants = 0;
    core->frames = 0;
    core->joined_at = 0;
    core->ready = false;
}

static uint64_t max_u64(uint64_t a, uint64_t b)
{
    return a > b ? a : b;
}

static uint64_t min_u64(uint64_t a, uint64_t b)
{
    return a < b ? a : b;
}

static void drain(FakeCore* core)
{
    uint8_t buffer[16] = {};
    for (;;)
    {
        uint64_t tick = 0;
        unsigned from = 0;
        size_t len = sizeof(buffer);
        if (!core->link.recv_msg(core->handle, &tick, &from, buffer, &len))
        {
            return;
        }
        if (core->grant != RETRO_LINK_UNBOUNDED && tick >= core->grant)
        {
            core->late++;
        }
        core->received++;
    }
}

static void advance(FakeCore* core, uint64_t local, uint64_t request)
{
    core->promise = max_u64(core->promise, local + HORIZON);
    core->grant = core->link.advance(core->handle, local, core->promise, request, nullptr);
    if (core->grant == RETRO_LINK_UNBOUNDED)
    {
        core->unbounded_grants++;
    }
    drain(core);
}

// One retro_run of a fake core: one message a frame, sent a third of the
// way in, stamped at the promise.
static void fake_run(FakeCore* core)
{
    uint64_t frame_end = core->frame_start + SPAN;
    uint64_t now = core->frame_start;
    bool sent_this_frame = false;
    advance(core, now, min_u64(now + HORIZON, frame_end));
    while (now < frame_end)
    {
        if (core->grant != RETRO_LINK_UNBOUNDED && now >= core->grant)
        {
            advance(core, now, min_u64(now + HORIZON, frame_end));
            continue;
        }
        if (!sent_this_frame && now >= core->frame_start + SPAN / 3)
        {
            uint8_t message[8] = {1, 2, 3, 4, 5, 6, 7, 8};
            if (core->link.send_msg(core->handle, core->promise, RETRO_LINK_BROADCAST, message, sizeof(message)))
            {
                core->sent++;
            }
            sent_this_frame = true;
        }
        uint64_t limit = core->grant == RETRO_LINK_UNBOUNDED ? frame_end : min_u64(core->grant, frame_end);
        now = min_u64(now + STEP, limit);
    }
    // The frame-end publish asks for nothing.
    advance(core, frame_end, frame_end);
    core->frame_start = frame_end;
    core->frames++;
}

static bool fake_load(FakeCore* core, uint32_t console)
{
    core->host.link = &g_session;
    core->host.link_console = console;
    core->link = retro_link_interface{};
    core->link.interface_version = RETRO_LINK_INTERFACE_VERSION;
    libretro_host_enter(&core->host);
    bool ok = libretro_link_session_environment(&g_session, console, &core->link);
    if (ok)
    {
        core->handle = core->link.attach(0, "test-sio", CLOCK_RATE);
    }
    libretro_host_leave(&core->host);
    return ok && core->handle != nullptr;
}

// As libretro_host_run_frame does it.
static bool fake_frame(FakeCore* core)
{
    if (!libretro_link_session_frame_begin(&g_session, core->host.link_console))
    {
        return false;
    }
    libretro_host_enter(&core->host);
    fake_run(core);
    libretro_host_leave(&core->host);
    libretro_link_session_frame_end(&g_session, core->host.link_console);
    return true;
}

// The follower's console is taken on the main thread before its run starts,
// as piccolo does it (app_second.cpp). Taken on the follower's thread, a stop
// asked before that thread ran (the leader's solo frames take no time) was
// cleared by new_follower, and the follower waited forever for a leader
// frame: the Windows CI time-out.
struct FollowerRun
{
    FakeCore* core = nullptr;
    uint32_t  console = 0;
};

static void follower_entry(void* user)
{
    FollowerRun* run = static_cast<FollowerRun*>(user);
    FakeCore* core = run->core;
    uint32_t console = run->console;
    if (!fake_load(core, console))
    {
        std::printf("FAIL the follower could not load\n");
        g_test_failures++;
        libretro_link_session_leave(&g_session, console);
        core->ready = true;
        return;
    }
    libretro_link_session_join(&g_session, console);
    core->ready = true;
    while (fake_frame(core))
    {
    }
    // The leader frame it ran first: first_frame moved on by one each frame.
    {
        std::lock_guard<std::mutex> guard(g_session.lock);
        core->joined_at = g_session.consoles[console].first_frame - core->frames;
    }
    libretro_link_session_console_gone(&g_session, console);
    libretro_link_session_leave(&g_session, console);
}

// Starts followers[0..count) on `run`, runs the leader until all joined and
// then LINKED_FRAMES more, and finishes them. Each follower's console goes in
// consoles[]; false if one couldn't start.
static bool run_linked(FakeCore* const* followers, uint32_t count, LibretroLinkRun run, uint32_t* consoles)
{
    FollowerRun runs[3] = {};
    for (uint32_t i = 0; i < count; i++)
    {
        consoles[i] = libretro_link_session_new_follower(&g_session);
        check(consoles[i] != 0, "the session gives each follower a console");
        if (consoles[i] == 0)
        {
            return false;
        }
        runs[i].core = followers[i];
        runs[i].console = consoles[i];
    }
    // Not linked until one joins: a follower still loading leaves the
    // leader's states and rewind alone.
    check(!libretro_link_session_has_follower(&g_session), "a follower not yet joined doesn't link the leader");
    check(!libretro_link_session_waits(&g_session, consoles[0]), "nor does it wait");
    for (uint32_t i = 0; i < count; i++)
    {
        if (!libretro_link_session_start_console(&g_session, consoles[i], run, follower_entry, &runs[i]))
        {
            check(false, "the follower's run starts");
            return false;
        }
    }
    // The leader runs solo while the followers load (one taking turns loads
    // inside the leader's frame end), then LINKED_FRAMES frames with them.
    for (uint32_t i = 0; i < count; i++)
    {
        while (!followers[i]->ready)
        {
            fake_frame(&g_leader);
            std::this_thread::yield();
        }
    }
    // The leader joins them at its next frame end.
    fake_frame(&g_leader);
    check(libretro_link_session_has_follower(&g_session), "a joined follower links the leader");
    for (uint32_t i = 0; i < LINKED_FRAMES; i++)
    {
        fake_frame(&g_leader);
    }
    // Between leader frames: the followers stand at an edge.
    for (uint32_t i = 0; i < count; i++)
    {
        check(libretro_link_session_waits(&g_session, consoles[i]), "a follower waits between the leader's frames");
        libretro_link_session_finish_console(&g_session, consoles[i]);
    }
    check(!libretro_link_session_has_follower(&g_session), "followers that left no longer link the leader");
    return true;
}

// The follower ran every leader frame from its join on, heard the leader,
// and got nothing early.
static void check_in_step(const FakeCore* follower, const char* what)
{
    if (follower->frames != g_leader.frames - follower->joined_at ||
        follower->received + 3 < follower->frames || follower->late != 0)
    {
        std::printf("FAIL %s: ran %u of %u frames, heard %llu, %llu early\n", what, follower->frames,
                    static_cast<unsigned>(g_leader.frames - follower->joined_at),
                    static_cast<unsigned long long>(follower->received),
                    static_cast<unsigned long long>(follower->late));
        g_test_failures++;
    }
}

// The direct link's messages, in a session of their own with no thread: the
// two consoles are set as a turn follower's join leaves them.
static void check_direct_messages()
{
    static LibretroLinkSession session;
    check(libretro_link_session_create(&session), "direct: the session is made");
    retro_ext_direct_link leader = {};
    retro_ext_direct_link follower = {};
    leader.protocol = "test-sio";
    follower.protocol = "test-sio";
    check(libretro_link_session_direct(&session, 0, &leader) && libretro_link_session_direct(&session, 1, &follower),
          "direct: both consoles get the link");
    check(!leader.peer(leader.link), "direct: no peer before the follower joins");
    session.run = LibretroLinkRun::turns;
    session.follower = 1;
    session.consoles[1].joined = true;
    check(leader.peer(leader.link) && follower.peer(follower.link), "direct: each sees the other");

    // Rounds that don't divide the inbox, so messages cross its end.
    static uint8_t sent[RETRO_LINK_MAX_PAYLOAD + 1];
    static uint8_t received[RETRO_LINK_MAX_PAYLOAD + 1];
    bool in_order = true;
    uint32_t number = 0;
    for (uint32_t round = 0; round < 10; round++)
    {
        constexpr uint32_t BATCH = LIBRETRO_LINK_DIRECT_INBOX_MAX / 3;
        for (uint32_t i = 0; i < BATCH; i++)
        {
            uint32_t value = number + i;
            leader.send(leader.link, &value, sizeof(value));
        }
        for (uint32_t i = 0; i < BATCH; i++)
        {
            uint32_t value = 0;
            in_order = in_order && follower.recv(follower.link, &value, sizeof(value)) == sizeof(value) && value == number + i;
        }
        number += BATCH;
    }
    check(in_order, "direct: every message arrives, in order");
    check(follower.recv(follower.link, received, sizeof(received)) == 0, "direct: then none is left");
    check(leader.recv(leader.link, received, sizeof(received)) == 0, "direct: nothing came back");

    // The longest message whole, a longer one dropped, one longer than the
    // caller's buffer gone.
    for (size_t i = 0; i < sizeof(sent); i++)
    {
        sent[i] = static_cast<uint8_t>(i * 7);
    }
    follower.send(follower.link, sent, sizeof(sent));
    follower.send(follower.link, sent, RETRO_LINK_MAX_PAYLOAD);
    check(leader.recv(leader.link, received, sizeof(received)) == RETRO_LINK_MAX_PAYLOAD &&
              std::memcmp(sent, received, RETRO_LINK_MAX_PAYLOAD) == 0,
          "direct: the longest message arrives whole, one past it was dropped");
    follower.send(follower.link, sent, 16);
    follower.send(follower.link, sent, 4);
    check(leader.recv(leader.link, received, 8) == 0, "direct: a message longer than the buffer counts as none");
    check(leader.recv(leader.link, received, 8) == 4, "direct: and is gone, the next one comes");

    // A full inbox keeps what it has and drops the rest.
    for (uint32_t i = 0; i < LIBRETRO_LINK_DIRECT_INBOX_MAX + 5; i++)
    {
        leader.send(leader.link, &i, sizeof(i));
    }
    uint32_t kept = 0;
    uint32_t value = 0;
    while (follower.recv(follower.link, &value, sizeof(value)) == sizeof(value) && value == kept)
    {
        kept++;
    }
    check(kept == LIBRETRO_LINK_DIRECT_INBOX_MAX, "direct: a full inbox keeps the oldest messages");
    session.run = LibretroLinkRun::thread;
    libretro_link_session_destroy(&session);
}

int main()
{
    host_log_set_min_level(LogLevel::warning);
    check(libretro_link_session_create(&g_session), "the session is made");
    check(fake_load(&g_leader, 0), "the leader loads and attaches");

    for (uint32_t i = 0; i < LEADER_SOLO_FRAMES; i++)
    {
        fake_frame(&g_leader);
    }
    check(g_leader.unbounded_grants > 0, "alone, the leader is granted UNBOUNDED");
    check(g_leader.received == 0, "alone, the leader hears nothing");

    uint64_t leader_heard_before = g_leader.received;
    uint32_t consoles[3] = {};
    FakeCore* one[1] = {&g_follower};
    run_linked(one, 1, LibretroLinkRun::thread, consoles);
    // The follower joins whenever its "load" is done; from then on it runs
    // every frame the leader runs, no more, no less.
    check_in_step(&g_follower, "the follower ran in step with the leader");
    check(g_leader.received - leader_heard_before + 3 >= g_follower.sent, "the leader heard the follower's messages");
    check(g_follower.received > 0 && g_leader.received > 0, "messages went both ways");
    check(g_leader.late == 0, "no message was handed out before its grant passed it");
    uint32_t first_console = consoles[0];

    // Followers one after another, more than the session has consoles: each
    // gets the freed console again, cabled again.
    for (uint32_t round = 0; round < LIBRETRO_LINK_CONSOLES + 2; round++)
    {
        fake_reset(&g_second_follower);
        uint64_t leader_heard = g_leader.received;
        FakeCore* next[1] = {&g_second_follower};
        if (!run_linked(next, 1, LibretroLinkRun::thread, consoles))
        {
            break;
        }
        check(consoles[0] == first_console, "a freed console is given again");
        check_in_step(&g_second_follower, "a follower on a used console ran in step");
        check(g_leader.received - leader_heard + 3 >= g_second_follower.sent, "the leader heard it");
    }

    // Two followers at once, each in step with the leader.
    fake_reset(&g_follower);
    fake_reset(&g_second_follower);
    FakeCore* two[2] = {&g_follower, &g_second_follower};
    if (run_linked(two, 2, LibretroLinkRun::thread, consoles))
    {
        check(consoles[0] != consoles[1], "two followers at once get two consoles");
        check_in_step(&g_follower, "the first of two followers ran in step");
        check_in_step(&g_second_follower, "the second of two followers ran in step");
    }

    // A console given but never started is freed by finish_console.
    uint32_t unused = libretro_link_session_new_follower(&g_session);
    libretro_link_session_finish_console(&g_session, unused);
    check(libretro_link_session_new_follower(&g_session) == unused, "a console never started is freed");
    libretro_link_session_finish_console(&g_session, unused);

    // A follower taking turns with this thread on a thread of its own: in
    // step too, and alone; after it, followers on plain threads link again
    // (one_only and run went back).
    fake_reset(&g_third_follower);
    uint32_t turns_console = libretro_link_session_new_follower(&g_session);
    FollowerRun turns_run = {&g_third_follower, turns_console};
    check(libretro_link_session_start_console(&g_session, turns_console, LibretroLinkRun::turns, follower_entry,
                                              &turns_run),
          "a follower starts taking turns");
    check(libretro_link_session_new_follower(&g_session) == 0, "no second console beside one taking turns");
    while (!g_third_follower.ready)
    {
        fake_frame(&g_leader);
    }
    for (uint32_t i = 0; i < LINKED_FRAMES; i++)
    {
        fake_frame(&g_leader);
    }
    check(libretro_link_session_waits(&g_session, turns_console), "one taking turns waits too");
    libretro_link_session_finish_console(&g_session, turns_console);
    check(g_session.run == LibretroLinkRun::thread, "after turns, followers run on threads again");
    check_in_step(&g_third_follower, "the follower taking turns ran in step");
    fake_reset(&g_follower);
    fake_reset(&g_second_follower);
    if (run_linked(two, 2, LibretroLinkRun::thread, consoles))
    {
        check_in_step(&g_follower, "after turns, a follower on a thread ran in step");
        check_in_step(&g_second_follower, "after turns, two followers on threads at once");
    }

    // Alone again: the leader runs free.
    uint64_t unbounded = g_leader.unbounded_grants;
    for (uint32_t i = 0; i < LEADER_SOLO_FRAMES; i++)
    {
        fake_frame(&g_leader);
    }
    check(g_leader.unbounded_grants > unbounded, "after the follower left, the leader is granted UNBOUNDED again");

    std::printf("leader: sent %llu heard %llu; advances %llu, waits %llu, steps %llu\n",
                static_cast<unsigned long long>(g_leader.sent), static_cast<unsigned long long>(g_leader.received),
                static_cast<unsigned long long>(g_session.stats.advances),
                static_cast<unsigned long long>(g_session.stats.waits),
                static_cast<unsigned long long>(g_session.stats.steps));

    libretro_link_session_console_gone(&g_session, 0);
    libretro_link_session_destroy(&g_session);
    check_direct_messages();
    return test_result("link session");
}
