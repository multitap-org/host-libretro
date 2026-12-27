// Netpacket between the consoles of one link session (libretro_netpacket.h).

#include "libretro_netpacket.h"

#include <cstring>
#include <mutex>

#include "host_log.h"
#include "libretro_host.h"
#include "libretro_host_internal.h"
#include "libretro_link_session.h"

// A record's head in an inbox: the packet's length (4 bytes) and its
// sender's client_id (2).
constexpr size_t NETPACKET_HEAD_BYTES = 6;

// ---------------------------------------------------------------------------
// Inboxes (under the session's lock)
// ---------------------------------------------------------------------------

static void ring_write(LibretroNetpacketInbox* inbox, size_t at, const uint8_t* bytes, size_t count)
{
    size_t size = inbox->ring.size();
    size_t start = at % size;
    size_t first_part = count < size - start ? count : size - start;
    std::memcpy(inbox->ring.data() + start, bytes, first_part);
    std::memcpy(inbox->ring.data(), bytes + first_part, count - first_part);
}

static void ring_read(const LibretroNetpacketInbox* inbox, size_t at, uint8_t* bytes, size_t count)
{
    size_t size = inbox->ring.size();
    size_t start = at % size;
    size_t first_part = count < size - start ? count : size - start;
    std::memcpy(bytes, inbox->ring.data() + start, first_part);
    std::memcpy(bytes + first_part, inbox->ring.data(), count - first_part);
}

static void inbox_empty(LibretroNetpacketInbox* inbox)
{
    inbox->first = 0;
    inbox->used = 0;
    inbox->drop_told = false;
}

// A packet into `to`'s inbox, from client `from`. False when it doesn't fit.
static bool inbox_put(LibretroNetpacketInbox* inbox, uint16_t from, const void* buf, size_t len)
{
    size_t size = inbox->ring.size();
    if (size == 0 || inbox->used + NETPACKET_HEAD_BYTES + len > size)
    {
        return false;
    }
    uint8_t head[NETPACKET_HEAD_BYTES] = {
        static_cast<uint8_t>(len & 0xffu),         static_cast<uint8_t>((len >> 8) & 0xffu),
        static_cast<uint8_t>((len >> 16) & 0xffu), static_cast<uint8_t>((len >> 24) & 0xffu),
        static_cast<uint8_t>(from & 0xffu),        static_cast<uint8_t>((from >> 8) & 0xffu),
    };
    size_t end = inbox->first + inbox->used;
    ring_write(inbox, end, head, NETPACKET_HEAD_BYTES);
    ring_write(inbox, end + NETPACKET_HEAD_BYTES, static_cast<const uint8_t*>(buf), len);
    inbox->used += NETPACKET_HEAD_BYTES + len;
    return true;
}

// The oldest packet into inbox->taken. False when none waits.
static bool inbox_take(LibretroNetpacketInbox* inbox, size_t* len, uint16_t* from)
{
    if (inbox->used == 0)
    {
        return false;
    }
    uint8_t head[NETPACKET_HEAD_BYTES] = {};
    ring_read(inbox, inbox->first, head, NETPACKET_HEAD_BYTES);
    size_t length = static_cast<size_t>(head[0]) | static_cast<size_t>(head[1]) << 8 |
                    static_cast<size_t>(head[2]) << 16 | static_cast<size_t>(head[3]) << 24;
    *from = static_cast<uint16_t>(head[4] | head[5] << 8);
    ring_read(inbox, inbox->first + NETPACKET_HEAD_BYTES, inbox->taken.data(), length);
    inbox->first = (inbox->first + NETPACKET_HEAD_BYTES + length) % inbox->ring.size();
    inbox->used -= NETPACKET_HEAD_BYTES + length;
    if (inbox->used == 0)
    {
        inbox->first = 0;
        inbox->drop_told = false;   // it reads again: a later drop is news
    }
    *len = length;
    return true;
}

// ---------------------------------------------------------------------------
// Who is on the net (under the session's lock)
// ---------------------------------------------------------------------------

// `console` takes part: its core gave the interface, its game runs, and a
// follower has joined the session.
static bool on_net(const LibretroLinkSession* session, uint32_t console)
{
    const LibretroLinkConsole* one = &session->consoles[console];
    return one->netpacket_given && one->netpacket_in_game && (console == 0 || one->joined);
}

// The other consoles on the net with `console`, by bit (0 when it isn't on it).
static uint32_t peers_of(const LibretroLinkSession* session, uint32_t console)
{
    if (!on_net(session, console))
    {
        return 0;
    }
    uint32_t peers = 0;
    for (uint32_t other = 0; other < LIBRETRO_LINK_CONSOLES; other++)
    {
        if (other != console && on_net(session, other))
        {
            peers |= 1u << other;
        }
    }
    return peers;
}

// ---------------------------------------------------------------------------
// The functions given to the core (from inside its retro_run)
// ---------------------------------------------------------------------------

static bool caller(LibretroHost** host)
{
    *host = libretro_host_current();
    return *host != nullptr && (*host)->link != nullptr && (*host)->link->bus != nullptr &&
           (*host)->link_console < LIBRETRO_LINK_CONSOLES;
}

static void RETRO_CALLCONV netpacket_send(int flags, const void* buf, size_t len, uint16_t client_id)
{
    (void)flags;   // in one process every packet arrives, in order
    LibretroHost* host = nullptr;
    if (!caller(&host) || buf == nullptr || len == 0)
    {
        return;   // len 0: only a flush, and nothing waits to be flushed
    }
    LibretroLinkSession* session = host->link;
    uint32_t self = host->link_console;
    if (len > LIBRETRO_NETPACKET_MAX_BYTES)
    {
        host_log(LogLevel::warning, "Netpacket: console %u sent %zu bytes, more than libretro's %zu: dropped", self,
                 len, LIBRETRO_NETPACKET_MAX_BYTES);
        return;
    }
    std::lock_guard<std::mutex> guard(session->lock);
    uint32_t peers = peers_of(session, self);
    for (uint32_t to = 0; to < LIBRETRO_LINK_CONSOLES; to++)
    {
        if ((peers & (1u << to)) == 0 || (client_id != RETRO_NETPACKET_BROADCAST && client_id != to))
        {
            continue;
        }
        LibretroNetpacketInbox* inbox = &session->netpacket_inbox[to];
        if (!inbox_put(inbox, static_cast<uint16_t>(self), buf, len) && !inbox->drop_told)
        {
            host_log(LogLevel::warning, "Netpacket: console %u's inbox is full: packets from console %u dropped", to,
                     self);
            inbox->drop_told = true;
        }
    }
    // A follower held at its frame edge runs on to answer (wait_leader).
    session->serial.fetch_add(1, std::memory_order_release);
    session->changed.notify_all();
}

// Hands every packet waiting for the host's console to its core, one at a
// time, the lock let go around each receive. From inside the core.
static void deliver(LibretroHost* host)
{
    LibretroLinkSession* session = host->link;
    uint32_t self = host->link_console;
    LibretroNetpacketInbox* inbox = &session->netpacket_inbox[self];
    for (;;)
    {
        size_t len = 0;
        uint16_t from = 0;
        {
            std::lock_guard<std::mutex> guard(session->lock);
            if (!host->netpacket.started || !inbox_take(inbox, &len, &from))
            {
                return;
            }
        }
        host->netpacket.heard = std::chrono::steady_clock::now();
        host->netpacket.callback.receive(inbox->taken.data(), len, from);
    }
}

bool libretro_netpacket_talking(const LibretroHost* host)
{
    return host->netpacket.heard != std::chrono::steady_clock::time_point{} &&
           std::chrono::steady_clock::now() - host->netpacket.heard < LIBRETRO_NETPACKET_TALKING;
}

static void RETRO_CALLCONV netpacket_poll_receive()
{
    LibretroHost* host = nullptr;
    if (caller(&host))
    {
        deliver(host);
    }
}

// ---------------------------------------------------------------------------
// The host's side
// ---------------------------------------------------------------------------

bool libretro_netpacket_environment(LibretroHost* host, const retro_netpacket_callback* callback)
{
    LibretroLinkSession* session = host->link;
    if (callback == nullptr || callback->start == nullptr || callback->receive == nullptr || session == nullptr ||
        session->bus == nullptr || host->hidden || host->link_console >= LIBRETRO_LINK_CONSOLES)
    {
        return false;
    }
    uint32_t self = host->link_console;
    host->netpacket = LibretroNetpacketHost{};
    host->netpacket.callback = *callback;
    host->netpacket.given = true;
    std::lock_guard<std::mutex> guard(session->lock);
    LibretroNetpacketInbox* inbox = &session->netpacket_inbox[self];
    // Once per console: a later core finds them made (not while a game runs:
    // retro_set_environment comes before any game).
    inbox->ring.resize(LIBRETRO_NETPACKET_INBOX_BYTES);
    inbox->taken.resize(LIBRETRO_NETPACKET_MAX_BYTES);
    inbox_empty(inbox);
    session->consoles[self].netpacket_given = true;
    return true;
}

// The core is told its session ended, and nothing waits for it any more.
static void stop(LibretroHost* host)
{
    if (!host->netpacket.started)
    {
        return;
    }
    host->netpacket.started = false;
    host->netpacket.peers = 0;
    {
        // What came for the session that ended isn't for the next one.
        std::lock_guard<std::mutex> guard(host->link->lock);
        inbox_empty(&host->link->netpacket_inbox[host->link_console]);
    }
    if (host->netpacket.callback.stop != nullptr)
    {
        host->netpacket.callback.stop();
    }
    host_log(LogLevel::info, "Netpacket: console %u's session stopped", host->link_console);
}

// The leader's core hears of each follower that came (connected) or went
// (disconnected) since it was last told: only the host side does. Inside the
// core, its session started.
static void tell_comings_and_goings(LibretroHost* host, uint32_t peers)
{
    if (host->link_console != 0)
    {
        return;
    }
    for (uint32_t other = 1; other < LIBRETRO_LINK_CONSOLES; other++)
    {
        uint32_t bit = 1u << other;
        bool now = (peers & bit) != 0;
        bool before = (host->netpacket.peers & bit) != 0;
        if (now && !before)
        {
            host->netpacket.peers |= bit;
            // A refusal can't take a console out of the link: it is logged.
            if (host->netpacket.callback.connected != nullptr &&
                !host->netpacket.callback.connected(static_cast<uint16_t>(other)) && !host->netpacket.refused_told)
            {
                host_log(LogLevel::warning, "Netpacket: the core refused console %u; it stays linked", other);
                host->netpacket.refused_told = true;
            }
        }
        else if (!now && before)
        {
            host->netpacket.peers &= ~bit;
            if (host->netpacket.callback.disconnected != nullptr)
            {
                host->netpacket.callback.disconnected(static_cast<uint16_t>(other));
            }
        }
    }
}

void libretro_netpacket_frame(LibretroHost* host)
{
    LibretroLinkSession* session = host->link;
    if (session == nullptr || session->bus == nullptr || !host->netpacket.given)
    {
        return;
    }
    uint32_t self = host->link_console;
    uint32_t peers = 0;
    {
        std::lock_guard<std::mutex> guard(session->lock);
        session->consoles[self].netpacket_in_game = true;
        peers = peers_of(session, self);
    }
    libretro_host_enter(host);
    if (host->netpacket.started)
    {
        tell_comings_and_goings(host, peers);
    }
    if (peers == 0)
    {
        stop(host);   // the last peer left
    }
    else
    {
        if (!host->netpacket.started)
        {
            host->netpacket.started = true;
            host->netpacket.peers = 0;
            host->netpacket.callback.start(static_cast<uint16_t>(self), netpacket_send, netpacket_poll_receive);
            host_log(LogLevel::info, "Netpacket: console %u's session started (client %u)", self, self);
            tell_comings_and_goings(host, peers);
        }
        deliver(host);
        if (host->netpacket.callback.poll != nullptr)
        {
            host->netpacket.callback.poll();
        }
    }
    libretro_host_leave(host);
}

void libretro_netpacket_game_gone(LibretroHost* host)
{
    LibretroLinkSession* session = host->link;
    if (session == nullptr || session->bus == nullptr || !host->netpacket.given)
    {
        return;
    }
    stop(host);
    std::lock_guard<std::mutex> guard(session->lock);
    session->consoles[host->link_console].netpacket_in_game = false;
    inbox_empty(&session->netpacket_inbox[host->link_console]);
}

void libretro_netpacket_core_gone(LibretroLinkSession* session, uint32_t console)
{
    if (session == nullptr || session->bus == nullptr || console >= LIBRETRO_LINK_CONSOLES)
    {
        return;
    }
    std::lock_guard<std::mutex> guard(session->lock);
    session->consoles[console].netpacket_given = false;
    session->consoles[console].netpacket_in_game = false;
    inbox_empty(&session->netpacket_inbox[console]);
}
