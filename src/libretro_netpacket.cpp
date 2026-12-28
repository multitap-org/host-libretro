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
// follower has joined the session. While the network is set only console 0
// does: a follower's id would be one of the network's seats.
static bool on_net(const LibretroLinkSession* session, uint32_t console)
{
    const LibretroLinkConsole* one = &session->consoles[console];
    if (!one->netpacket_given || !one->netpacket_in_game)
    {
        return false;
    }
    return console == 0 || (one->joined && session->netpacket_net.role == LibretroNetpacketRole::none);
}

// The client id `console`'s core is: console 0 the network's (0 when there
// is none), each follower its console number.
static uint16_t client_id_of(const LibretroLinkSession* session, uint32_t console)
{
    return console == 0 ? session->netpacket_net.self : static_cast<uint16_t>(console);
}

// `console`'s core is the netpacket session's host: it hears clients come
// and go.
static bool host_side(const LibretroLinkSession* session, uint32_t console)
{
    return console == 0 && session->netpacket_net.role != LibretroNetpacketRole::client;
}

// The other consoles of this process on the net with `console`, by bit of
// their client id (0 when it isn't on it).
static uint32_t local_peers(const LibretroLinkSession* session, uint32_t console)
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
            peers |= 1u << client_id_of(session, other);
        }
    }
    return peers;
}

// The remote clients on the net with `console`, by bit: only console 0's.
static uint32_t remote_peers(const LibretroLinkSession* session, uint32_t console)
{
    const LibretroNetpacketNet* net = &session->netpacket_net;
    if (console != 0 || net->role == LibretroNetpacketRole::none || !on_net(session, console))
    {
        return 0;
    }
    return net->remote & ~(1u << net->self);
}

static uint32_t peers_of(const LibretroLinkSession* session, uint32_t console)
{
    return local_peers(session, console) | remote_peers(session, console);
}

// A console waiting on the session looks again (a follower at its frame
// edge runs on to answer: wait_leader).
static void wake(LibretroLinkSession* session)
{
    session->serial.fetch_add(1, std::memory_order_release);
    session->changed.notify_all();
}

// A packet from console 0's core to the network, if it is for a remote
// client: the server's to a guest on or a broadcast, a client's to anyone
// but itself (the host relays). Under the session's lock.
static void net_send(LibretroLinkSession* session, int flags, const void* buf, size_t len, uint16_t client_id)
{
    LibretroNetpacketNet* net = &session->netpacket_net;
    bool named = client_id < LIBRETRO_NETPACKET_CLIENTS && client_id != net->self &&
                 (net->role == LibretroNetpacketRole::client || (net->remote & (1u << client_id)) != 0);
    if (client_id != RETRO_NETPACKET_BROADCAST && !named)
    {
        return;
    }
    if (len > net->max_bytes)
    {
        if (!net->too_big_told)
        {
            host_log(LogLevel::warning, "Netpacket: the core sent %zu bytes, more than the network's %zu: dropped",
                     len, net->max_bytes);
            net->too_big_told = true;
        }
        return;
    }
    net->send(net->user, client_id, flags, buf, len);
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
    // In one process every packet arrives, in order: flags matter only to
    // the network.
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
    uint16_t from = client_id_of(session, self);
    uint32_t peers = local_peers(session, self);
    for (uint32_t to = 0; to < LIBRETRO_LINK_CONSOLES; to++)
    {
        uint16_t to_id = client_id_of(session, to);
        if ((peers & (1u << to_id)) == 0 || (client_id != RETRO_NETPACKET_BROADCAST && client_id != to_id))
        {
            continue;
        }
        LibretroNetpacketInbox* inbox = &session->netpacket_inbox[to];
        if (!inbox_put(inbox, from, buf, len) && !inbox->drop_told)
        {
            host_log(LogLevel::warning, "Netpacket: console %u's inbox is full: packets from console %u dropped", to,
                     self);
            inbox->drop_told = true;
        }
    }
    if (remote_peers(session, self) != 0)
    {
        net_send(session, flags, buf, len, client_id);
    }
    wake(session);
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

// The host side's core hears of each client that came (connected) or went
// (disconnected) since it was last told, a follower or a remote console.
// Inside the core, its session started.
static void tell_comings_and_goings(LibretroHost* host, uint32_t peers)
{
    for (uint32_t other = 1; other < LIBRETRO_NETPACKET_CLIENTS; other++)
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
                host_log(LogLevel::warning, "Netpacket: the core refused client %u; it stays linked", other);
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
    uint16_t id = 0;
    bool told = false;
    {
        std::lock_guard<std::mutex> guard(session->lock);
        session->consoles[self].netpacket_in_game = true;
        peers = peers_of(session, self);
        id = client_id_of(session, self);
        told = host_side(session, self);
    }
    libretro_host_enter(host);
    if (host->netpacket.started && host->netpacket.client_id != id)
    {
        stop(host);   // another seat (the network came or went): a session of its own
    }
    if (host->netpacket.started && told)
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
            host->netpacket.client_id = id;
            host->netpacket.peers = 0;
            host->netpacket.callback.start(id, netpacket_send, netpacket_poll_receive);
            host_log(LogLevel::info, "Netpacket: console %u's session started (client %u)", self, id);
            if (told)
            {
                tell_comings_and_goings(host, peers);
            }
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

// ---------------------------------------------------------------------------
// The network (from the app's threads)
// ---------------------------------------------------------------------------

bool libretro_netpacket_net_set(LibretroLinkSession* session, LibretroNetpacketRole role, uint16_t self,
                                size_t max_bytes, LibretroNetpacketNetSend send, void* user)
{
    bool id_fits = role == LibretroNetpacketRole::server ? self == 0
                                                         : self != 0 && self < LIBRETRO_NETPACKET_CLIENTS;
    if (session == nullptr || role == LibretroNetpacketRole::none || !id_fits || send == nullptr || max_bytes == 0)
    {
        host_log(LogLevel::error, "Netpacket: the network can't be set (role, client %u or send not valid)", self);
        return false;
    }
    std::lock_guard<std::mutex> guard(session->lock);
    LibretroNetpacketNet* net = &session->netpacket_net;
    *net = LibretroNetpacketNet{};
    net->role = role;
    net->self = self;
    net->max_bytes = max_bytes < LIBRETRO_NETPACKET_MAX_BYTES ? max_bytes : LIBRETRO_NETPACKET_MAX_BYTES;
    net->send = send;
    net->user = user;
    wake(session);
    host_log(LogLevel::info, "Netpacket: on the network as %s, client %u",
             role == LibretroNetpacketRole::server ? "its host" : "a guest", self);
    return true;
}

void libretro_netpacket_net_clear(LibretroLinkSession* session)
{
    if (session == nullptr)
    {
        return;
    }
    // Under the lock, as every send is: none runs once this returns.
    std::lock_guard<std::mutex> guard(session->lock);
    if (session->netpacket_net.role == LibretroNetpacketRole::none)
    {
        return;
    }
    session->netpacket_net = LibretroNetpacketNet{};
    // While the net is set only console 0 is on it: what waits is the network's.
    inbox_empty(&session->netpacket_inbox[0]);
    wake(session);
    host_log(LogLevel::info, "Netpacket: off the network");
}

void libretro_netpacket_net_peer(LibretroLinkSession* session, uint16_t id, bool on)
{
    if (session == nullptr)
    {
        return;
    }
    std::lock_guard<std::mutex> guard(session->lock);
    LibretroNetpacketNet* net = &session->netpacket_net;
    if (net->role == LibretroNetpacketRole::none)
    {
        return;
    }
    if (id >= LIBRETRO_NETPACKET_CLIENTS || id == net->self)
    {
        host_log(LogLevel::warning, "Netpacket: remote client %u can't be on the net (this game is client %u)", id,
                 net->self);
        return;
    }
    uint32_t bit = 1u << id;
    if (on)
    {
        net->remote |= bit;
    }
    else
    {
        net->remote &= ~bit;
        // A guest hears the others only through the host.
        if (net->role == LibretroNetpacketRole::client && id == 0)
        {
            net->remote = 0;
        }
    }
    wake(session);
}

void libretro_netpacket_net_receive(LibretroLinkSession* session, uint16_t from, const void* data, size_t size)
{
    if (session == nullptr || data == nullptr || size == 0)
    {
        return;
    }
    std::lock_guard<std::mutex> guard(session->lock);
    LibretroNetpacketNet* net = &session->netpacket_net;
    if (net->role == LibretroNetpacketRole::none || !on_net(session, 0) || from >= LIBRETRO_NETPACKET_CLIENTS ||
        from == net->self)
    {
        return;
    }
    // The server hears its guests on; a guest, anyone the host relays.
    bool known = net->role == LibretroNetpacketRole::client ? net->remote != 0 : (net->remote & (1u << from)) != 0;
    if (!known)
    {
        return;
    }
    if (size > LIBRETRO_NETPACKET_MAX_BYTES)
    {
        if (!net->too_big_told)
        {
            host_log(LogLevel::warning, "Netpacket: client %u sent %zu bytes, more than libretro's %zu: dropped", from,
                     size, LIBRETRO_NETPACKET_MAX_BYTES);
            net->too_big_told = true;
        }
        return;
    }
    LibretroNetpacketInbox* inbox = &session->netpacket_inbox[0];
    if (!inbox_put(inbox, from, data, size) && !inbox->drop_told)
    {
        host_log(LogLevel::warning, "Netpacket: console 0's inbox is full: packets from client %u dropped", from);
        inbox->drop_told = true;
    }
    wake(session);
}

bool libretro_netpacket_net_linked(LibretroLinkSession* session)
{
    if (session == nullptr)
    {
        return false;
    }
    std::lock_guard<std::mutex> guard(session->lock);
    return session->netpacket_net.role != LibretroNetpacketRole::none && session->netpacket_net.remote != 0;
}
