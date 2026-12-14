// The link session (libretro_link_session.h): the link interface handed to
// cores, served over link_bus (src/link/, from RetroArch pull request #20167)
// for consoles that run on OS threads of their own. PROOF OF CONCEPT.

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

#if HOST_LIBRETRO_FIBERS
#include <libco.h>
#endif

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
// Taking turns (LibretroLinkRun::fiber and ::turns): one console runs at a
// time, and a console that would wait hands the turn to the other.
// ---------------------------------------------------------------------------

#if HOST_LIBRETRO_FIBERS

// The follower's stack: a std::thread's default on Linux, since its core
// runs on it as it would on a thread.
constexpr unsigned int LINK_FIBER_STACK = 8u * 1024u * 1024u;

// libco's entry takes no argument: the session whose follower starts. Set
// when the fiber is made, read once by the fiber when it first runs (one
// session per process, one follower at a time).
static LibretroLinkSession* g_fiber_starting = nullptr;

// Switches to the other console's fiber: the leader's to the follower's and
// back. The current host goes with it, because each is switched out from
// inside its own core.
static void fiber_switch_now(LibretroLinkSession* session)
{
    cothread_t self = co_active();
    cothread_t other = self == session->leader_fiber ? session->follower_fiber : session->leader_fiber;
    LibretroHost* current = libretro_host_swap_current(nullptr);
    co_switch(other);
    libretro_host_swap_current(current);
}

static void fiber_entry()
{
    LibretroLinkSession* session = g_fiber_starting;
    g_fiber_starting = nullptr;
    session->follower_entry(session->follower_user);
    session->follower_done = true;
    // A cothread's entry must never return: back to the leader, which deletes it.
    for (;;)
    {
        co_switch(session->leader_fiber);
    }
}

#endif

// The consoles take turns (a fiber each, or a thread each with one turn).
static bool takes_turns(const LibretroLinkSession* session)
{
    return session->run == LibretroLinkRun::fiber || session->run == LibretroLinkRun::turns;
}

// The leader runs here (else the follower).
static bool on_leader(const LibretroLinkSession* session)
{
#if HOST_LIBRETRO_FIBERS
    if (session->run == LibretroLinkRun::fiber)
    {
        return co_active() == session->leader_fiber;
    }
#endif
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
static void fiber_switch(LibretroLinkSession* session)
{
#if HOST_LIBRETRO_FIBERS
    if (session->run == LibretroLinkRun::fiber)
    {
        fiber_switch_now(session);
        return;
    }
#endif
    uint32_t side = on_leader(session) ? 0 : 1;
    turn_give(session, 1 - side);
    turn_wait(session, side);
}

// turns: the follower's thread. It runs only on its turn, and hands it back
// for good when its entry returns.
static void turns_entry(LibretroLinkSession* session)
{
    turn_wait(session, 1);
    session->follower_entry(session->follower_user);
    session->follower_done = true;
    turn_give(session, 0);
}

// A follower that takes turns and hasn't joined yet (still to load, or never
// run): nothing makes the leader wait for it, so the leader gives it a turn
// at its frame end.
static bool fiber_wants_turn(const LibretroLinkSession* session)
{
    return takes_turns(session) && session->follower_running && !session->follower_done && session->follower == 0;
}

// ---------------------------------------------------------------------------
// The direct link (EXT_GET_DIRECT_LINK): one console runs at a time, so no
// lock; join and leave change `follower` on its turn.

// The other console of a direct pair, or nullptr while there is none (no
// follower joined, not on a fiber, or one of the two cores on the bus).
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
    self->bound = peer_until > now ? peer_until - now : 0;
    fiber_switch(self->session);
    return self->allow;
}

static void direct_send(void* link, const void* data, size_t len)
{
    LibretroLinkDirect* other = direct_other(static_cast<LibretroLinkDirect*>(link));
    if (other == nullptr || data == nullptr || len == 0)
    {
        return;
    }
    const uint8_t* bytes = static_cast<const uint8_t*>(data);
    other->inbox.emplace_back(bytes, bytes + len);
}

static size_t direct_recv(void* link, void* data, size_t cap)
{
    LibretroLinkDirect* self = static_cast<LibretroLinkDirect*>(link);
    if (self->inbox.empty())
    {
        return 0;
    }
    std::vector<uint8_t> message = std::move(self->inbox.front());
    self->inbox.pop_front();
    if (message.size() > cap || data == nullptr)
    {
        return 0;
    }
    std::memcpy(data, message.data(), message.size());
    return message.size();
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
    direct->bound = 0;
    direct->inbox.clear();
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
    // now. Its next wait switches back here.
    if (takes_turns(session))
    {
        guard->unlock();
        direct_park(session);
        fiber_switch(session);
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

// The follower joined: each port it attached is cabled to the leader's port
// of the same number and protocol. A cable already in is refused by the bus
// (fine). The bus starts both hearing each other at their next frame edges.
static void cable_matching(LibretroLinkSession* session)
{
    if (session->follower == 0)
    {
        return;
    }
    LibretroLinkConsole* leader = &session->consoles[0];
    LibretroLinkConsole* follower = &session->consoles[session->follower];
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
        if (link_bus_cable(session->bus, 0, ours->port, session->follower, theirs->port))
        {
            host_log(LogLevel::info, "Link: cable plugged, console 0 port %u to console %u port %u (%s)",
                     ours->port, session->follower, theirs->port, theirs->protocol_id);
        }
        else
        {
            host_log(LogLevel::warning, "Link: the bus refused the cable from console 0 port %u to console %u port %u",
                     ours->port, session->follower, theirs->port);
        }
    }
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
    retro_link_port_t* handle = link_bus_attach(session->bus, console, port, protocol_id, clock_rate);
    if (handle == nullptr)
    {
        host_log(LogLevel::warning, "Link: console %u could not attach port %u (%s)", console, port,
                 protocol_id != nullptr ? protocol_id : "(null)");
        return nullptr;
    }
    LibretroLinkPortSeen* seen = port_seen(&session->consoles[console], port, true);
    if (seen != nullptr && protocol_id != nullptr)
    {
        seen->port = port;
        std::snprintf(seen->protocol_id, sizeof(seen->protocol_id), "%s", protocol_id);
        seen->attached = true;
    }
    host_log(LogLevel::info, "Link: console %u attached port %u (%s, %llu Hz)", console, port,
             protocol_id != nullptr ? protocol_id : "(null)", static_cast<unsigned long long>(clock_rate));
    cable_matching(session);
    tell_change(session);
    return handle;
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
    link_bus_detach(session->bus, console, handle);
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
    return link_bus_peers(session->bus, console, handle, count);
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
    bool sent = link_bus_send(session->bus, console, handle, tick, to, buf, len);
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
    return link_bus_recv(session->bus, console, handle, tick, from, buf, len);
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
    return link_bus_peek(session->bus, console, handle, tick, from, len);
}

// Publish, then wait until the bus can grant (or is released), then grant.
// The bus decides only from what the consoles published: the wait is for a
// peer to publish more, never for time to pass.
static void RETRO_CALLCONV link_advance_multi(retro_link_wait* const* waits, unsigned count)
{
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
    link_bus_publish(session->bus, console, waits, count);
    tell_change(session);
    if (!session->released && !link_bus_grantable(session->bus, console, waits, count))
    {
        session->stats.waits++;
        while (!session->released && !link_bus_grantable(session->bus, console, waits, count))
        {
            wait_for_change(session, &guard);
        }
    }
    link_bus_grant(session->bus, console, waits, count);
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

bool libretro_link_session_has_follower(const LibretroLinkSession* session)
{
    return session->follower_running;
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
    session->stop_follower = false;
    session->follower = 0;
    session->next_console = 1;
    for (uint32_t i = 0; i < LIBRETRO_LINK_CONSOLES; i++)
    {
        session->consoles[i] = LibretroLinkConsole{};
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

bool libretro_link_session_environment(LibretroLinkSession* session, uint32_t console, retro_link_interface* link)
{
    if (link == nullptr || link->interface_version == 0 || session->bus == nullptr || console >= LIBRETRO_LINK_CONSOLES)
    {
        return false;
    }
    session_lock(session);
    std::lock_guard<std::mutex> guard(session->lock, std::adopt_lock);
    if (link->ports != nullptr && !link_bus_set_ports(session->bus, console, link->ports))
    {
        host_log(LogLevel::warning, "Link: console %u gave a port list the bus refused", console);
    }
    link_bus_set_flags(session->bus, console, link->flags);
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

bool libretro_link_session_frame_begin(LibretroLinkSession* session, uint32_t console)
{
    if (session->bus == nullptr)
    {
        return true;
    }
    session_lock(session);
    std::unique_lock<std::mutex> guard(session->lock, std::adopt_lock);
    LibretroLinkConsole* self = &session->consoles[console];
    if (console != 0 && self->joined)
    {
        // The follower's frame k waits for the leader's frame k to start.
        // self->first_frame is the leader frame this one pairs with.
        while (!session->stop_follower && !session->released &&
               session->consoles[0].frames_started <= self->first_frame)
        {
            wait_for_change(session, &guard);
        }
        if (session->stop_follower || session->released)
        {
            return false;
        }
    }
    if (self->interface_given)
    {
        link_bus_frame_start(session->bus, console);
    }
    // The direct link's frame: the leader's count, which the follower's
    // frame pairs with.
    session->direct[console].frame = console == 0 ? self->frames_started : self->first_frame;
    self->in_frame = true;
    self->frames_started++;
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
    if (self->interface_given)
    {
        link_bus_frame_end(session->bus, console);
    }
    self->in_frame = false;
    self->frames_done++;
    if (console != 0)
    {
        self->first_frame++;   // the next leader frame it pairs with
        tell_change(session);
        return;
    }
    tell_change(session);
    // A follower taking turns, not joined yet, runs only when given a turn:
    // here it loads, joins (pairing with the leader's next frame) and stops
    // at its first frame start.
    if (fiber_wants_turn(session))
    {
        guard.unlock();
        fiber_switch(session);
        guard.lock();
    }
    // The leader's frame f ends once the follower has finished its frame f
    // too (first_frame moved past f), so both stand at an edge when the
    // step ends.
    uint64_t frame = self->frames_started - 1;
    LibretroLinkConsole* follower = &session->consoles[session->follower];
    while (!session->released && session->follower != 0 && follower->joined && follower->first_frame <= frame)
    {
        wait_for_change(session, &guard);
    }
    link_bus_step_end(session->bus);
    session->stats.steps++;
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
        link_bus_renumbered(session->bus, console);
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
        if (self->ports[i].attached && !link_bus_uncable(session->bus, console, self->ports[i].port))
        {
            host_log(LogLevel::debug, "Link: console %u port %u: no cable taken out", console, self->ports[i].port);
        }
    }
    if (self->interface_given)
    {
        link_bus_console_gone(session->bus, console);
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

uint32_t libretro_link_session_new_follower(LibretroLinkSession* session)
{
    session_lock(session);
    std::lock_guard<std::mutex> guard(session->lock, std::adopt_lock);
    if (session->bus == nullptr || session->follower != 0 || session->next_console >= LIBRETRO_LINK_CONSOLES)
    {
        return 0;
    }
    uint32_t console = session->next_console;
    session->next_console++;
    session->consoles[console] = LibretroLinkConsole{};
    // A stop asked of the last follower is done; one asked of this one
    // while it loads stays (it never joins the lockstep then).
    session->stop_follower = false;
    return console;
}

void libretro_link_session_join(LibretroLinkSession* session, uint32_t console)
{
    if (session->bus == nullptr || console == 0)
    {
        return;
    }
    session_lock(session);
    std::lock_guard<std::mutex> guard(session->lock, std::adopt_lock);
    LibretroLinkConsole* self = &session->consoles[console];
    // The leader's next frame to start is the follower's first: the bus
    // places the follower at the leader's first edge at or after the cable
    // goes in, which is that frame's start (the leader inside frame f: f's
    // end; at an edge: that edge). Cabling and this choice happen under one
    // lock, so the two agree.
    self->first_frame = session->consoles[0].frames_started;
    self->joined = true;
    session->follower = console;
    direct_fresh_pair(session, console);
    cable_matching(session);
    host_log(LogLevel::info, "Link: console %u joined at the leader's frame %llu", console,
             static_cast<unsigned long long>(self->first_frame));
    tell_change(session);
}

void libretro_link_session_stop_follower(LibretroLinkSession* session)
{
    session_lock(session);
    std::lock_guard<std::mutex> guard(session->lock, std::adopt_lock);
    session->stop_follower = true;
    tell_change(session);
}

void libretro_link_session_leave(LibretroLinkSession* session, uint32_t console)
{
    session_lock(session);
    std::lock_guard<std::mutex> guard(session->lock, std::adopt_lock);
    LibretroLinkConsole* self = &session->consoles[console];
    if (session->follower == console)
    {
        session->follower = 0;
    }
    self->joined = false;
    self->interface_given = false;
    self->in_frame = false;
    direct_fresh_pair(session, console);
    session->direct[console].asked = false;
    tell_change(session);
}

bool libretro_link_session_start_follower(LibretroLinkSession* session, LibretroLinkRun run,
                                          void (*entry)(void* user), void* user)
{
    if (session->follower_running)
    {
        host_log(LogLevel::error, "Link: a follower is already running");
        return false;
    }
#if !HOST_LIBRETRO_FIBERS
    if (run == LibretroLinkRun::fiber)
    {
        host_log(LogLevel::info, "Link: no fibers in this build, the follower takes turns on a thread");
        run = LibretroLinkRun::turns;
    }
#endif
    session->run = run;
    session->follower_entry = entry;
    session->follower_user = user;
    session->follower_done = false;
#if HOST_LIBRETRO_FIBERS
    if (run == LibretroLinkRun::fiber)
    {
        session->leader_fiber = co_active();
        session->follower_fiber = co_create(LINK_FIBER_STACK, fiber_entry);
        if (session->follower_fiber == nullptr)
        {
            host_log(LogLevel::error, "Link: could not make the follower's fiber");
            return false;
        }
        g_fiber_starting = session;
        session->follower_running = true;
        return true;
    }
#endif
    if (run == LibretroLinkRun::turns)
    {
        session->leader_thread = std::this_thread::get_id();
        session->turn.store(0, std::memory_order_seq_cst);
        session->turn_sleeping[0].store(false);
        session->turn_sleeping[1].store(false);
        session->follower_thread = std::thread(turns_entry, session);
        session->follower_running = true;
        return true;
    }
    session->follower_thread = std::thread(entry, user);
    session->follower_running = true;
    return true;
}

void libretro_link_session_finish_follower(LibretroLinkSession* session)
{
    if (!session->follower_running)
    {
        return;
    }
    libretro_link_session_stop_follower(session);
#if HOST_LIBRETRO_FIBERS
    if (session->run == LibretroLinkRun::fiber)
    {
        // It stops at its next frame start (or right after its load, if it
        // never had a turn), unloads and returns.
        while (!session->follower_done)
        {
            fiber_switch(session);
        }
        co_delete(session->follower_fiber);
        session->follower_fiber = nullptr;
        session->follower_running = false;
        return;
    }
#endif
    if (session->run == LibretroLinkRun::turns)
    {
        // As a fiber's: it stops at its next frame start, unloads and returns.
        while (!session->follower_done)
        {
            fiber_switch(session);
        }
    }
    session->follower_thread.join();
    session->follower_running = false;
}

bool libretro_link_session_direct(LibretroLinkSession* session, uint32_t console, retro_ext_direct_link* link)
{
    if (link == nullptr || console >= LIBRETRO_LINK_CONSOLES)
    {
        return false;
    }
    LibretroLinkDirect* direct = &session->direct[console];
    direct->asked = true;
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
#if HOST_LIBRETRO_FIBERS
    return session->direct_wanted ? LibretroLinkRun::fiber : LibretroLinkRun::thread;
#else
    return session->direct_wanted ? LibretroLinkRun::turns : LibretroLinkRun::thread;
#endif
}
