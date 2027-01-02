// The link session (libretro_link_session.h): the link interface handed to
// cores, served over link_bus (src/link/, from RetroArch pull request #20167)
// for consoles that run on OS threads of their own.

#include "libretro_link_session.h"

#include <chrono>
#include <cstdio>
#include <cstring>
#include <thread>

#if defined(__x86_64__) || defined(__i386__) || defined(_M_X64) || defined(_M_IX86)
#include <immintrin.h>
#elif defined(_M_ARM64) || defined(_M_ARM)
#include <intrin.h>
#endif

#include "host_log.h"
#include "libretro_host_internal.h"
#include <link_bus.h>

// How long a console spins, waiting for the session's lock or for a peer's
// change, before it lets the OS put it to sleep. Two consoles in step meet
// up to a few thousand times a frame (the Game Boy Color's fast serial port:
// about 1100), and each meeting is a few hundred nanoseconds of the peer's
// work: an OS sleep and wake (tens of microseconds, more on Windows) at every
// one of them halved the frame rate. Past this the peer is likely off its
// CPU (more threads than cores), and spinning on would only take a core.
constexpr int64_t LINK_SPIN_NS = 50000;
// Spin looks between two readings of the clock.
constexpr uint32_t LINK_SPIN_LOOKS_PER_CLOCK = 32;

// ---------------------------------------------------------------------------
// Spinning
// ---------------------------------------------------------------------------

// One look's pause: tells the CPU this is a spin loop (less power, and the
// other hardware thread of the core runs on). No system call, unlike
// std::this_thread::yield. Wasm has no such instruction: a plain loop.
static void spin_pause()
{
#if defined(__x86_64__) || defined(__i386__) || defined(_M_X64) || defined(_M_IX86)
    _mm_pause();
#elif defined(__aarch64__) || defined(__arm__)
    __asm__ __volatile__("yield");
#elif defined(_M_ARM64) || defined(_M_ARM)
    __yield();
#endif
}

static bool spin_over(std::chrono::steady_clock::time_point started)
{
    std::chrono::steady_clock::duration spent = std::chrono::steady_clock::now() - started;
    return std::chrono::duration_cast<std::chrono::nanoseconds>(spent).count() >= LINK_SPIN_NS;
}

// Takes the session's lock: spins on try_lock first, since whoever holds it
// holds it for one bus call, and a contended std::mutex sleeps at once (the
// two consoles' threads ask for it thousands of times a frame).
static void session_lock(LibretroLinkSession* session)
{
    std::chrono::steady_clock::time_point started = std::chrono::steady_clock::now();
    for (uint32_t look = 1;; look++)
    {
        if (session->lock.try_lock())
        {
            return;
        }
        spin_pause();
        if (look % LINK_SPIN_LOOKS_PER_CLOCK == 0 && spin_over(started))
        {
            break;
        }
    }
    session->lock.lock();
}

// ---------------------------------------------------------------------------
// Taking turns (LibretroLinkRun::turns): the leader and one follower, each
// on a thread of its own but one running at a time; a console that would
// wait hands the turn to the other.
// ---------------------------------------------------------------------------

// The leader and the turn follower take turns.
static bool takes_turns(const LibretroLinkSession* session)
{
    return session->run == LibretroLinkRun::turns;
}

// The leader runs here (else the turn follower).
static bool on_leader(const LibretroLinkSession* session)
{
    return std::this_thread::get_id() == session->leader_thread;
}

// turns: waits until it is `side`'s turn (0 the leader, 1 the follower).
// Spins first (LINK_SPIN_NS), as the session's lock does: the other thread
// usually hands it back within microseconds, and a sleep and wake costs more.
static void turn_wait(LibretroLinkSession* session, uint32_t side)
{
    std::chrono::steady_clock::time_point started = std::chrono::steady_clock::now();
    for (uint32_t look = 1;; look++)
    {
        if (session->turn.load(std::memory_order_acquire) == side)
        {
            return;
        }
        spin_pause();
        if (look % LINK_SPIN_LOOKS_PER_CLOCK == 0 && spin_over(started))
        {
            break;
        }
    }
    std::unique_lock<std::mutex> guard(session->turn_lock);
    // Said before the test, so a hand-over after it sees it and notifies.
    session->turn_sleeping[side].store(true, std::memory_order_seq_cst);
    while (session->turn.load(std::memory_order_seq_cst) != side)
    {
        session->turn_changed.wait(guard);
    }
    session->turn_sleeping[side].store(false, std::memory_order_relaxed);
}

// turns: hands the turn to `side`, waking it if it went to sleep.
static void turn_give(LibretroLinkSession* session, uint32_t side)
{
    session->turn.store(side, std::memory_order_seq_cst);
    if (session->turn_sleeping[side].load(std::memory_order_seq_cst))
    {
        {
            std::lock_guard<std::mutex> guard(session->turn_lock);
        }
        session->turn_changed.notify_all();
    }
}

// Runs the other console until it hands the turn back.
static void turn_switch(LibretroLinkSession* session)
{
    uint32_t side = on_leader(session) ? 0 : 1;
    turn_give(session, 1 - side);
    turn_wait(session, side);
}

// turns: the follower's thread. It runs only on its turn, and hands it back
// for good when its entry returns.
static void turns_entry(LibretroLinkSession* session)
{
    turn_wait(session, 1);
    session->turn_entry(session->turn_user);
    session->turn_done = true;
    turn_give(session, 0);
}

// The turn follower hasn't joined yet (still to load, or never run):
// nothing makes the leader wait for it, so the leader gives it a turn at
// its frame end.
static bool turn_follower_waiting(const LibretroLinkSession* session)
{
    return takes_turns(session) && !session->turn_done && !session->consoles[session->turn_console].joined;
}

// ---------------------------------------------------------------------------
// The direct link (EXT_GET_DIRECT_LINK): one console runs at a time, so no
// lock; join and leave change `follower` on its turn.

// The other console of a direct pair, or nullptr while there is none (no
// follower joined, the two not taking turns, or one of the two cores on the
// bus).
static LibretroLinkDirect* direct_other(LibretroLinkDirect* self)
{
    LibretroLinkSession* session = self->session;
    uint32_t follower = session->follower;
    if (!takes_turns(session) || follower == 0 || !session->consoles[follower].joined)
    {
        return nullptr;
    }
    uint32_t other = self->console == 0 ? follower : 0;
    if (self->console != 0 && self->console != follower)
    {
        return nullptr;
    }
    LibretroLinkDirect* direct = &session->direct[other];
    return self->asked && direct->asked ? direct : nullptr;
}

// A console about to wait at a frame edge (wait_for_change): the other may
// run up to where this one stands, whatever it was last told.
static void direct_park(LibretroLinkSession* session)
{
    uint32_t console = on_leader(session) ? 0 : session->follower;
    LibretroLinkDirect* other = direct_other(&session->direct[console]);
    if (other != nullptr && other->allow < session->direct[console].now)
    {
        other->allow = session->direct[console].now;
    }
}

// Both stand at a frame's end: what each was last told it may run up to
// depends on which one ran last, and it decides where the next frame's first
// messages are taken, so each is left where it stands. The same on every
// device of a linked rollback, whichever console leads there.
static void direct_level(LibretroLinkSession* session)
{
    LibretroLinkDirect* other = direct_other(&session->direct[0]);
    if (other != nullptr)
    {
        session->direct[0].allow = session->direct[0].now;
        other->allow = other->now;
    }
}

static uint64_t direct_yield(void* link, uint64_t now, uint64_t peer_until)
{
    LibretroLinkDirect* self = static_cast<LibretroLinkDirect*>(link);
    LibretroLinkDirect* other = direct_other(self);
    self->now = now;
    if (other == nullptr)
    {
        return UINT64_MAX;
    }
    if (other->now >= peer_until)
    {
        return self->allow;
    }
    other->allow = peer_until;
    turn_switch(self->session);
    return self->allow;
}

static void direct_send(void* link, const void* data, size_t len)
{
    LibretroLinkDirect* other = direct_other(static_cast<LibretroLinkDirect*>(link));
    if (other == nullptr || data == nullptr || len == 0)
    {
        return;
    }
    if (other->inbox_count == other->inbox.size() || len > RETRO_LINK_MAX_PAYLOAD)
    {
        if (!other->inbox_drop_told)
        {
            other->inbox_drop_told = true;
            host_log(LogLevel::warning, "Link: a direct message of %zu bytes to console %u dropped (%u waiting)", len,
                     other->console, other->inbox_count);
        }
        return;
    }
    LibretroLinkMessage* message = &other->inbox[(other->inbox_first + other->inbox_count) % other->inbox.size()];
    message->size = static_cast<uint32_t>(len);
    std::memcpy(message->bytes, data, len);
    other->inbox_count++;
}

static size_t direct_recv(void* link, void* data, size_t cap)
{
    LibretroLinkDirect* self = static_cast<LibretroLinkDirect*>(link);
    if (self->inbox_count == 0)
    {
        return 0;
    }
    const LibretroLinkMessage* message = &self->inbox[self->inbox_first];
    self->inbox_first = (self->inbox_first + 1) % LIBRETRO_LINK_DIRECT_INBOX_MAX;
    self->inbox_count--;
    if (message->size > cap || data == nullptr)
    {
        return 0;
    }
    std::memcpy(data, message->bytes, message->size);
    return message->size;   // (its slot is written again only by a later send)
}

static bool direct_peer(void* link)
{
    return direct_other(static_cast<LibretroLinkDirect*>(link)) != nullptr;
}

static uint64_t direct_frame(void* link)
{
    return static_cast<LibretroLinkDirect*>(link)->frame;
}

// A console's direct state, afresh (a join or a leave).
static void direct_reset(LibretroLinkDirect* direct)
{
    direct->now = 0;
    direct->allow = 0;
    direct->inbox_first = 0;
    direct->inbox_count = 0;
    direct->inbox_drop_told = false;
}

// A follower joins or leaves the direct link: both ends start afresh (its
// ticks begin at its first frame; nothing in flight carries over). The
// leader keeps where it stands.
static void direct_fresh_pair(LibretroLinkSession* session, uint32_t follower)
{
    uint64_t leader_now = session->direct[0].now;
    direct_reset(&session->direct[0]);
    session->direct[0].now = leader_now;
    direct_reset(&session->direct[follower]);
}

// ---------------------------------------------------------------------------
// Helpers (under the session's lock)
// ---------------------------------------------------------------------------

// Something a waiting console may be waiting for happened.
static void tell_change(LibretroLinkSession* session)
{
    session->serial.fetch_add(1, std::memory_order_release);
    session->changed.notify_all();
}

// Waits for the next change (tell_change). Spins first with the lock let go
// (LINK_SPIN_NS): a peer on another core usually answers within a
// microsecond, and a sleep and wake costs far more than that. The caller
// tests again.
static void wait_for_change(LibretroLinkSession* session, std::unique_lock<std::mutex>* guard)
{
    // Taking turns: nothing changes until the other console runs, so run it
    // now. Its next wait hands the turn back here.
    if (takes_turns(session))
    {
        guard->unlock();
        direct_park(session);
        turn_switch(session);
        guard->lock();
        return;
    }
    uint64_t seen = session->serial.load(std::memory_order_acquire);
    guard->unlock();
    std::chrono::steady_clock::time_point started = std::chrono::steady_clock::now();
    for (uint32_t look = 1;; look++)
    {
        if (session->serial.load(std::memory_order_acquire) != seen)
        {
            break;
        }
        spin_pause();
        if (look % LINK_SPIN_LOOKS_PER_CLOCK == 0 && spin_over(started))
        {
            break;
        }
    }
    // guard owns nothing now (unlocked above): it takes the mutex over again.
    session_lock(session);
    *guard = std::unique_lock<std::mutex>(session->lock, std::adopt_lock);
    // The serial only moves under the lock, so no change can slip between
    // this test and the wait.
    if (session->serial.load(std::memory_order_acquire) == seen)
    {
        session->changed.wait(*guard);
    }
}

static LibretroLinkPortSeen* port_seen(LibretroLinkConsole* console, uint32_t port, bool add)
{
    for (uint32_t i = 0; i < LIBRETRO_LINK_PORTS_MAX; i++)
    {
        if (console->ports[i].attached && console->ports[i].port == port)
        {
            return &console->ports[i];
        }
    }
    if (!add)
    {
        return nullptr;
    }
    for (uint32_t i = 0; i < LIBRETRO_LINK_PORTS_MAX; i++)
    {
        if (!console->ports[i].attached)
        {
            return &console->ports[i];
        }
    }
    return nullptr;
}

// The cable between the leader's port and a follower's: always from the lower
// number on the bus, so it goes in the same way on two machines
// (libretro_link_session_start_over).
static bool plug(LibretroLinkSession* session, uint32_t leader_port, uint32_t console, uint32_t port)
{
    uint32_t leader = session->bus_numbers[0];
    uint32_t follower = session->bus_numbers[console];
    if (follower < leader)
    {
        return link_bus_cable(session->bus, follower, port, leader, leader_port);
    }
    return link_bus_cable(session->bus, leader, leader_port, follower, port);
}

// A follower joined: each port it attached is cabled to the leader's port
// of the same number and protocol, so every follower on a protocol shares the
// leader's bus (up to the ports' max_ports). A cable already in is refused by
// the bus (fine). The bus starts them hearing each other at their next frame
// edges.
static void cable_matching(LibretroLinkSession* session, uint32_t console)
{
    if (console == 0)
    {
        return;
    }
    LibretroLinkConsole* leader = &session->consoles[0];
    LibretroLinkConsole* follower = &session->consoles[console];
    if (!follower->joined)
    {
        return;
    }
    for (uint32_t i = 0; i < LIBRETRO_LINK_PORTS_MAX; i++)
    {
        const LibretroLinkPortSeen* theirs = &follower->ports[i];
        if (!theirs->attached)
        {
            continue;
        }
        const LibretroLinkPortSeen* ours = port_seen(leader, theirs->port, false);
        if (ours == nullptr || std::strcmp(ours->protocol_id, theirs->protocol_id) != 0)
        {
            continue;
        }
        if (plug(session, ours->port, console, theirs->port))
        {
            host_log(LogLevel::info, "Link: cable plugged, console 0 port %u to console %u port %u (%s)",
                     ours->port, console, theirs->port, theirs->protocol_id);
        }
        else
        {
            host_log(LogLevel::warning, "Link: the bus refused the cable from console 0 port %u to console %u port %u",
                     ours->port, console, theirs->port);
        }
    }
}

static void join_asked(LibretroLinkSession* session);

// Free pace (libretro_link_session.h): the leader's core gives netpacket, and
// neither the bus nor the direct link, which need the frames in step.
static bool free_pace(const LibretroLinkSession* session)
{
    const LibretroLinkConsole* leader = &session->consoles[0];
    return leader->netpacket_given && !leader->interface_given && !session->direct_wanted;
}

bool libretro_link_session_waits(LibretroLinkSession* session, uint32_t console)
{
    session_lock(session);
    std::lock_guard<std::mutex> guard(session->lock, std::adopt_lock);
    const LibretroLinkConsole* leader = &session->consoles[0];
    const LibretroLinkConsole* follower = &session->consoles[console];
    return console > 0 && session->bus != nullptr && !session->released && !free_pace(session) && !leader->in_frame &&
           follower->joined && !follower->in_frame && follower->first_frame == leader->frames_started;
}

// A joined follower hasn't finished the leader's frame `frame` yet.
static bool follower_behind(const LibretroLinkSession* session, uint64_t frame)
{
    for (uint32_t console = 1; console < LIBRETRO_LINK_CONSOLES; console++)
    {
        const LibretroLinkConsole* follower = &session->consoles[console];
        if (follower->joined && follower->first_frame <= frame)
        {
            return true;
        }
    }
    return false;
}

// The follower taking turns is the bus's first console
// (libretro_link_session_start_over) and has joined.
static bool follower_runs_first(const LibretroLinkSession* session)
{
    return takes_turns(session) && session->consoles[session->turn_console].joined &&
           session->bus_numbers[session->turn_console] < session->bus_numbers[0];
}

// Another follower than `console` is joined (0 = none): the one taking
// turns and the direct link pair with.
static uint32_t other_joined(const LibretroLinkSession* session, uint32_t console)
{
    for (uint32_t other = 1; other < LIBRETRO_LINK_CONSOLES; other++)
    {
        if (other != console && session->consoles[other].joined)
        {
            return other;
        }
    }
    return 0;
}

// ---------------------------------------------------------------------------
// The interface handed to cores
// ---------------------------------------------------------------------------
//
// No context pointer: the calling console is the thread's current host
// (set around every call into a core).

static bool caller(LibretroLinkSession** session, uint32_t* console)
{
    LibretroHost* host = libretro_host_current();
    if (host == nullptr || host->link == nullptr || host->link->bus == nullptr)
    {
        return false;
    }
    *session = host->link;
    *console = host->link_console;
    return true;
}

// The console's number on the bus.
static uint32_t on_bus(const LibretroLinkSession* session, uint32_t console)
{
    return session->bus_numbers[console];
}

// The bus's own handle for the one a core was given (LibretroLinkPortSeen);
// nullptr stays one, which the bus answers as a port not attached.
static retro_link_port_t* bus_port(retro_link_port_t* handle)
{
    return handle != nullptr ? reinterpret_cast<LibretroLinkPortSeen*>(handle)->bus_port : nullptr;
}

static retro_link_port_t* RETRO_CALLCONV link_attach(unsigned port, const char* protocol_id, uint64_t clock_rate)
{
    LibretroLinkSession* session = nullptr;
    uint32_t console = 0;
    if (!caller(&session, &console))
    {
        return nullptr;
    }
    session_lock(session);
    std::lock_guard<std::mutex> guard(session->lock, std::adopt_lock);
    LibretroLinkPortSeen* seen = port_seen(&session->consoles[console], port, true);
    retro_link_port_t* handle =
        seen != nullptr ? link_bus_attach(session->bus, on_bus(session, console), port, protocol_id, clock_rate) : nullptr;
    if (handle == nullptr)
    {
        host_log(LogLevel::warning, "Link: console %u could not attach port %u (%s)", console, port,
                 protocol_id != nullptr ? protocol_id : "(null)");
        return nullptr;
    }
    seen->port = port;
    std::snprintf(seen->protocol_id, sizeof(seen->protocol_id), "%s", protocol_id);
    seen->clock_rate = clock_rate;
    seen->bus_port = handle;
    seen->attached = true;
    seen->detached = false;
    host_log(LogLevel::info, "Link: console %u attached port %u (%s, %llu Hz)", console, port,
             protocol_id != nullptr ? protocol_id : "(null)", static_cast<unsigned long long>(clock_rate));
    // The leader's new port takes every joined follower's; a follower's, the leader's.
    for (uint32_t other = 1; other < LIBRETRO_LINK_CONSOLES; other++)
    {
        if ((console == 0 || other == console) && session->consoles[other].joined)
        {
            cable_matching(session, other);
        }
    }
    tell_change(session);
    return reinterpret_cast<retro_link_port_t*>(seen);
}

static void RETRO_CALLCONV link_detach(retro_link_port_t* handle)
{
    LibretroLinkSession* session = nullptr;
    uint32_t console = 0;
    if (!caller(&session, &console))
    {
        return;
    }
    session_lock(session);
    std::lock_guard<std::mutex> guard(session->lock, std::adopt_lock);
    link_bus_detach(session->bus, on_bus(session, console), bus_port(handle));
    if (handle != nullptr)
    {
        reinterpret_cast<LibretroLinkPortSeen*>(handle)->detached = true;
    }
    tell_change(session);
}

static int RETRO_CALLCONV link_peers(retro_link_port_t* handle, unsigned* count)
{
    LibretroLinkSession* session = nullptr;
    uint32_t console = 0;
    if (!caller(&session, &console))
    {
        if (count != nullptr)
        {
            *count = 0;
        }
        return -1;
    }
    session_lock(session);
    std::lock_guard<std::mutex> guard(session->lock, std::adopt_lock);
    return link_bus_peers(session->bus, on_bus(session, console), bus_port(handle), count);
}

static bool RETRO_CALLCONV link_send(retro_link_port_t* handle, uint64_t tick, unsigned to, const void* buf, size_t len)
{
    LibretroLinkSession* session = nullptr;
    uint32_t console = 0;
    if (!caller(&session, &console))
    {
        return false;
    }
    session_lock(session);
    std::lock_guard<std::mutex> guard(session->lock, std::adopt_lock);
    session->stats.sends++;
    bool sent = link_bus_send(session->bus, on_bus(session, console), bus_port(handle), tick, to, buf, len);
    tell_change(session);
    return sent;
}

static bool RETRO_CALLCONV link_recv(retro_link_port_t* handle, uint64_t* tick, unsigned* from, void* buf, size_t* len)
{
    LibretroLinkSession* session = nullptr;
    uint32_t console = 0;
    if (!caller(&session, &console))
    {
        if (len != nullptr)
        {
            *len = 0;
        }
        return false;
    }
    session_lock(session);
    std::lock_guard<std::mutex> guard(session->lock, std::adopt_lock);
    return link_bus_recv(session->bus, on_bus(session, console), bus_port(handle), tick, from, buf, len);
}

// The pointer points into the bus's memory for this port's queue, which only
// this console's own calls change: valid as the header says even with the
// lock let go.
static const void* RETRO_CALLCONV link_peek(retro_link_port_t* handle, uint64_t* tick, unsigned* from, size_t* len)
{
    LibretroLinkSession* session = nullptr;
    uint32_t console = 0;
    if (!caller(&session, &console))
    {
        if (len != nullptr)
        {
            *len = 0;
        }
        return nullptr;
    }
    session_lock(session);
    std::lock_guard<std::mutex> guard(session->lock, std::adopt_lock);
    return link_bus_peek(session->bus, on_bus(session, console), bus_port(handle), tick, from, len);
}

// Publish, then wait until the bus can grant (or is released), then grant.
// The bus decides only from what the consoles published: the wait is for a
// peer to publish more, never for time to pass.
static void RETRO_CALLCONV link_advance_multi(retro_link_wait* const* waits, unsigned count)
{
    // The bus takes its own handles: the core's are put back at the end.
    retro_link_port_t* handles[LIBRETRO_LINK_PORTS_MAX] = {};
    LibretroLinkSession* session = nullptr;
    uint32_t console = 0;
    if (!caller(&session, &console))
    {
        for (unsigned i = 0; i < count; i++)
        {
            waits[i]->grant = RETRO_LINK_UNBOUNDED;
            waits[i]->wake_flags = waits[i]->wake_flags != RETRO_LINK_WAKE_NONE ? RETRO_LINK_WAKE_DETACHED
                                                                                 : RETRO_LINK_WAKE_NONE;
        }
        return;
    }
    session_lock(session);
    std::unique_lock<std::mutex> guard(session->lock, std::adopt_lock);
    session->stats.advances++;
    // A core has no more ports than it could attach.
    count = count > LIBRETRO_LINK_PORTS_MAX ? LIBRETRO_LINK_PORTS_MAX : count;
    for (unsigned i = 0; i < count; i++)
    {
        handles[i] = waits[i]->handle;
        waits[i]->handle = bus_port(handles[i]);
    }
    uint32_t number = on_bus(session, console);
    link_bus_publish(session->bus, number, waits, count);
    tell_change(session);
    if (!session->released && !link_bus_grantable(session->bus, number, waits, count))
    {
        session->stats.waits++;
        while (!session->released && !link_bus_grantable(session->bus, number, waits, count))
        {
            wait_for_change(session, &guard);
        }
    }
    link_bus_grant(session->bus, number, waits, count);
    for (unsigned i = 0; i < count; i++)
    {
        waits[i]->handle = handles[i];
    }
}

static uint64_t RETRO_CALLCONV link_advance(retro_link_port_t* handle, uint64_t local_tick, uint64_t safe_tick,
                                            uint64_t request_tick, uint32_t* wake_flags)
{
    retro_link_wait entry = {};
    entry.handle = handle;
    entry.local_tick = local_tick;
    entry.safe_tick = safe_tick;
    entry.request_tick = request_tick;
    // Any value but NONE asks for reports.
    entry.wake_flags = wake_flags != nullptr ? ~RETRO_LINK_WAKE_NONE : RETRO_LINK_WAKE_NONE;
    retro_link_wait* list[1] = {&entry};
    link_advance_multi(list, 1);
    if (wake_flags != nullptr)
    {
        *wake_flags = entry.wake_flags;
    }
    return entry.grant;
}

// ---------------------------------------------------------------------------
// Session
// ---------------------------------------------------------------------------

bool libretro_link_session_has_follower(LibretroLinkSession* session)
{
    if (session->bus == nullptr)
    {
        return false;
    }
    // Followers' threads write `joined` (join, leave): read it under the lock.
    session_lock(session);
    std::lock_guard<std::mutex> guard(session->lock, std::adopt_lock);
    for (uint32_t console = 1; console < LIBRETRO_LINK_CONSOLES; console++)
    {
        if (session->consoles[console].joined)
        {
            return true;
        }
    }
    return false;
}

bool libretro_link_session_create(LibretroLinkSession* session)
{
    session->bus = link_bus_new(LIBRETRO_LINK_CONSOLES);
    if (session->bus == nullptr)
    {
        host_log(LogLevel::error, "Link: out of memory making the link bus");
        return false;
    }
    session->released = false;
    session->follower = 0;
    for (uint32_t i = 0; i < LIBRETRO_LINK_CONSOLES; i++)
    {
        session->consoles[i] = LibretroLinkConsole{};
        session->bus_numbers[i] = i;
    }
    session->stats = LibretroLinkStats{};
    session->direct_wanted = false;
    for (uint32_t i = 0; i < LIBRETRO_LINK_CONSOLES; i++)
    {
        session->direct[i] = LibretroLinkDirect{};
        session->direct[i].session = session;
        session->direct[i].console = i;
    }
    return true;
}

void libretro_link_session_destroy(LibretroLinkSession* session)
{
    if (session->bus == nullptr)
    {
        return;
    }
    {
        session_lock(session);
        std::lock_guard<std::mutex> guard(session->lock, std::adopt_lock);
        link_bus_release(session->bus);
        session->released = true;
        tell_change(session);
    }
    link_bus_free(session->bus);
    session->bus = nullptr;
}

// The core's port list, for a bus made again (its strings may not outlive the
// call). A port past the ones kept can't be attached then; no core has them.
static void keep_port_list(LibretroLinkConsole* console, const retro_link_port_info* const* ports)
{
    console->listed_count = 0;
    for (uint32_t i = 0; ports != nullptr && ports[i] != nullptr && ports[i]->protocol_id != nullptr &&
                         i < LIBRETRO_LINK_PORTS_MAX; i++)
    {
        LibretroLinkPortListed* listed = &console->listed[i];
        *listed = LibretroLinkPortListed{};
        listed->port = ports[i]->port;
        std::snprintf(listed->protocol_id, sizeof(listed->protocol_id), "%s", ports[i]->protocol_id);
        listed->clock_rate = ports[i]->clock_rate;
        listed->max_ports = ports[i]->max_ports;
        listed->flags = ports[i]->flags;
        listed->idle_ticks = ports[i]->idle_ticks;
        console->listed_count = i + 1;
    }
}

bool libretro_link_session_environment(LibretroLinkSession* session, uint32_t console, retro_link_interface* link)
{
    if (link == nullptr || link->interface_version == 0 || session->bus == nullptr || console >= LIBRETRO_LINK_CONSOLES)
    {
        return false;
    }
    session_lock(session);
    std::lock_guard<std::mutex> guard(session->lock, std::adopt_lock);
    if (link->ports != nullptr && !link_bus_set_ports(session->bus, on_bus(session, console), link->ports))
    {
        host_log(LogLevel::warning, "Link: console %u gave a port list the bus refused", console);
    }
    link_bus_set_flags(session->bus, on_bus(session, console), link->flags);
    session->consoles[console].bus_flags = link->flags;
    keep_port_list(&session->consoles[console], link->ports);
    session->consoles[console].interface_given = true;
    uint32_t max_consoles = 0;
    for (uint32_t i = 0; link->ports != nullptr && link->ports[i] != nullptr; i++)
    {
        uint32_t most = link->ports[i]->max_ports == 0 || link->ports[i]->max_ports > 255u ? 255u
                                                                                        : link->ports[i]->max_ports;
        max_consoles = most > max_consoles ? most : max_consoles;
    }
    session->consoles[console].max_consoles = max_consoles;
    if (link->interface_version > RETRO_LINK_INTERFACE_VERSION)
    {
        link->interface_version = RETRO_LINK_INTERFACE_VERSION;
    }
    link->attach = link_attach;
    link->detach = link_detach;
    link->peers = link_peers;
    link->send_msg = link_send;
    link->recv_msg = link_recv;
    link->advance = link_advance;
    link->advance_multi = link_advance_multi;
    link->peek = link_peek;
    return true;
}

// A follower's frame k waits for the leader's frame k to start
// (first_frame is the leader frame it pairs with); at free pace, for the
// leader's frame k - LIBRETRO_LINK_FREE_LEAD and for its own clock (its
// frame due), past that bound while the leader is inside a frame (its core
// may be waiting there for this one's answer). False when it was told to
// stop, or the bus was released.
static bool wait_leader(LibretroLinkSession* session, uint32_t console, std::unique_lock<std::mutex>* guard)
{
    LibretroLinkConsole* self = &session->consoles[console];
    bool clocked = false;
    for (;;)
    {
        if (self->stop || session->released)
        {
            break;
        }
        bool free = free_pace(session);
        uint64_t lead = free ? LIBRETRO_LINK_FREE_LEAD : 0;
        clocked = free && self->frame_ns != 0;
        bool within = session->consoles[0].frames_started + lead > self->first_frame;
        // Without a clock (no game timing given) only a packet to answer
        // takes it past the bound.
        bool answer = free && session->consoles[0].in_frame &&
                      (clocked || session->netpacket_inbox[console].used > 0);
        if (self->join_asked || (!within && !answer))
        {
            wait_for_change(session, guard);
            continue;
        }
        if (clocked && std::chrono::steady_clock::now() < self->due)
        {
            // Its own clock: a stop or a release wakes it early.
            session->changed.wait_until(*guard, self->due);
            continue;
        }
        break;
    }
    if (clocked && !self->stop && !session->released)
    {
        // The next frame one frame later; after a stall (a long frame, a
        // wait) from now, so it doesn't rush to catch up.
        std::chrono::nanoseconds frame(self->frame_ns);
        std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now();
        self->due = (self->due + frame < now - frame ? now : self->due + frame);
    }
    return !self->stop && !session->released;
}

void libretro_link_session_set_fps(LibretroLinkSession* session, uint32_t console, double fps)
{
    if (session == nullptr || console >= LIBRETRO_LINK_CONSOLES)
    {
        return;
    }
    std::lock_guard<std::mutex> guard(session->lock);
    LibretroLinkConsole* self = &session->consoles[console];
    self->frame_ns = fps > 1.0 && fps < 1000.0 ? static_cast<uint64_t>(1e9 / fps) : 0;
    self->due = std::chrono::steady_clock::now();
}

bool libretro_link_session_wait_leader(LibretroLinkSession* session, uint32_t console)
{
    if (session->bus == nullptr || console == 0 || console >= LIBRETRO_LINK_CONSOLES)
    {
        return true;
    }
    session_lock(session);
    std::unique_lock<std::mutex> guard(session->lock, std::adopt_lock);
    if (!session->consoles[console].joined && !session->consoles[console].join_asked)
    {
        return true;
    }
    return wait_leader(session, console, &guard);
}

bool libretro_link_session_frame_begin(LibretroLinkSession* session, uint32_t console)
{
    if (session->bus == nullptr)
    {
        return true;
    }
    session_lock(session);
    std::unique_lock<std::mutex> guard(session->lock, std::adopt_lock);
    LibretroLinkConsole* self = &session->consoles[console];
    if (console != 0 && (self->joined || self->join_asked) && !wait_leader(session, console, &guard))
    {
        return false;
    }
    // The direct link's frame: the leader's count, which the follower's
    // frame pairs with.
    session->direct[console].frame = console == 0 ? self->frames_started : self->first_frame;
    self->frames_started++;
    self->in_frame = true;
    // The follower is the bus's first console: it runs first, up to where it
    // waits for this one, as the leader does otherwise. The two consoles then
    // take the same turns whichever of them leads.
    if (console == 0 && follower_runs_first(session))
    {
        guard.unlock();
        turn_switch(session);
        guard.lock();
    }
    if (self->interface_given)
    {
        link_bus_frame_start(session->bus, on_bus(session, console));
    }
    tell_change(session);
    return true;
}

void libretro_link_session_frame_end(LibretroLinkSession* session, uint32_t console)
{
    if (session->bus == nullptr)
    {
        return;
    }
    session_lock(session);
    std::unique_lock<std::mutex> guard(session->lock, std::adopt_lock);
    LibretroLinkConsole* self = &session->consoles[console];
    self->in_frame = false;
    if (self->interface_given)
    {
        link_bus_frame_end(session->bus, on_bus(session, console));
    }
    if (console != 0)
    {
        self->first_frame++;   // the next leader frame it pairs with
        tell_change(session);
        return;
    }
    tell_change(session);
    // A turn follower not joined yet runs only when given a turn: here it
    // loads, asks to join (joined at this frame's end) and stops at its first
    // frame start.
    if (turn_follower_waiting(session))
    {
        guard.unlock();
        turn_switch(session);
        guard.lock();
    }
    // The leader's frame f ends once every follower has finished its frame f
    // too (first_frame moved past f), so all stand at an edge when the step
    // ends. At free pace it never waits.
    uint64_t frame = self->frames_started - 1;
    while (!session->released && !free_pace(session) && follower_behind(session, frame))
    {
        wait_for_change(session, &guard);
    }
    direct_level(session);
    link_bus_step_end(session->bus);
    // The bus's list of what was sent, for a frontend that shows it: nobody
    // here reads it, and it grew with every message.
    link_bus_journal_reset(session->bus);
    session->stats.steps++;
    join_asked(session);
    tell_change(session);
}

LibretroLinkLeaderInfo libretro_link_session_leader_info(LibretroLinkSession* session)
{
    LibretroLinkLeaderInfo info = {};
    if (session->bus == nullptr)
    {
        return info;
    }
    session_lock(session);
    std::lock_guard<std::mutex> guard(session->lock, std::adopt_lock);
    const LibretroLinkConsole* leader = &session->consoles[0];
    info.interface_given = leader->interface_given;
    info.netpacket_given = leader->netpacket_given;
    info.max_consoles = leader->max_consoles;
    for (uint32_t i = 0; i < LIBRETRO_LINK_PORTS_MAX; i++)
    {
        if (leader->ports[i].attached)
        {
            std::memcpy(info.protocol_id, leader->ports[i].protocol_id, sizeof(info.protocol_id));
            break;
        }
    }
    return info;
}

void libretro_link_session_link_wanted(LibretroLinkSession* session, uint32_t console)
{
    if (console == 0)
    {
        session->wanted.fetch_add(1, std::memory_order_relaxed);
    }
}

uint64_t libretro_link_session_wanted(const LibretroLinkSession* session)
{
    return session->wanted.load(std::memory_order_relaxed);
}

void libretro_link_session_renumbered(LibretroLinkSession* session, uint32_t console)
{
    if (session->bus == nullptr)
    {
        return;
    }
    session_lock(session);
    std::lock_guard<std::mutex> guard(session->lock, std::adopt_lock);
    if (session->consoles[console].interface_given)
    {
        link_bus_renumbered(session->bus, on_bus(session, console));
        tell_change(session);
    }
}

void libretro_link_session_console_gone(LibretroLinkSession* session, uint32_t console)
{
    if (session->bus == nullptr)
    {
        return;
    }
    session_lock(session);
    std::lock_guard<std::mutex> guard(session->lock, std::adopt_lock);
    LibretroLinkConsole* self = &session->consoles[console];
    // Its cables come out first (at its edge: its game just ended), so the
    // next follower's cable fits a two-port bus again.
    for (uint32_t i = 0; i < LIBRETRO_LINK_PORTS_MAX; i++)
    {
        if (self->ports[i].attached && !link_bus_uncable(session->bus, on_bus(session, console), self->ports[i].port))
        {
            host_log(LogLevel::debug, "Link: console %u port %u: no cable taken out", console, self->ports[i].port);
        }
    }
    if (self->interface_given)
    {
        link_bus_console_gone(session->bus, on_bus(session, console));
    }
    for (uint32_t i = 0; i < LIBRETRO_LINK_PORTS_MAX; i++)
    {
        self->ports[i] = LibretroLinkPortSeen{};
    }
    // The next core decides afresh whether it takes the direct link.
    session->direct[console].asked = false;
    if (console == 0)
    {
        session->direct_wanted = false;
    }
    tell_change(session);
}

void libretro_link_session_core_gone(LibretroLinkSession* session, uint32_t console)
{
    if (session->bus == nullptr || console >= LIBRETRO_LINK_CONSOLES)
    {
        return;
    }
    session_lock(session);
    std::lock_guard<std::mutex> guard(session->lock, std::adopt_lock);
    session->consoles[console].interface_given = false;
    session->consoles[console].max_consoles = 0;
}

// Another console than `console` is taken (new_follower gave it and
// finish_console hasn't freed it yet).
static bool other_taken(const LibretroLinkSession* session, uint32_t console)
{
    for (uint32_t other = 1; other < LIBRETRO_LINK_CONSOLES; other++)
    {
        if (other != console && session->consoles[other].taken)
        {
            return true;
        }
    }
    return false;
}

uint32_t libretro_link_session_new_follower(LibretroLinkSession* session)
{
    session_lock(session);
    std::lock_guard<std::mutex> guard(session->lock, std::adopt_lock);
    if (session->bus == nullptr)
    {
        return 0;
    }
    // Several followers only on threads: taking turns and the direct link
    // pair the leader with one, counted from new_follower on (not from its
    // join: two asked before the first joins would both pass).
    bool one_only = session->direct_wanted || takes_turns(session);
    if (one_only && other_taken(session, 0))
    {
        return 0;
    }
    // The lowest free console. A freed one is used again: its run unloaded its
    // game (its ports left the bus, as the leader's do between two games) and
    // finish_console waited for it.
    for (uint32_t console = 1; console < LIBRETRO_LINK_CONSOLES; console++)
    {
        if (!session->consoles[console].taken)
        {
            session->consoles[console] = LibretroLinkConsole{};
            session->consoles[console].taken = true;
            return console;
        }
    }
    return 0;
}

void libretro_link_session_join(LibretroLinkSession* session, uint32_t console)
{
    if (session->bus == nullptr || console == 0)
    {
        return;
    }
    session_lock(session);
    std::lock_guard<std::mutex> guard(session->lock, std::adopt_lock);
    // Asked only: the leader joins it at its next frame end, where every
    // console stands at an edge (join_asked). Cabled here, inside the
    // leader's frame, it could be a peer of a follower inside its first frame,
    // whose frame edge the bus doesn't know until that frame's end: the bus
    // held that follower's grant for this one, which waited for the leader's
    // next frame, which waited for that follower. A deadlock.
    session->consoles[console].join_asked = true;
    tell_change(session);
}

// At the leader's frame end, every console at an edge: each follower that
// asked joins from the leader's next frame on (the bus places it at this
// edge, where its cable goes in).
static void join_asked(LibretroLinkSession* session)
{
    for (uint32_t console = 1; console < LIBRETRO_LINK_CONSOLES; console++)
    {
        LibretroLinkConsole* self = &session->consoles[console];
        if (!self->join_asked)
        {
            continue;
        }
        self->join_asked = false;
        self->first_frame = session->consoles[0].frames_started;
        self->joined = true;
        session->follower = console;
        direct_fresh_pair(session, console);
        cable_matching(session, console);
        host_log(LogLevel::info, "Link: console %u joined at the leader's frame %llu", console,
                 static_cast<unsigned long long>(self->first_frame));
    }
}

void libretro_link_session_leave(LibretroLinkSession* session, uint32_t console)
{
    session_lock(session);
    std::lock_guard<std::mutex> guard(session->lock, std::adopt_lock);
    LibretroLinkConsole* self = &session->consoles[console];
    self->joined = false;
    self->join_asked = false;
    if (session->follower == console)
    {
        session->follower = other_joined(session, console);
    }
    self->interface_given = false;
    direct_fresh_pair(session, console);
    session->direct[console].asked = false;
    tell_change(session);
}

bool libretro_link_session_start_console(LibretroLinkSession* session, uint32_t console, LibretroLinkRun run,
                                         void (*entry)(void* user), void* user)
{
    if (console == 0 || console >= LIBRETRO_LINK_CONSOLES || !session->consoles[console].taken ||
        session->threads[console].joinable() || (takes_turns(session) && session->turn_console == console))
    {
        host_log(LogLevel::error, "Link: console %u can't start (not given, or already running)", console);
        return false;
    }
    if (run == LibretroLinkRun::turns && (takes_turns(session) || other_taken(session, console)))
    {
        host_log(LogLevel::error, "Link: console %u can't take turns beside another console", console);
        return false;
    }
    if (run == LibretroLinkRun::turns)
    {
        session->turn_entry = entry;
        session->turn_user = user;
        session->turn_console = console;
        session->turn_done = false;
        session->leader_thread = std::this_thread::get_id();
        session->turn.store(0, std::memory_order_seq_cst);
        session->turn_sleeping[0].store(false);
        session->turn_sleeping[1].store(false);
        session->run = LibretroLinkRun::turns;
        session->threads[console] = std::thread(turns_entry, session);
        return true;
    }
    session->threads[console] = std::thread(entry, user);
    return true;
}

void libretro_link_session_stop_console(LibretroLinkSession* session, uint32_t console)
{
    if (console == 0 || console >= LIBRETRO_LINK_CONSOLES)
    {
        return;
    }
    session_lock(session);
    std::lock_guard<std::mutex> guard(session->lock, std::adopt_lock);
    session->consoles[console].stop = true;
    tell_change(session);
}

static bool replace_bus(LibretroLinkSession* session, uint32_t leader_number, uint32_t console, uint32_t number);

// start_over gave the two consoles each other's numbers (the player's console
// as the bus's second). Once the leader is alone, each has its own again, on a
// new bus: the next follower finds the leader first, as always. Under the lock.
static void own_numbers(LibretroLinkSession* session)
{
    bool own = true;
    bool alone = true;
    for (uint32_t i = 0; i < LIBRETRO_LINK_CONSOLES; i++)
    {
        own = own && session->bus_numbers[i] == i;
        alone = alone && (i == 0 || !session->consoles[i].taken);
    }
    if (own || !alone || session->bus == nullptr)
    {
        return;
    }
    if (!replace_bus(session, 0, 0, 0))
    {
        host_log(LogLevel::warning, "Link: the console keeps its number on the cable (no memory, or a port was refused)");
    }
}

void libretro_link_session_finish_console(LibretroLinkSession* session, uint32_t console)
{
    if (console == 0 || console >= LIBRETRO_LINK_CONSOLES)
    {
        return;
    }
    if (takes_turns(session) && session->turn_console == console)
    {
        libretro_link_session_stop_console(session, console);
        // It stops at its next frame start (or right after its load, if it
        // never had a turn), unloads and returns.
        while (!session->turn_done)
        {
            turn_switch(session);
        }
        if (session->threads[console].joinable())
        {
            session->threads[console].join();   // its entry returned
        }
        session->turn_console = 0;
        session->run = LibretroLinkRun::thread;   // nothing left to switch to
    }
    if (session->threads[console].joinable())
    {
        libretro_link_session_stop_console(session, console);
        session->threads[console].join();
    }
    // Its run is over (or never started): the console is free again.
    session_lock(session);
    std::lock_guard<std::mutex> guard(session->lock, std::adopt_lock);
    session->consoles[console].taken = false;
    own_numbers(session);
}

bool libretro_link_session_direct(LibretroLinkSession* session, uint32_t console, retro_ext_direct_link* link)
{
    if (link == nullptr || console >= LIBRETRO_LINK_CONSOLES)
    {
        return false;
    }
    LibretroLinkDirect* direct = &session->direct[console];
    direct->asked = true;
    direct->inbox.resize(LIBRETRO_LINK_DIRECT_INBOX_MAX);   // once: a later core finds it made
    if (console == 0)
    {
        session->direct_wanted = true;
    }
    link->link = direct;
    link->yield = direct_yield;
    link->send = direct_send;
    link->recv = direct_recv;
    link->peer = direct_peer;
    link->frame = direct_frame;
    host_log(LogLevel::info, "Link: console %u takes the direct link (%s)", console,
             link->protocol != nullptr ? link->protocol : "no protocol");
    return true;
}

LibretroLinkRun libretro_link_session_follower_run(const LibretroLinkSession* session)
{
    return session->direct_wanted ? LibretroLinkRun::turns : LibretroLinkRun::thread;
}

// ---------------------------------------------------------------------------
// The consoles' state together (libretro_link_session.h)
// ---------------------------------------------------------------------------

// Under the lock.
static bool at_edge(const LibretroLinkSession* session)
{
    if (session->bus == nullptr || session->released || !takes_turns(session) || session->turn_done)
    {
        return false;
    }
    const LibretroLinkConsole* follower = &session->consoles[session->turn_console];
    return follower->joined && !follower->in_frame && !session->consoles[0].in_frame &&
           follower->first_frame == session->consoles[0].frames_started;
}

bool libretro_link_session_at_edge(LibretroLinkSession* session)
{
    session_lock(session);
    std::lock_guard<std::mutex> guard(session->lock, std::adopt_lock);
    return at_edge(session);
}

// Gives `bus` what a console's core gave the old one: its port list, its
// flags and its attached ports. The new handles go to `handles`, a slot for
// each of its ports, so the session keeps the old ones if anything fails.
static bool give_ports(link_bus* bus, uint32_t number, const LibretroLinkConsole* console, retro_link_port_t** handles)
{
    if (!console->interface_given)
    {
        return true;   // its core uses the direct link, or none
    }
    retro_link_port_info infos[LIBRETRO_LINK_PORTS_MAX] = {};
    const retro_link_port_info* list[LIBRETRO_LINK_PORTS_MAX + 1] = {};
    for (uint32_t i = 0; i < console->listed_count; i++)
    {
        const LibretroLinkPortListed* listed = &console->listed[i];
        infos[i].port = listed->port;
        infos[i].protocol_id = listed->protocol_id;
        infos[i].clock_rate = listed->clock_rate;
        infos[i].max_ports = listed->max_ports;
        infos[i].flags = listed->flags;
        infos[i].idle_ticks = listed->idle_ticks;
        list[i] = &infos[i];
    }
    if (console->listed_count > 0 && !link_bus_set_ports(bus, number, list))
    {
        return false;
    }
    link_bus_set_flags(bus, number, console->bus_flags);
    for (uint32_t i = 0; i < LIBRETRO_LINK_PORTS_MAX; i++)
    {
        const LibretroLinkPortSeen* seen = &console->ports[i];
        if (!seen->attached)
        {
            continue;
        }
        handles[i] = link_bus_attach(bus, number, seen->port, seen->protocol_id, seen->clock_rate);
        if (handles[i] == nullptr)
        {
            return false;
        }
        if (seen->detached)
        {
            link_bus_detach(bus, number, handles[i]);
        }
    }
    return true;
}

// A new bus with the leader on it as `leader_number` and `console` (0: nobody
// else) as `number`, each with what its core gave the old one. Every other
// number stays a console's own. False (the old bus stays) if the new one
// can't be made. Under the lock, no console in a frame.
static bool replace_bus(LibretroLinkSession* session, uint32_t leader_number, uint32_t console, uint32_t number)
{
    link_bus* bus = link_bus_new(LIBRETRO_LINK_CONSOLES);
    uint32_t count = console != 0 ? 2 : 1;
    uint32_t numbers[2] = {leader_number, number};
    LibretroLinkConsole* consoles[2] = {&session->consoles[0], &session->consoles[console]};
    retro_link_port_t* handles[2][LIBRETRO_LINK_PORTS_MAX] = {};
    bool ok = bus != nullptr;
    // The bus's first console first, so its records are made in one order.
    uint32_t first = count == 2 && number < leader_number ? 1 : 0;
    for (uint32_t i = 0; i < count && ok; i++)
    {
        uint32_t which = i == 0 ? first : 1 - first;
        ok = give_ports(bus, numbers[which], consoles[which], handles[which]);
    }
    if (!ok)
    {
        link_bus_free(bus);
        return false;
    }
    link_bus_free(session->bus);
    session->bus = bus;
    for (uint32_t i = 0; i < LIBRETRO_LINK_CONSOLES; i++)
    {
        session->bus_numbers[i] = i;
    }
    session->bus_numbers[0] = leader_number;
    if (console != 0)
    {
        session->bus_numbers[console] = number;
        if (console != 1)
        {
            session->bus_numbers[1] = console;   // the number the follower left free
        }
    }
    for (uint32_t which = 0; which < count; which++)
    {
        for (uint32_t i = 0; i < LIBRETRO_LINK_PORTS_MAX; i++)
        {
            consoles[which]->ports[i].bus_port = handles[which][i];
        }
    }
    return true;
}

bool libretro_link_session_start_over(LibretroLinkSession* session, bool follower_first)
{
    session_lock(session);
    std::lock_guard<std::mutex> guard(session->lock, std::adopt_lock);
    if (!at_edge(session))
    {
        host_log(LogLevel::error, "Link: the consoles can't start over (not two at a frame edge, taking turns)");
        return false;
    }
    uint32_t console = session->turn_console;
    if (!replace_bus(session, follower_first ? 1 : 0, console, follower_first ? 0 : 1))
    {
        host_log(LogLevel::error, "Link: the consoles can't start over (the bus refused a port, or no memory)");
        return false;
    }
    LibretroLinkConsole* pair[2] = {&session->consoles[0], &session->consoles[console]};
    for (uint32_t which = 0; which < 2; which++)
    {
        pair[which]->frames_started = 0;
        pair[which]->first_frame = 0;
    }
    direct_fresh_pair(session, console);
    session->direct[0].now = 0;
    cable_matching(session, console);
    link_bus_step_end(session->bus);
    return true;
}

// A state, in little endian: STATE_MAGIC, the leader's frame count (64 bits),
// the bus's size (32 bits) and its blob, then the direct link for each
// console, the bus's first one first: where it stands and how far it may run
// (64 bits each), the messages waiting (32 bits) and each one's size (32 bits)
// and bytes.
constexpr uint32_t STATE_MAGIC = 0x314B4E4Cu;   // "LNK1"
constexpr size_t   STATE_HEADER = 4 + 8 + 4;
constexpr size_t   STATE_DIRECT = 8 + 8 + 4;

static void put_bytes(uint8_t* out, size_t* at, uint64_t value, uint32_t bytes)
{
    for (uint32_t i = 0; i < bytes; i++)
    {
        out[*at + i] = static_cast<uint8_t>(value >> (8 * i));
    }
    *at += bytes;
}

static uint64_t get_bytes(const uint8_t* data, size_t* at, uint32_t bytes)
{
    uint64_t value = 0;
    for (uint32_t i = 0; i < bytes; i++)
    {
        value |= static_cast<uint64_t>(data[*at + i]) << (8 * i);
    }
    *at += bytes;
    return value;
}

static size_t direct_state_size(const LibretroLinkDirect* direct)
{
    size_t size = STATE_DIRECT;
    for (uint32_t i = 0; i < direct->inbox_count; i++)
    {
        size += 4 + direct->inbox[(direct->inbox_first + i) % direct->inbox.size()].size;
    }
    return size;
}

static size_t state_size(const LibretroLinkSession* session)
{
    return STATE_HEADER + link_bus_save_size(session->bus) + direct_state_size(&session->direct[0]) +
           direct_state_size(&session->direct[session->turn_console]);
}

// The direct link's two ends, the bus's first console first: a state has them
// in the same order whichever console leads on the device that saved it.
static void direct_in_order(LibretroLinkSession* session, LibretroLinkDirect* pair[2])
{
    uint32_t other = session->turn_console;
    bool leads = session->bus_numbers[0] < session->bus_numbers[other];
    pair[leads ? 0 : 1] = &session->direct[0];
    pair[leads ? 1 : 0] = &session->direct[other];
}

bool libretro_link_session_save_state(LibretroLinkSession* session, uint8_t* data, size_t size, size_t* written)
{
    session_lock(session);
    std::lock_guard<std::mutex> guard(session->lock, std::adopt_lock);
    if (!at_edge(session) || state_size(session) > size)
    {
        return false;
    }
    size_t at = 0;
    size_t bus_size = link_bus_save_size(session->bus);
    put_bytes(data, &at, STATE_MAGIC, 4);
    put_bytes(data, &at, session->consoles[0].frames_started, 8);
    put_bytes(data, &at, bus_size, 4);
    if (!link_bus_save(session->bus, data + at, bus_size))
    {
        return false;
    }
    at += bus_size;
    LibretroLinkDirect* pair[2] = {};
    direct_in_order(session, pair);
    for (uint32_t which = 0; which < 2; which++)
    {
        const LibretroLinkDirect* direct = pair[which];
        put_bytes(data, &at, direct->now, 8);
        put_bytes(data, &at, direct->allow, 8);
        put_bytes(data, &at, direct->inbox_count, 4);
        for (uint32_t i = 0; i < direct->inbox_count; i++)
        {
            const LibretroLinkMessage* message = &direct->inbox[(direct->inbox_first + i) % direct->inbox.size()];
            put_bytes(data, &at, message->size, 4);
            std::memcpy(data + at, message->bytes, message->size);
            at += message->size;
        }
    }
    *written = at;
    return true;
}

// One console's direct link in a state, read into `direct`, or only checked
// (`direct` nullptr, `room` the messages it can hold).
static bool read_direct(const uint8_t* data, size_t size, size_t* at, size_t room, LibretroLinkDirect* direct)
{
    if (size - *at < STATE_DIRECT)
    {
        return false;
    }
    uint64_t now = get_bytes(data, at, 8);
    uint64_t allow = get_bytes(data, at, 8);
    uint32_t count = static_cast<uint32_t>(get_bytes(data, at, 4));
    if (count > room)
    {
        return false;
    }
    if (direct != nullptr)
    {
        direct->now = now;
        direct->allow = allow;
        direct->inbox_first = 0;
        direct->inbox_count = count;
    }
    for (uint32_t i = 0; i < count; i++)
    {
        if (size - *at < 4)
        {
            return false;
        }
        size_t bytes = static_cast<size_t>(get_bytes(data, at, 4));
        if (bytes > RETRO_LINK_MAX_PAYLOAD || bytes > size - *at)
        {
            return false;
        }
        if (direct != nullptr)
        {
            direct->inbox[i].size = static_cast<uint32_t>(bytes);
            std::memcpy(direct->inbox[i].bytes, data + *at, bytes);
        }
        *at += bytes;
    }
    return true;
}

bool libretro_link_session_load_state(LibretroLinkSession* session, const uint8_t* data, size_t size)
{
    session_lock(session);
    std::lock_guard<std::mutex> guard(session->lock, std::adopt_lock);
    size_t at = 0;
    if (!at_edge(session) || size < STATE_HEADER || get_bytes(data, &at, 4) != STATE_MAGIC)
    {
        host_log(LogLevel::error, "Link: a state of the cable not loaded (%zu bytes)", size);
        return false;
    }
    uint64_t frame = get_bytes(data, &at, 8);
    size_t bus_size = static_cast<size_t>(get_bytes(data, &at, 4));
    size_t direct_at = at + bus_size;
    LibretroLinkDirect* pair[2] = {};
    direct_in_order(session, pair);
    // Everything is checked before anything changes; the bus checks its own.
    size_t check = direct_at;
    if (bus_size > size - at || !read_direct(data, size, &check, pair[0]->inbox.size(), nullptr) ||
        !read_direct(data, size, &check, pair[1]->inbox.size(), nullptr) || check != size ||
        !link_bus_load(session->bus, data + at, bus_size))
    {
        host_log(LogLevel::error, "Link: a state of the cable is malformed or another pair's (%zu bytes)", size);
        return false;
    }
    read_direct(data, size, &direct_at, pair[0]->inbox.size(), pair[0]);
    read_direct(data, size, &direct_at, pair[1]->inbox.size(), pair[1]);
    session->consoles[0].frames_started = frame;
    session->consoles[session->turn_console].first_frame = frame;
    return true;
}
