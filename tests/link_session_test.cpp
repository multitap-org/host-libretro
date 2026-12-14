// The link session (libretro_link_session.h) with two consoles on two OS
// threads, without real cores: each "core" is a few lines here that follow
// the link interface's rules (a frame-start advance, advances as it runs,
// a frame-end publish; messages stamped at its promise). Checks that:
//   - a console alone (cabled to nothing) is granted UNBOUNDED;
//   - once a follower joins, both run in lockstep and every message one
//     sends reaches the other, at a landing tick inside a later grant;
//   - the follower stops at a frame edge when told, and a second follower
//     can join after it (a fresh console, cabled again).
//
// Usage: host_libretro_link_session_test
// Exit code 0 = all checks passed. Each failure is printed.

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <thread>

#include "host_log.h"
#include "libretro_host.h"
#include "libretro_host_internal.h"
#include "libretro_link_session.h"

constexpr uint64_t SPAN = 1000;           // ticks per retro_run
constexpr uint64_t HORIZON = 64;          // promise ahead of the local tick
constexpr uint64_t STEP = 7;              // ticks an "instruction" takes
constexpr uint64_t CLOCK_RATE = 60000;    // SPAN ticks = one frame at 60 Hz
constexpr uint32_t LEADER_SOLO_FRAMES = 10;
constexpr uint32_t LINKED_FRAMES = 200;

static int g_failures = 0;

static void check(bool condition, const char* what)
{
    if (!condition)
    {
        std::printf("FAIL %s\n", what);
        g_failures++;
    }
}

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
static LibretroLinkSession g_session;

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

// The follower's console is taken on the main thread before its thread
// starts, as piccolo does it (app_second.cpp). Taken on the follower's thread,
// a stop asked before that thread ran (the leader's solo frames take no time)
// was cleared by new_follower, and the follower waited forever for a leader
// frame: the Windows CI time-out.
static void follower_thread(FakeCore* core, uint32_t console)
{
    if (!fake_load(core, console))
    {
        std::printf("FAIL the follower could not load\n");
        g_failures++;
        libretro_link_session_leave(&g_session, console);
        core->ready = true;
        return;
    }
    libretro_link_session_join(&g_session, console);
    {
        std::lock_guard<std::mutex> guard(g_session.lock);
        core->joined_at = g_session.consoles[console].first_frame;
    }
    core->ready = true;
    while (fake_frame(core))
    {
    }
    libretro_link_session_console_gone(&g_session, console);
    libretro_link_session_leave(&g_session, console);
}

static void run_linked(FakeCore* follower)
{
    uint32_t console = libretro_link_session_new_follower(&g_session);
    check(console != 0, "the session gives the follower a console");
    if (console == 0)
    {
        return;
    }
    // Not linked until it joins: a follower still loading leaves the
    // leader's states and rewind alone.
    check(!libretro_link_session_has_follower(&g_session), "a follower not yet joined doesn't link the leader");
    std::thread thread(follower_thread, follower, console);
    // The leader runs solo while the follower loads, then LINKED_FRAMES
    // frames with it.
    while (!follower->ready)
    {
        fake_frame(&g_leader);
        std::this_thread::yield();
    }
    check(libretro_link_session_has_follower(&g_session), "a joined follower links the leader");
    for (uint32_t i = 0; i < LINKED_FRAMES; i++)
    {
        fake_frame(&g_leader);
    }
    // Between leader frames: the follower stands at an edge.
    libretro_link_session_stop_follower(&g_session);
    thread.join();
    check(!libretro_link_session_has_follower(&g_session), "a follower that left no longer links the leader");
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
    run_linked(&g_follower);
    // The follower joins whenever its "load" is done; from then on it runs
    // every frame the leader runs, no more, no less.
    check(g_follower.frames == g_leader.frames - g_follower.joined_at, "the follower ran in step with the leader");
    check(g_follower.received + 3 >= g_follower.frames, "the follower heard the leader's messages");
    check(g_leader.received - leader_heard_before + 3 >= g_follower.sent, "the leader heard the follower's messages");
    check(g_follower.received > 0 && g_leader.received > 0, "messages went both ways");
    check(g_leader.late == 0 && g_follower.late == 0, "no message was handed out before its grant passed it");

    // A second follower: a fresh console, cabled again.
    uint64_t leader_heard = g_leader.received;
    run_linked(&g_second_follower);
    check(g_second_follower.frames == g_leader.frames - g_second_follower.joined_at, "the second follower ran in step");
    check(g_second_follower.received + 3 >= g_second_follower.frames, "the second follower heard the leader");
    check(g_leader.received - leader_heard + 3 >= g_second_follower.sent, "the leader heard the second follower");
    check(g_second_follower.late == 0, "the second follower got no message early");

    // Alone again: the leader runs free.
    uint64_t unbounded = g_leader.unbounded_grants;
    for (uint32_t i = 0; i < LEADER_SOLO_FRAMES; i++)
    {
        fake_frame(&g_leader);
    }
    check(g_leader.unbounded_grants > unbounded, "after the follower left, the leader is granted UNBOUNDED again");

    std::printf("leader: sent %llu heard %llu; follower: sent %llu heard %llu; second: sent %llu heard %llu; "
                "advances %llu, waits %llu, steps %llu\n",
                static_cast<unsigned long long>(g_leader.sent), static_cast<unsigned long long>(g_leader.received),
                static_cast<unsigned long long>(g_follower.sent), static_cast<unsigned long long>(g_follower.received),
                static_cast<unsigned long long>(g_second_follower.sent),
                static_cast<unsigned long long>(g_second_follower.received),
                static_cast<unsigned long long>(g_session.stats.advances),
                static_cast<unsigned long long>(g_session.stats.waits),
                static_cast<unsigned long long>(g_session.stats.steps));

    libretro_link_session_console_gone(&g_session, 0);
    libretro_link_session_destroy(&g_session);
    if (g_failures == 0)
    {
        std::printf("link session: all checks passed\n");
        return 0;
    }
    return 1;
}
