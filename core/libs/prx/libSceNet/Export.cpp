#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <cerrno>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <poll.h>
#include <unistd.h>
#endif
#include <algorithm>
#include <array>
#include <atomic>
#include <climits>
#include <chrono>
#include <condition_variable>
#include <cctype>
#include <cstdint>
#include <cstdarg>
#include <cstdio>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <iterator>
#include <thread>
#include <memory>
#include <map>
#include <mutex>
#include <new>
#include <vector>
#include <set>
#include <string>
#include <type_traits>
#include "SceTypes.hpp"
#include "OnlineConfig.hpp"
#include "SettingsIni.hpp"
#include "prx/libc/include/General.hpp"

// Guest socket descriptors retain PS5 semantics while their transport is backed by host sockets.

namespace {
// FreeBSD errno numbers as reported through sceNetErrnoLoc (SCE_NET_ERROR_* is 0x80410100 + errno).
constexpr int NET_ENOENT = 2;
constexpr int NET_EBADF = 9;
constexpr int NET_EINVAL = 22;
constexpr int NET_EAGAIN = 35;
constexpr int NET_ENOTSOCK = 38;
constexpr int NET_EOPNOTSUPP = 45;
constexpr int NET_EPROTONOSUPPORT = 43;
constexpr int NET_EAFNOSUPPORT = 47;
constexpr int NET_EADDRINUSE = 48;
constexpr int NET_ENETUNREACH = 51;
constexpr int NET_ECONNABORTED = 53;
constexpr int NET_EMSGSIZE = 40;
constexpr int NET_ETIMEDOUT = 60;
constexpr int NET_ECONNREFUSED = 61;
constexpr int NET_ERROR_RESOLVER_ENODNS = static_cast<int>(0x804101E1u);

constexpr int NET_AF_INET = 2;
constexpr int NET_AF_INET6 = 28;
constexpr int NET_SOCK_STREAM = 1;
constexpr int NET_SOCK_DGRAM = 2;
constexpr int NET_SOCK_RAW = 3;
constexpr int NET_SOL_SOCKET = 0xFFFF;
constexpr int NET_SO_SNDTIMEO = 0x1005;
constexpr int NET_SO_RCVTIMEO = 0x1006;
constexpr int NET_SO_NBIO = 0x1200;

#ifdef _WIN32
using NativeSocket = SOCKET;
using NativeLength = int;
constexpr NativeSocket INVALID_NATIVE_SOCKET = INVALID_SOCKET;
bool initialize_sockets() {
    static const int result = [] {
        WSADATA data{};
        return WSAStartup(MAKEWORD(2, 2), &data);
    }();
    return result == 0;
}
void close_socket(NativeSocket socket) { closesocket(socket); }
int native_error() {
    switch (WSAGetLastError()) {
        case WSAEWOULDBLOCK: return NET_EAGAIN;
        case WSAEADDRINUSE: return NET_EADDRINUSE;
        case WSAEAFNOSUPPORT: return NET_EAFNOSUPPORT;
        case WSAENETUNREACH: return NET_ENETUNREACH;
        case WSAEHOSTUNREACH: return NET_ENETUNREACH;
        case WSAECONNABORTED: return NET_ECONNABORTED;
        case WSAECONNRESET: return 54;
        case WSAETIMEDOUT: return NET_ETIMEDOUT;
        case WSAECONNREFUSED: return NET_ECONNREFUSED;
        case WSAEMSGSIZE: return NET_EMSGSIZE;
        case WSAEINTR: return 4;
        case WSAEINVAL: return NET_EINVAL;
        case WSAENOTSOCK: return NET_ENOTSOCK;
        case WSAEALREADY: return 37;  // EALREADY
        case WSAEISCONN: return 56;   // EISCONN
        default: return 5;
    }
}
#else
using NativeSocket = int;
using NativeLength = socklen_t;
constexpr NativeSocket INVALID_NATIVE_SOCKET = -1;
bool initialize_sockets() { return true; }
void close_socket(NativeSocket socket) { ::close(socket); }
int native_error() {
    switch (errno) {
        case EAGAIN: return NET_EAGAIN;
#if EWOULDBLOCK != EAGAIN
        case EWOULDBLOCK: return NET_EAGAIN;
#endif
        case EADDRINUSE: return NET_EADDRINUSE;
        case EAFNOSUPPORT: return NET_EAFNOSUPPORT;
        case ENETUNREACH: return NET_ENETUNREACH;
        case EHOSTUNREACH: return NET_ENETUNREACH;
        case ECONNABORTED: return NET_ECONNABORTED;
        case ECONNRESET: return 54;
        case ETIMEDOUT: return NET_ETIMEDOUT;
        case ECONNREFUSED: return NET_ECONNREFUSED;
        case EMSGSIZE: return NET_EMSGSIZE;
        case EINTR: return 4;
        case EINVAL: return NET_EINVAL;
        case ENOTSOCK: return NET_ENOTSOCK;
        default: return 5;
    }
}
#endif

struct NativeSocketHandle {
    NativeSocket value;
    explicit NativeSocketHandle(NativeSocket socket) : value(socket) {}
    ~NativeSocketHandle() {
        if (value != INVALID_NATIVE_SOCKET) close_socket(value);
    }
};

bool guest_to_native_address(const void* address, std::uint32_t length,
                             sockaddr_storage& native, NativeLength& native_length) {
    if (!address || length < 2) return false;
    const auto* bytes = static_cast<const std::uint8_t*>(address);
    if (bytes[1] == NET_AF_INET && bytes[0] == 16 && length >= 16) {
        auto& v4 = reinterpret_cast<sockaddr_in&>(native);
        v4.sin_family = AF_INET;
        std::memcpy(&v4.sin_port, bytes + 2, 2);
        std::memcpy(&v4.sin_addr, bytes + 4, 4);
        native_length = sizeof(v4);
        return true;
    }
    if (bytes[1] == NET_AF_INET6 && bytes[0] == 28 && length >= 28) {
        auto& v6 = reinterpret_cast<sockaddr_in6&>(native);
        v6.sin6_family = AF_INET6;
        std::memcpy(&v6.sin6_port, bytes + 2, 2);
        std::memcpy(&v6.sin6_flowinfo, bytes + 4, 4);
        std::memcpy(&v6.sin6_addr, bytes + 8, 16);
        std::memcpy(&v6.sin6_scope_id, bytes + 24, 4);
        native_length = sizeof(v6);
        return true;
    }
    return false;
}

bool native_to_guest_address(const sockaddr_storage& native, void* address, std::uint32_t* length) {
    if (!address || !length) return false;
    std::uint8_t bytes[28]{};
    if (native.ss_family == AF_INET) {
        const auto& v4 = reinterpret_cast<const sockaddr_in&>(native);
        bytes[0] = 16;
        bytes[1] = NET_AF_INET;
        std::memcpy(bytes + 2, &v4.sin_port, 2);
        std::memcpy(bytes + 4, &v4.sin_addr, 4);
    } else if (native.ss_family == AF_INET6) {
        const auto& v6 = reinterpret_cast<const sockaddr_in6&>(native);
        bytes[0] = 28;
        bytes[1] = NET_AF_INET6;
        std::memcpy(bytes + 2, &v6.sin6_port, 2);
        std::memcpy(bytes + 4, &v6.sin6_flowinfo, 4);
        std::memcpy(bytes + 8, &v6.sin6_addr, 16);
        std::memcpy(bytes + 24, &v6.sin6_scope_id, 4);
    } else {
        return false;
    }
    const auto required = static_cast<std::uint32_t>(bytes[0]);
    std::memcpy(address, bytes, std::min(*length, required));
    *length = required;
    return true;
}

struct Sock {
    int family = 0;
    int type = 0;
    std::shared_ptr<NativeSocketHandle> native;
    bool nonblock = false;
    bool bound = false;
    bool listening = false;
    bool aborted = false;
    int rcv_timeout_us = 0;
    int snd_timeout_us = 0;
    // P2P datagram sockets (SCE_NET_SOCK_DGRAM_P2P): `native` is the socket's loopback mailbox.
    bool p2p = false;
    std::uint16_t vport = 0;  // host byte order
    sockaddr_in mailbox{};    // where the receive thread delivers this socket's datagrams
    // P2P stream sockets (SCE_NET_SOCK_STREAM_P2P): until connected, `native` is a loopback
    // "doorbell" UDP socket that gets one byte per connection waiting to be accepted.
    sockaddr_in peer{};       // the other end of a connected P2P stream
    std::uint16_t peer_vport = 0;
    bool reset_reported = false;  // a stream reset/aborted: reported once, then reads see the end
};

// P2P sockets. On the PS4 every P2P socket of a game shares one UDP port (3658 by default) and
// datagrams carry a virtual port, so a game can run several P2P channels over one NAT mapping.
// Here all of them share one host UDP socket ("the transport"); each datagram on the wire starts
// with a small header naming its destination and source virtual ports. A receive thread hands each
// datagram to the guest socket bound to its virtual port through that socket's own loopback UDP
// socket (its mailbox), so blocking reads, timeouts, non-blocking mode and epoll all keep working
// on a real host socket. The mailbox datagram is prefixed with the sender's address.
constexpr int NET_SOCK_DGRAM_P2P = 6;
constexpr int NET_SOCK_STREAM_P2P = 10;
constexpr std::uint16_t P2P_DEFAULT_PORT = 3658;
constexpr std::uint8_t P2P_MAGIC[2] = {'R', 'P'};
constexpr std::size_t P2P_WIRE_HEADER = 6;      // magic, destination vport, source vport
constexpr std::size_t P2P_MAILBOX_HEADER = 8;   // source address, source port, source vport
constexpr std::size_t P2P_MAX_DATAGRAM = 65507;
// A P2P socket bound to this vport sends and receives raw datagrams on the shared port, without
// the vport header: anything arriving without the header goes to it. RyGT's PSN signaling uses it
// (its handshakes and the shadNet STUN exchange must come from the game's own P2P port).
constexpr std::uint16_t P2P_RAW_VPORT = 0xFFFF;

// A trace of P2P traffic in stderr.log (the first 400 events of a run), for working out why two
// games do not connect.
void p2p_trace(const char* format, ...) {
    static std::atomic<int> lines{0};
    if (lines.fetch_add(1) >= 2000) return;
    char text[512];
    va_list args;
    va_start(args, format);
    std::vsnprintf(text, sizeof(text), format, args);
    va_end(args);
    std::fprintf(stderr, "[online] P2P: %s\n", text);
    std::fflush(stderr);
}

// P2P traffic per peer and direction, written as a summary every 5 seconds (each packet would
// flood the log: GT Sport's lobby sends several a second to every player).
void p2p_count(const std::string& what, std::size_t bytes) {
    static std::mutex mutex;
    static std::map<std::string, std::pair<std::uint64_t, std::uint64_t>> counts;
    static auto last = std::chrono::steady_clock::now();
    std::lock_guard<std::mutex> lk(mutex);
    auto& count = counts[what];
    ++count.first;
    count.second += bytes;
    const auto now = std::chrono::steady_clock::now();
    if (now - last < std::chrono::seconds(5)) return;
    last = now;
    for (const auto& entry : counts)
        std::fprintf(stderr, "[online] P2P: last 5 s: %s: %llu packets, %llu bytes\n", entry.first.c_str(),
                     static_cast<unsigned long long>(entry.second.first), static_cast<unsigned long long>(entry.second.second));
    std::fflush(stderr);
    counts.clear();
}

std::string p2p_text(const void* ip, std::uint16_t port_nbo, std::uint16_t vport_nbo) {
    const auto* b = static_cast<const std::uint8_t*>(ip);
    char text[40];
    std::snprintf(text, sizeof(text), "%u.%u.%u.%u:%u:%u", b[0], b[1], b[2], b[3], ntohs(port_nbo), ntohs(vport_nbo));
    return text;
}

struct P2PTransport {
    std::mutex mutex;
    NativeSocket socket = INVALID_NATIVE_SOCKET;   // the shared UDP port
    NativeSocket relay = INVALID_NATIVE_SOCKET;    // sends into mailboxes
    std::uint16_t port = 0;                        // host byte order
    std::map<std::uint16_t, sockaddr_in> mailboxes;  // vport -> mailbox address
    // The port each peer's datagrams arrive from (address -> port, network order). A router that
    // does not forward the P2P port maps the peer's port to another one, and only answers sent
    // back to that port get through.
    std::map<std::uint32_t, std::uint16_t> seen_ports;
    // RyGTServer's UDP relay (online_server in <serial>.RyGT.ini), for players who cannot reach each other
    // directly, and what is known of each peer (by address, network order).
    struct Peer {
        std::chrono::steady_clock::time_point heard_direct{};   // last datagram straight from it
        std::chrono::steady_clock::time_point not_heard_us{};   // last relayed one saying it has not heard us
        std::chrono::steady_clock::time_point probed{};         // last copy sent straight while relaying
        bool relaying = false;
        std::chrono::steady_clock::time_point active{};         // last datagram the game sent it
        // Ping since the last report.
        std::uint32_t pings = 0, pongs = 0;
        double rtt_total = 0, rtt_low = 0, rtt_high = 0;
    };
    sockaddr_in relay_server{};
    bool relay_enabled = false;
    std::map<std::uint32_t, Peer> peers;
    bool running = false;
};

constexpr std::size_t P2P_PING_SIZE = 12;  // "RYPG" or "RYPO", the sender's clock
constexpr std::size_t P2P_RELAY_HEADER = 11;  // "RYR1", flags, address, port
constexpr auto P2P_DIRECT_TIMEOUT = std::chrono::seconds(3);

P2PTransport& p2p_transport() {
    static P2PTransport* transport = new P2PTransport();
    return *transport;
}

// Where to send to a peer: the port its datagrams come from when it is known and the game asked
// for the P2P port (the peer's router rewrote it).
void p2p_reply_port(sockaddr_in& destination) {
    P2PTransport& transport = p2p_transport();
    std::lock_guard<std::mutex> lk(transport.mutex);
    if (destination.sin_port != htons(transport.port)) return;
    auto it = transport.seen_ports.find(destination.sin_addr.s_addr);
    if (it != transport.seen_ports.end()) destination.sin_port = it->second;
}

bool p2p_is_relay(const sockaddr_in& from) {
    P2PTransport& transport = p2p_transport();
    std::lock_guard<std::mutex> lk(transport.mutex);
    return transport.relay_enabled && from.sin_addr.s_addr == transport.relay_server.sin_addr.s_addr &&
           from.sin_port == transport.relay_server.sin_port;
}

// Sends a datagram to a peer known as address:port (what signaling gave the game): straight to it
// while datagrams come straight from it and it has not said it hears nothing from us, else through
// the relay, with a copy straight to it twice a second to find out when the direct way works.
int p2p_send(const sockaddr_in& peer, const char* data, std::size_t length) {
    P2PTransport& transport = p2p_transport();
    sockaddr_in direct = peer;
    p2p_reply_port(direct);
    bool relay = false, probe = false, heard = false;
    sockaddr_in server{};
    {
        std::lock_guard<std::mutex> lk(transport.mutex);
        if (transport.relay_enabled) {
            const auto now = std::chrono::steady_clock::now();
            auto& state = transport.peers[peer.sin_addr.s_addr];
            state.active = now;
            heard = now - state.heard_direct < P2P_DIRECT_TIMEOUT;
            relay = !heard || now - state.not_heard_us < P2P_DIRECT_TIMEOUT;
            if (relay != state.relaying) {
                state.relaying = relay;
                p2p_trace("%s: %s", p2p_text(&peer.sin_addr, peer.sin_port, 0).c_str(),
                          relay ? "not reachable straight: sending through RyGTServer's relay" : "reachable straight again");
            }
            if (relay && now - state.probed > std::chrono::milliseconds(500)) {
                probe = true;
                state.probed = now;
            }
            server = transport.relay_server;
        }
    }
    if (!relay)
        return ::sendto(transport.socket, data, static_cast<int>(length), 0, reinterpret_cast<const sockaddr*>(&direct), sizeof(direct));
    std::vector<char> wrapped(P2P_RELAY_HEADER + length);
    std::memcpy(wrapped.data(), "RYR1", 4);
    wrapped[4] = heard ? 1 : 0;
    std::memcpy(wrapped.data() + 5, &peer.sin_addr, 4);
    std::memcpy(wrapped.data() + 9, &peer.sin_port, 2);
    if (length) std::memcpy(wrapped.data() + P2P_RELAY_HEADER, data, length);
    const int sent = ::sendto(transport.socket, wrapped.data(), static_cast<int>(wrapped.size()), 0,
                              reinterpret_cast<const sockaddr*>(&server), sizeof(server));
    if (probe)
        ::sendto(transport.socket, data, static_cast<int>(length), 0, reinterpret_cast<const sockaddr*>(&direct), sizeof(direct));
    p2p_count("UDP out to " + p2p_text(&peer.sin_addr, peer.sin_port, 0) + " through the relay", length);
    return sent < 0 ? sent : static_cast<int>(length);
}

std::int64_t p2p_clock_us() {
    return std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

// Pings every player the game is talking to once a second, by the way its datagrams go, and writes
// what it measured to the log every 5 s.
void p2p_ping_loop() {
    P2PTransport& transport = p2p_transport();
    for (int tick = 1;; ++tick) {
        std::this_thread::sleep_for(std::chrono::seconds(1));
        std::vector<std::uint32_t> targets;
        std::uint16_t port;
        {
            std::lock_guard<std::mutex> lk(transport.mutex);
            if (!transport.running) return;
            port = transport.port;
            const auto now = std::chrono::steady_clock::now();
            for (auto& entry : transport.peers) {
                if (now - entry.second.active > std::chrono::seconds(10)) continue;
                ++entry.second.pings;
                targets.push_back(entry.first);
            }
        }
        for (const std::uint32_t address : targets) {
            sockaddr_in peer{};
            peer.sin_family = AF_INET;
            peer.sin_addr.s_addr = address;
            peer.sin_port = htons(port);
            char ping[P2P_PING_SIZE];
            std::memcpy(ping, "RYPG", 4);
            const std::int64_t sent = p2p_clock_us();
            std::memcpy(ping + 4, &sent, sizeof(sent));
            p2p_send(peer, ping, sizeof(ping));
        }
        if (tick % 5 != 0) continue;
        std::lock_guard<std::mutex> lk(transport.mutex);
        for (auto& entry : transport.peers) {
            P2PTransport::Peer& state = entry.second;
            if (state.pings == 0) continue;
            sockaddr_in peer{};
            peer.sin_addr.s_addr = entry.first;
            const std::string name = p2p_text(&peer.sin_addr, 0, 0);
            if (state.pongs == 0)
                std::fprintf(stderr, "[online] P2P ping %s: no answer to %u pings (%s)\n", name.c_str(), state.pings,
                             state.relaying ? "relay" : "direct");
            else
                std::fprintf(stderr, "[online] P2P ping %s: %.0f ms (%.0f-%.0f), %u of %u answered (%s)\n", name.c_str(),
                             state.rtt_total / state.pongs, state.rtt_low, state.rtt_high, state.pongs, state.pings,
                             state.relaying ? "relay" : "direct");
            state.pings = state.pongs = 0;
            state.rtt_total = 0;
        }
        std::fflush(stderr);
    }
}

void disable_udp_connreset(NativeSocket socket) {
#ifdef _WIN32
    // Without this, an ICMP "port unreachable" from a peer that left makes the next recvfrom fail.
    BOOL off = FALSE;
    DWORD returned = 0;
    WSAIoctl(socket, _WSAIOW(IOC_VENDOR, 12), &off, sizeof(off), nullptr, 0, &returned, nullptr, nullptr);
#else
    (void)socket;
#endif
}

std::uint16_t p2p_configured_port(std::uint16_t requested) {
    if (const char* text = std::getenv("RYGT_P2P_PORT")) {
        const long value = std::strtol(text, nullptr, 10);
        if (value > 0 && value < 65536) return static_cast<std::uint16_t>(value);
    }
    return requested != 0 ? requested : P2P_DEFAULT_PORT;
}

void p2p_receive_loop() {
    P2PTransport& transport = p2p_transport();
    std::vector<char> buffer(P2P_MAX_DATAGRAM + P2P_MAILBOX_HEADER);
    for (;;) {
        sockaddr_in from{};
        NativeLength from_length = sizeof(from);
        // Receive just far enough in that the payload ends up right after the mailbox header, which
        // then overwrites the wire header in place.
        char* receive_at = buffer.data() + (P2P_MAILBOX_HEADER - P2P_WIRE_HEADER);
        int received = ::recvfrom(transport.socket, receive_at, static_cast<int>(P2P_MAX_DATAGRAM + P2P_WIRE_HEADER),
            0, reinterpret_cast<sockaddr*>(&from), &from_length);
        if (received < 0) {
#ifdef _WIN32
            const int error = WSAGetLastError();
            if (error == WSAECONNRESET || error == WSAEMSGSIZE) continue;
#endif
            std::lock_guard<std::mutex> lk(transport.mutex);
            if (!transport.running) return;
            continue;
        }
        if (p2p_is_relay(from)) {
            // From another player through the relay: unwrap it and take it as coming from that player.
            if (received < static_cast<int>(P2P_RELAY_HEADER) || std::memcmp(receive_at, "RYR1", 4) != 0) continue;
            const bool hears_us = (receive_at[4] & 1) != 0;
            std::memcpy(&from.sin_addr, receive_at + 5, 4);
            std::memcpy(&from.sin_port, receive_at + 9, 2);
            received -= static_cast<int>(P2P_RELAY_HEADER);
            std::memmove(receive_at, receive_at + P2P_RELAY_HEADER, static_cast<std::size_t>(received));
            p2p_count("UDP in  from " + p2p_text(&from.sin_addr, from.sin_port, 0) + " through the relay", static_cast<std::size_t>(received));
            if (!hears_us) {
                std::lock_guard<std::mutex> lk(transport.mutex);
                transport.peers[from.sin_addr.s_addr].not_heard_us = std::chrono::steady_clock::now();
            }
        } else {
            std::lock_guard<std::mutex> lk(transport.mutex);
            transport.peers[from.sin_addr.s_addr].heard_direct = std::chrono::steady_clock::now();
            auto& seen = transport.seen_ports[from.sin_addr.s_addr];
            if (seen != from.sin_port) {
                if (from.sin_port != htons(transport.port))
                    p2p_trace("UDP from %s arrives from port %u, not %u (its router rewrites the port): answering there",
                              p2p_text(&from.sin_addr, from.sin_port, 0).c_str(), ntohs(from.sin_port), transport.port);
                seen = from.sin_port;
            }
        }
        // Ping between players: answered here, never shown to the game.
        if (received == static_cast<int>(P2P_PING_SIZE) && std::memcmp(receive_at, "RYPG", 4) == 0) {
            sockaddr_in peer = from;
            peer.sin_port = htons(transport.port);
            std::memcpy(receive_at, "RYPO", 4);
            p2p_send(peer, receive_at, P2P_PING_SIZE);
            continue;
        }
        if (received == static_cast<int>(P2P_PING_SIZE) && std::memcmp(receive_at, "RYPO", 4) == 0) {
            std::int64_t sent = 0;
            std::memcpy(&sent, receive_at + 4, sizeof(sent));
            const double ms = static_cast<double>(p2p_clock_us() - sent) / 1000.0;
            std::lock_guard<std::mutex> lk(transport.mutex);
            auto& state = transport.peers[from.sin_addr.s_addr];
            state.rtt_low = state.pongs == 0 ? ms : std::min(state.rtt_low, ms);
            state.rtt_high = state.pongs == 0 ? ms : std::max(state.rtt_high, ms);
            state.rtt_total += ms;
            ++state.pongs;
            continue;
        }
        if (static_cast<std::size_t>(received) < P2P_WIRE_HEADER ||
            receive_at[0] != static_cast<char>(P2P_MAGIC[0]) || receive_at[1] != static_cast<char>(P2P_MAGIC[1])) {
            // No vport header: a raw datagram for the raw socket, if there is one.
            sockaddr_in mailbox{};
            {
                std::lock_guard<std::mutex> lk(transport.mutex);
                auto it = transport.mailboxes.find(P2P_RAW_VPORT);
                if (it == transport.mailboxes.end()) {
                    p2p_trace("UDP in  %d bytes from %s without a vport header: dropped (no raw socket)", received,
                              p2p_text(&from.sin_addr, from.sin_port, 0).c_str());
                    continue;
                }
                mailbox = it->second;
            }
            p2p_count("UDP in  from " + p2p_text(&from.sin_addr, from.sin_port, 0) + " raw (signaling)", static_cast<std::size_t>(received));
            std::vector<char> raw(P2P_MAILBOX_HEADER + static_cast<std::size_t>(received));
            std::memcpy(raw.data(), &from.sin_addr, 4);
            std::memcpy(raw.data() + 4, &from.sin_port, 2);
            std::memset(raw.data() + 6, 0, 2);
            std::memcpy(raw.data() + P2P_MAILBOX_HEADER, receive_at, static_cast<std::size_t>(received));
            ::sendto(transport.relay, raw.data(), static_cast<int>(raw.size()), 0,
                     reinterpret_cast<const sockaddr*>(&mailbox), sizeof(mailbox));
            continue;
        }
        std::uint16_t destination_vport;
        std::uint16_t source_vport;
        std::memcpy(&destination_vport, receive_at + 2, 2);
        std::memcpy(&source_vport, receive_at + 4, 2);
        // A socket bound to virtual port 0 sends as the P2P port itself: GT Sport binds its lobby's
        // message socket to vport 0 but knows each player as address:3658:3658, and ignored every
        // message it received from address:3658:0 (another player's keep-alives among them).
        if (source_vport == 0) source_vport = from.sin_port;
        sockaddr_in mailbox{};
        {
            std::lock_guard<std::mutex> lk(transport.mutex);
            auto it = transport.mailboxes.find(ntohs(destination_vport));
            if (it == transport.mailboxes.end()) it = transport.mailboxes.find(0);
            if (it == transport.mailboxes.end()) {
                p2p_trace("UDP in  %d bytes from %s to vport %u: dropped (nothing bound there)",
                          received - static_cast<int>(P2P_WIRE_HEADER),
                          p2p_text(&from.sin_addr, from.sin_port, source_vport).c_str(), ntohs(destination_vport));
                continue;
            }
            mailbox = it->second;
        }
        p2p_count("UDP in  from " + p2p_text(&from.sin_addr, from.sin_port, source_vport) + " to vport " + std::to_string(ntohs(destination_vport)),
                  static_cast<std::size_t>(received) - P2P_WIRE_HEADER);
        // Mailbox header: source address and port (network order) and source vport (network order).
        char* header = buffer.data();
        std::memcpy(header, &from.sin_addr, 4);
        std::memcpy(header + 4, &from.sin_port, 2);
        std::memcpy(header + 6, &source_vport, 2);
        const int payload = received - static_cast<int>(P2P_WIRE_HEADER);
        ::sendto(transport.relay, header, static_cast<int>(P2P_MAILBOX_HEADER) + payload, 0,
                 reinterpret_cast<const sockaddr*>(&mailbox), sizeof(mailbox));
    }
}

// RyGTServer's address from the game's settings, <serial>.RyGT.ini (online_server=host:port), for its UDP relay.
bool p2p_relay_address(sockaddr_in& address) {
    std::string value;
    if (std::FILE* ini = std::fopen(RuntimeSettingsIni_nid_no_patch(), "r")) {
        char line[256];
        while (std::fgets(line, sizeof(line), ini))
            if (std::strncmp(line, "online_server=", 14) == 0) value = line + 14;
        std::fclose(ini);
    }
    value.erase(value.find_last_not_of(" \r\n") + 1);
    if (value.empty()) return false;
    std::string host = value, port = "7890";
    const auto colon = value.rfind(':');
    if (colon != std::string::npos) {
        host = value.substr(0, colon);
        port = value.substr(colon + 1);
    }
    addrinfo hints{};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_DGRAM;
    addrinfo* found = nullptr;
    if (::getaddrinfo(host.c_str(), port.c_str(), &hints, &found) != 0 || !found) return false;
    std::memcpy(&address, found->ai_addr, sizeof(address));
    ::freeaddrinfo(found);
    return true;
}

// Tells the relay where this game's P2P port is (through the router, as the relay sees it) every
// 2 s, which also keeps the router's mapping open for the datagrams the relay passes on.
void p2p_relay_loop() {
    P2PTransport& transport = p2p_transport();
    sockaddr_in server{};
    if (!p2p_relay_address(server)) return;
    std::uint16_t port;
    {
        std::lock_guard<std::mutex> lk(transport.mutex);
        transport.relay_server = server;
        transport.relay_enabled = true;
        port = transport.port;
    }
    p2p_trace("relay at %s", p2p_text(&server.sin_addr, server.sin_port, 0).c_str());
    const char hello[6] = {'R', 'Y', 'K', '1', static_cast<char>(port >> 8), static_cast<char>(port & 0xFF)};
    for (;;) {
        {
            std::lock_guard<std::mutex> lk(transport.mutex);
            if (!transport.running) return;
        }
        ::sendto(transport.socket, hello, sizeof(hello), 0, reinterpret_cast<const sockaddr*>(&server), sizeof(server));
        std::this_thread::sleep_for(std::chrono::seconds(2));
    }
}

// Opens the shared P2P port the first time a P2P socket is bound. Returns 0 or a NET_E* code.
int p2p_start_transport(std::uint16_t requested_port) {
    P2PTransport& transport = p2p_transport();
    std::lock_guard<std::mutex> lk(transport.mutex);
    if (transport.running) return 0;
    const std::uint16_t port = p2p_configured_port(requested_port);
    NativeSocket socket = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    NativeSocket relay = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (socket == INVALID_NATIVE_SOCKET || relay == INVALID_NATIVE_SOCKET) {
        const int error = native_error();
        if (socket != INVALID_NATIVE_SOCKET) close_socket(socket);
        if (relay != INVALID_NATIVE_SOCKET) close_socket(relay);
        return error;
    }
    int size = 4 << 20;
    ::setsockopt(socket, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char*>(&size), sizeof(size));
    ::setsockopt(socket, SOL_SOCKET, SO_SNDBUF, reinterpret_cast<const char*>(&size), sizeof(size));
    disable_udp_connreset(socket);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(port);
    address.sin_addr.s_addr = htonl(INADDR_ANY);
    if (::bind(socket, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) != 0) {
        const int error = native_error();
        std::fprintf(stderr, "[online] P2P: cannot open UDP port %u (another copy of the game running?)\n", port);
        std::fflush(stderr);
        close_socket(socket);
        close_socket(relay);
        return error;
    }
    transport.socket = socket;
    transport.relay = relay;
    transport.port = port;
    transport.running = true;
    std::thread(p2p_receive_loop).detach();
    std::thread(p2p_relay_loop).detach();
    std::thread(p2p_ping_loop).detach();
    std::fprintf(stderr, "[online] P2P: listening on UDP port %u\n", port);
    std::fflush(stderr);
    return 0;
}

// A loopback UDP socket for a P2P socket to read from.
NativeSocket p2p_open_mailbox(sockaddr_in& address) {
    NativeSocket socket = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (socket == INVALID_NATIVE_SOCKET) return socket;
    int size = 2 << 20;
    ::setsockopt(socket, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char*>(&size), sizeof(size));
    disable_udp_connreset(socket);
    address = {};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    NativeLength length = sizeof(address);
    if (::bind(socket, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) != 0 ||
        ::getsockname(socket, reinterpret_cast<sockaddr*>(&address), &length) != 0) {
        close_socket(socket);
        return INVALID_NATIVE_SOCKET;
    }
    return socket;
}

// Guest P2P address: sockaddr_in with sin_vport (network order) at offset 8.
void p2p_guest_address(void* address, std::uint32_t* length, const void* ip, const void* port, const void* vport) {
    std::uint8_t bytes[16]{};
    bytes[0] = 16;
    bytes[1] = NET_AF_INET;
    std::memcpy(bytes + 2, port, 2);
    std::memcpy(bytes + 4, ip, 4);
    std::memcpy(bytes + 8, vport, 2);
    std::memcpy(address, bytes, std::min<std::uint32_t>(*length, 16));
    *length = 16;
}

std::mutex g_mutex;
std::condition_variable g_cv;
std::map<int, Sock> g_socks;
std::set<int> g_epolls;
std::map<int, std::map<int, NetEpollEvent>> g_epoll_socks;
std::set<int> g_epoll_aborted;
std::set<int> g_pools;
std::set<int> g_resolvers;
int g_next_sock = 32;
int g_next_epoll = 0x4000;
int g_next_pool = 1;
int g_next_resolver = 0x100;
bool g_net_inited = false;

int* errno_slot() {
    static thread_local int e = 0;
    return &e;
}

int fail(int err) {
    *errno_slot() = err;
    return -1;
}

void log_soft(const char* func, const char* what) {
    static std::mutex mtx;
    static std::map<std::string, int> hits;
    std::lock_guard<std::mutex> lk(mtx);
    if (++hits[func] > 3) {
        return;
    }
    std::fprintf(stderr, "[SOFT-NET] %s -> %s\n", func, what);
    std::fflush(stderr);
}

// send/recv flags. The PS4 adds its own to FreeBSD's (SCE_NET_MSG_USECRYPTO 0x100000,
// SCE_NET_MSG_USESIGNATURE 0x200000, used on GT Sport's encrypted P2P sockets); those, and any
// other flag with no host meaning, are ignored. MSG_DONTWAIT has no Windows flag, so a blocking
// socket is checked for readiness first.
constexpr int NET_MSG_PEEK = 0x2;
constexpr int NET_MSG_WAITALL = 0x40;
constexpr int NET_MSG_DONTWAIT = 0x80;

bool ready_now(NativeSocket socket, bool for_write) {
#ifdef _WIN32
    WSAPOLLFD descriptor{};
    descriptor.fd = socket;
    descriptor.events = for_write ? POLLWRNORM : POLLRDNORM;
    return WSAPoll(&descriptor, 1, 0) > 0;
#else
    pollfd descriptor{};
    descriptor.fd = socket;
    descriptor.events = for_write ? POLLOUT : POLLIN;
    return ::poll(&descriptor, 1, 0) > 0;
#endif
}

// Host recv flags for guest ones; false when MSG_DONTWAIT finds nothing to read (EAGAIN).
bool recv_flags(int flags, const Sock& socket, int& native) {
    native = 0;
    if (flags & NET_MSG_PEEK) native |= MSG_PEEK;
    const bool dontwait = (flags & NET_MSG_DONTWAIT) != 0;
    if ((flags & NET_MSG_WAITALL) && !dontwait && !socket.nonblock &&
        (socket.type == NET_SOCK_STREAM || socket.type == NET_SOCK_STREAM_P2P))
        native |= MSG_WAITALL;
    return !dontwait || socket.nonblock || ready_now(socket.native->value, false);
}

// A reset or aborted TCP connection: Windows reports the error on every read, but FreeBSD (and so
// the games) reports it once and then reads return 0, the end of the stream, which is when a game
// closes the socket. Without this GT Sport kept reading a dead P2P connection forever.
int64_t stream_read_error(int s, const Sock& socket) {
    const int error = native_error();
    const bool is_stream = socket.type == NET_SOCK_STREAM || socket.type == NET_SOCK_STREAM_P2P;
    if (!is_stream || (error != 54 && error != NET_ECONNABORTED)) return fail(error);
    std::lock_guard<std::mutex> lk(g_mutex);
    auto it = g_socks.find(s);
    if (it == g_socks.end()) return fail(NET_EBADF);
    if (it->second.reset_reported) return 0;
    it->second.reset_reported = true;
    if (socket.p2p) p2p_trace("connection with %s %s", p2p_text(&socket.peer.sin_addr, htons(3658), htons(socket.peer_vport)).c_str(),
                              error == 54 ? "was reset by the other end" : "was aborted");
    return fail(error);
}

bool send_ready(int flags, const Sock& socket) {
    return !(flags & NET_MSG_DONTWAIT) || socket.nonblock || ready_now(socket.native->value, true);
}

std::uint16_t swap16(std::uint16_t v) { return static_cast<std::uint16_t>((v << 8) | (v >> 8)); }
std::uint32_t swap32(std::uint32_t v) {
    return (v << 24) | ((v & 0xFF00u) << 8) | ((v >> 8) & 0xFF00u) | (v >> 24);
}

// P2P stream sockets are real TCP connections to the P2P port number (TCP 3658 next to UDP 3658).
// A connecting side first sends the wire header (magic, destination vport, source vport); the
// accept thread reads it and queues the connection for the guest socket listening on that vport,
// ringing that socket's doorbell so a blocking accept or an epoll wait wakes up. Accepted and
// connected sockets are plain host TCP sockets from then on.
struct P2PPendingStream {
    NativeSocket socket;
    sockaddr_in from;
    std::uint16_t source_vport;  // network order
};

struct P2PStreamListener {
    sockaddr_in doorbell{};
    std::deque<P2PPendingStream> pending;
};

struct P2PStreamTransport {
    std::mutex mutex;
    NativeSocket listener = INVALID_NATIVE_SOCKET;
    NativeSocket ringer = INVALID_NATIVE_SOCKET;   // sends doorbell bytes
    std::map<std::uint16_t, P2PStreamListener> listeners;  // vport -> listener
    bool running = false;
};

P2PStreamTransport& p2p_streams() {
    static P2PStreamTransport* transport = new P2PStreamTransport();
    return *transport;
}

bool recv_exactly(NativeSocket socket, char* data, int length) {
    while (length > 0) {
        const int got = ::recv(socket, data, length, 0);
        if (got <= 0) return false;
        data += got;
        length -= got;
    }
    return true;
}

void p2p_handshake(NativeSocket socket, sockaddr_in from) {
#ifdef _WIN32
    const DWORD timeout_ms = 5000;
    ::setsockopt(socket, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeout_ms), sizeof(timeout_ms));
#endif
    char header[P2P_WIRE_HEADER];
    if (!recv_exactly(socket, header, static_cast<int>(P2P_WIRE_HEADER)) ||
        header[0] != static_cast<char>(P2P_MAGIC[0]) || header[1] != static_cast<char>(P2P_MAGIC[1])) {
        p2p_trace("TCP in  from %s: no RyGT P2P header, closed", p2p_text(&from.sin_addr, from.sin_port, 0).c_str());
        close_socket(socket);
        return;
    }
#ifdef _WIN32
    const DWORD no_timeout = 0;
    ::setsockopt(socket, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&no_timeout), sizeof(no_timeout));
#endif
    std::uint16_t destination_vport;
    std::uint16_t source_vport;
    std::memcpy(&destination_vport, header + 2, 2);
    std::memcpy(&source_vport, header + 4, 2);
    P2PStreamTransport& streams = p2p_streams();
    std::lock_guard<std::mutex> lk(streams.mutex);
    auto it = streams.listeners.find(ntohs(destination_vport));
    if (it == streams.listeners.end()) it = streams.listeners.find(0);
    if (it == streams.listeners.end()) {
        p2p_trace("TCP in  from %s to vport %u: refused (nothing listening there)",
                  p2p_text(&from.sin_addr, from.sin_port, source_vport).c_str(), ntohs(destination_vport));
        close_socket(socket);
        return;
    }
    it->second.pending.push_back({socket, from, source_vport});
    p2p_trace("TCP in  from %s to vport %u: waiting for the game to accept",
              p2p_text(&from.sin_addr, from.sin_port, source_vport).c_str(), ntohs(destination_vport));
    const char bell = 1;
    ::sendto(streams.ringer, &bell, 1, 0, reinterpret_cast<const sockaddr*>(&it->second.doorbell), sizeof(sockaddr_in));
}

void p2p_accept_loop() {
    P2PStreamTransport& streams = p2p_streams();
    for (;;) {
        sockaddr_in from{};
        NativeLength from_length = sizeof(from);
        const NativeSocket socket = ::accept(streams.listener, reinterpret_cast<sockaddr*>(&from), &from_length);
        if (socket == INVALID_NATIVE_SOCKET) {
            std::lock_guard<std::mutex> lk(streams.mutex);
            if (!streams.running) return;
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            continue;
        }
        std::thread(p2p_handshake, socket, from).detach();
    }
}

int p2p_start_stream_transport(std::uint16_t requested_port) {
    P2PStreamTransport& streams = p2p_streams();
    std::lock_guard<std::mutex> lk(streams.mutex);
    if (streams.running) return 0;
    const std::uint16_t port = p2p_configured_port(requested_port);
    NativeSocket listener = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    NativeSocket ringer = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (listener == INVALID_NATIVE_SOCKET || ringer == INVALID_NATIVE_SOCKET) {
        const int error = native_error();
        if (listener != INVALID_NATIVE_SOCKET) close_socket(listener);
        if (ringer != INVALID_NATIVE_SOCKET) close_socket(ringer);
        return error;
    }
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(port);
    address.sin_addr.s_addr = htonl(INADDR_ANY);
    if (::bind(listener, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) != 0 ||
        ::listen(listener, 16) != 0) {
        const int error = native_error();
        std::fprintf(stderr, "[online] P2P: cannot open TCP port %u\n", port);
        std::fflush(stderr);
        close_socket(listener);
        close_socket(ringer);
        return error;
    }
    streams.listener = listener;
    streams.ringer = ringer;
    streams.running = true;
    std::thread(p2p_accept_loop).detach();
    std::fprintf(stderr, "[online] P2P: listening on TCP port %u\n", port);
    std::fflush(stderr);
    return 0;
}

}  // namespace

extern "C" {

int* APS5_VABI sceNetErrnoLoc(void) {
    return errno_slot();
}

// GT7's debug log. GT7 (CUSA24769 1.1.0) keeps its engine logger (category, level, source file,
// line, printf format...) in the retail build but sends the text nowhere; with RYGT_GAME_LOG=1 its
// first instruction is replaced by a jump here, which writes every message to gt7_game.log. The
// logger is found by its address in GT7.exe and recognised by its first bytes, so other games
// and builds are left alone.
#ifdef _WIN32
// FEAT-GT7-326: where each GT7 update has the functions used here (ELF addresses). 1.73's were found by
// comparing the code of the European 1.71 and 1.73; the functions and the objects they use are the same.
struct Gt7Online {
    const char* version;
    std::uintptr_t logger;
    std::uintptr_t report_api_failure, may_send, apply_auth, net_stack_init;  // hooked
    std::uintptr_t sign_in, set_server;                                       // Client::Impl
    std::uintptr_t allocate;
    std::uintptr_t uri_init, uri_parser_init, uri_parse, uri_assign, uri_release;
    std::uintptr_t server_info_vtables[3];  // of vegas::portal::ServerInfo, at +0, +8 and +0xf0
};
constexpr Gt7Online kGt7Online[] = {
    {"1.71", 0x3372ac0, 0x2d6e950, 0x2d6ba90, 0x2d514f0, 0x33610b0, 0x2d4be00, 0x2d56de0, 0x3d55240,
     0x312d0e0, 0x312b430, 0x312bb70, 0x312d640, 0x312d190, {0x54baa28, 0x54c34e0, 0x54ba9c8}},
    {"1.73", 0x3497e70, 0x2e82d60, 0x2e7fec0, 0x2e656e0, 0x3486580, 0x2e5ffe0, 0x2e6b3b0, 0x3fc4a60,
     0x324e0e0, 0x324c450, 0x324cba0, 0x324e640, 0x324e190, {0x58dcc50, 0x58e5708, 0x58dcbf0}},
};
static const Gt7Online* g_gt7 = nullptr;  // the running game's, once its logger is recognised

using GuestVsnprintf = int(__attribute__((sysv_abi))*)(char*, std::size_t, const char*, __builtin_sysv_va_list);
GuestVsnprintf g_guest_vsnprintf = nullptr;
std::FILE* g_game_log = nullptr;
std::mutex g_game_log_mutex;

__attribute__((sysv_abi)) void gt7_log(void* category, int level, const char* file, int line, const char* format, ...) {
    (void)category;
    char text[2048];
    __builtin_sysv_va_list arguments;
    __builtin_sysv_va_start(arguments, format);
    g_guest_vsnprintf(text, sizeof(text), format, arguments);
    __builtin_sysv_va_end(arguments);
    const char* name = file ? file : "?";
    for (const char* c = name; *c; ++c)
        if (*c == '\\' || *c == '/') name = c + 1;
    std::lock_guard<std::mutex> lk(g_game_log_mutex);
    std::fprintf(g_game_log, "[%d] %s:%d %s\n", level, name, line, text);
    std::fflush(g_game_log);
}

void game_log_line(const char* format, ...) {
    if (!g_game_log) return;
    char text[1024];
    va_list arguments;
    va_start(arguments, format);
    std::vsnprintf(text, sizeof(text), format, arguments);
    va_end(arguments);
    std::lock_guard<std::mutex> lk(g_game_log_mutex);
    std::fprintf(g_game_log, "[rygt] %s\n", text);
    std::fflush(g_game_log);
}

bool readable_code(const unsigned char* code, std::size_t size) {
    MEMORY_BASIC_INFORMATION info{};
    if (!VirtualQuery(code, &info, sizeof(info)) || info.State != MEM_COMMIT) return false;
    return code + size <= static_cast<const unsigned char*>(info.BaseAddress) + info.RegionSize;
}

// Overwrites the start of a function in GT7 with "mov rax, destination; jmp rax" (12 bytes).
bool write_jump(unsigned char* target, const void* destination) {
    unsigned char jump[12] = {0x48, 0xb8, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xe0};
    const auto address = reinterpret_cast<std::uint64_t>(destination);
    std::memcpy(jump + 2, &address, sizeof(address));
    DWORD old = 0;
    if (!VirtualProtect(target, sizeof(jump), PAGE_EXECUTE_READWRITE, &old)) return false;
    std::memcpy(target, jump, sizeof(jump));
    VirtualProtect(target, sizeof(jump), old, &old);
    FlushInstructionCache(GetCurrentProcess(), target, sizeof(jump));
    return true;
}

// Probes: a GT7 function (by its ELF address) jumps to a logging function, which then calls the
// original through a trampoline holding the instructions the jump replaced and a jump back. Only
// prologue instructions that can run anywhere are moved: push rbp/rbx/r8-r15, mov rbp, rsp,
// register-to-register mov and sub rsp, imm.
std::size_t movable_length(const unsigned char* code) {
    if (code[0] == 0x55 || (code[0] >= 0x50 && code[0] <= 0x57)) return 1;                      // push reg
    if (code[0] == 0x41 && code[1] >= 0x50 && code[1] <= 0x57) return 2;                        // push r8-r15
    if ((code[0] == 0x48 || code[0] == 0x49 || code[0] == 0x4c || code[0] == 0x4d) && code[1] == 0x89 &&
        (code[2] & 0xc0) == 0xc0) return 3;                                                      // mov reg, reg
    if (code[0] == 0x48 && code[1] == 0x83 && code[2] == 0xec) return 4;                        // sub rsp, imm8
    if (code[0] == 0x48 && code[1] == 0x81 && code[2] == 0xec) return 7;                        // sub rsp, imm32
    return 0;
}

// "jmp [rip+0]" followed by the address: 14 bytes that change no register (al still holds a
// variadic call's vector-register count).
void write_absolute_jump(unsigned char* at, const void* destination) {
    const unsigned char jump[6] = {0xff, 0x25, 0, 0, 0, 0};
    const auto address = reinterpret_cast<std::uint64_t>(destination);
    std::memcpy(at, jump, sizeof(jump));
    std::memcpy(at + sizeof(jump), &address, sizeof(address));
}

// Executable memory within reach of a 32-bit jump from GT7's code.
unsigned char* allocate_near_gt7(std::size_t size) {
    static std::mutex mutex;
    static unsigned char* block = nullptr;
    static std::size_t used = 0;
    std::lock_guard<std::mutex> lk(mutex);
    if (!block) {
        auto base = reinterpret_cast<std::uintptr_t>(GetModuleHandleA(nullptr));
        for (std::uintptr_t candidate = base - 0x100000; candidate > base - 0x70000000 && !block; candidate -= 0x100000)
            block = static_cast<unsigned char*>(VirtualAlloc(reinterpret_cast<void*>(candidate), 0x10000,
                MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
        if (!block) return nullptr;
    }
    if (used + size > 0x10000) return nullptr;
    unsigned char* result = block + used;
    used += (size + 15) & ~std::size_t(15);
    return result;
}

using Sysv6 = void*(__attribute__((sysv_abi))*)(void*, void*, void*, void*, void*, void*);

void* hook_gt7(std::uintptr_t elf_address, const void* replacement, Sysv6* original = nullptr) {
    auto* target = reinterpret_cast<unsigned char*>(GetModuleHandleA(nullptr)) + 0x10000 + elf_address;
    std::size_t moved = 0;
    while (moved < 5) {
        const std::size_t length = movable_length(target + moved);
        if (length == 0) {
            game_log_line("probe at %#llx: unexpected code, not installed", static_cast<unsigned long long>(elf_address));
            return nullptr;
        }
        moved += length;
    }
    // GT7 jumps (5 bytes) to a relay next to it, which jumps to the replacement; the trampoline runs
    // the moved instructions and jumps back.
    unsigned char* relay = allocate_near_gt7(14);
    unsigned char* trampoline = allocate_near_gt7(moved + 14);
    if (!relay || !trampoline) return nullptr;
    write_absolute_jump(relay, replacement);
    std::memcpy(trampoline, target, moved);
    write_absolute_jump(trampoline + moved, target + moved);
    FlushInstructionCache(GetCurrentProcess(), relay, 14);
    FlushInstructionCache(GetCurrentProcess(), trampoline, moved + 14);
    if (original) *original = reinterpret_cast<Sysv6>(trampoline);
    unsigned char jump[5] = {0xe9, 0, 0, 0, 0};
    const auto offset = static_cast<std::int32_t>(relay - (target + 5));
    std::memcpy(jump + 1, &offset, sizeof(offset));
    DWORD old = 0;
    if (!VirtualProtect(target, sizeof(jump), PAGE_EXECUTE_READWRITE, &old)) return nullptr;
    std::memcpy(target, jump, sizeof(jump));
    VirtualProtect(target, sizeof(jump), old, &old);
    FlushInstructionCache(GetCurrentProcess(), target, sizeof(jump));
    return trampoline;
}

// Reads a C string from GT7 memory that may not be valid.
const char* guest_text(const void* pointer) {
    MEMORY_BASIC_INFORMATION region{};
    if (!pointer || !VirtualQuery(pointer, &region, sizeof(region)) || region.State != MEM_COMMIT ||
        (region.Protect & (PAGE_NOACCESS | PAGE_GUARD)))
        return "?";
    return static_cast<const char*>(pointer);
}

std::uint64_t guest_read(const void* base, std::size_t offset, std::size_t size = 8) {
    std::uint64_t value = 0;
    MEMORY_BASIC_INFORMATION region{};
    const auto* address = static_cast<const unsigned char*>(base) + offset;
    if (base && VirtualQuery(address, &region, sizeof(region)) && region.State == MEM_COMMIT &&
        !(region.Protect & (PAGE_NOACCESS | PAGE_GUARD)))
        std::memcpy(&value, address, size);
    return value;
}

// Vegas client: reports a failed API call (it builds the "vegas_api_failed" analytics event). The
// second argument is the call: error code at +0x38, domain and operation names at +0x40/+0x48.
Sysv6 g_report_api_failure = nullptr;
__attribute__((sysv_abi)) void* probe_api_failure(void* a, void* call, void* c, void* d, void* e, void* f) {
    game_log_line("vegas api failed: %s.%s code %#x",
        guest_text(reinterpret_cast<const char*>(guest_read(call, 0x40))),
        guest_text(reinterpret_cast<const char*>(guest_read(call, 0x48))), static_cast<unsigned>(guest_read(call, 0x38, 4)));
    return g_report_api_failure(a, call, c, d, e, f);
}

// A string object in GT7 (MSVC layout: 16-byte inline buffer or pointer, size, capacity).
std::string guest_string(const void* object) {
    const std::uint64_t size = guest_read(object, 0x10), capacity = guest_read(object, 0x18);
    if (size > 4096) return "?";
    const void* data = capacity >= 0x10 ? reinterpret_cast<const void*>(guest_read(object, 0)) : object;
    std::string text(size, '\0');
    for (std::uint64_t i = 0; i < size; ++i) text[i] = static_cast<char>(guest_read(data, i, 1));
    return text;
}

// Vegas client: decides whether a request may be sent (first argument: the client's state, 0
// refuses everything; second: the request, whose host string is at [[[req]+0x40]+0x1b8]+0x68).
Sysv6 g_may_send = nullptr;
__attribute__((sysv_abi)) void* probe_may_send(void* state, void* request, void* c, void* d, void* e, void* f) {
    void* result = g_may_send(state, request, c, d, e, f);
    const std::uint64_t req = guest_read(request, 0), owner = guest_read(reinterpret_cast<void*>(req), 0x40);
    const std::uint64_t host = guest_read(reinterpret_cast<void*>(owner), 0x1b8);
    game_log_line("vegas may send: state %d host '%s' -> %d", static_cast<int>(reinterpret_cast<std::uintptr_t>(state)),
        guest_string(reinterpret_cast<const unsigned char*>(host) + 0x68).c_str(),
        static_cast<int>(reinterpret_cast<std::uintptr_t>(result) & 0xff));
    return result;
}

// Vegas sign-in: two routes (0x2d4b910 and 0x2d4d590) that, after a successful call, store the
// token and set the client's "signed in" flag; 0x2d4b780 and 0x2d4be00 call them.
// Each traced call is logged with its result (the first 5 calls, then every 500th, since some are
// polled every frame).
#define RYGT_TRACE_PROBE(name, address)                                                                        \
    Sysv6 g_##name = nullptr;                                                                                  \
    std::atomic<unsigned> g_##name##_calls{0};                                                                 \
    __attribute__((sysv_abi)) void* probe_##name(void* a, void* b, void* c, void* d, void* e, void* f) {        \
        const unsigned call = ++g_##name##_calls;                                                              \
        const bool show = call <= 5 || call % 500 == 0;                                                        \
        if (show) game_log_line("enter " #name " #%u", call);                                                  \
        void* result = g_##name(a, b, c, d, e, f);                                                             \
        if (show) game_log_line("leave " #name " #%u -> %#llx", call,                                          \
            static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(result)));                        \
        return result;                                                                                         \
    }
// Vegas sign-in: two routes (0x2d4b910 and 0x2d4d590) that, after a successful call, store the
// token and set the client's "signed in" flag; the token manager's callback (0x2d4b780) calls
// Client::Impl::signIn (0x2d4be00), which calls them.
RYGT_TRACE_PROBE(sign_in_a, 0x2d4b910)
RYGT_TRACE_PROBE(token_callback, 0x2d4b780)
RYGT_TRACE_PROBE(sign_in_b, 0x2d4d590)
RYGT_TRACE_PROBE(client_sign_in, 0x2d4be00)
// MLoginGT7, the scripts' login module (adhoc/modules/pdiapp/src/MLoginGT7.cpp): its methods, from
// its registration table at 0x2d303b0, and the steps of its login.
RYGT_TRACE_PROBE(login_isOnline, 0x2d30a10)
RYGT_TRACE_PROBE(login_isRunning, 0x2d30ba0)
RYGT_TRACE_PROBE(login_backgroundLogin, 0x2d30d30)
RYGT_TRACE_PROBE(login_sync, 0x2d30ec0)
RYGT_TRACE_PROBE(login_sync2, 0x2d31050)
RYGT_TRACE_PROBE(login_makeSureLogin, 0x2d311e0)
RYGT_TRACE_PROBE(login_checkEula, 0x2d315b0)
RYGT_TRACE_PROBE(login_isParentalLock, 0x2d31a70)
RYGT_TRACE_PROBE(login_getLastError, 0x2d31bf0)
RYGT_TRACE_PROBE(login_getRetMap, 0x2d31fd0)
RYGT_TRACE_PROBE(login_isWaitingUi, 0x2d329a0)
RYGT_TRACE_PROBE(login_getUiFunction, 0x2d32cd0)
RYGT_TRACE_PROBE(login_requestNpAuthorizationCode, 0x2d33210)
RYGT_TRACE_PROBE(login_step_auth_code, 0x2d337c0)
RYGT_TRACE_PROBE(login_step_auth_code_caller, 0x2d335e0)
RYGT_TRACE_PROBE(login_step_network_online, 0x2d36190)
RYGT_TRACE_PROBE(login_step_network_online_caller, 0x2d360c0)
RYGT_TRACE_PROBE(login_step_check_eula, 0x2d33f10)
RYGT_TRACE_PROBE(login_step_after_login, 0x2d34b10)
RYGT_TRACE_PROBE(login_step_after_login_caller, 0x2d36070)
// GT7's PSN web API wrapper: the user context is made on demand (0x30c9135 -> 0x30c9160, which
// first initialises the library through 0x30cb310); requests (0x30c91b0) fail with 0x80553404
// (PE-0553404) when it was never made.
RYGT_TRACE_PROBE(webapi_entry, 0x30c9135)
RYGT_TRACE_PROBE(webapi_user_context, 0x30c9160)
RYGT_TRACE_PROBE(webapi_initialize, 0x30cb310)
#undef RYGT_TRACE_PROBE

// Vegas client: applies a call's security scheme ("bearerAuth", "accessKeyAuth", "apiKeyAuth";
// third argument -> scheme string object at +8). Without a token or a sign-in under way, a
// bearerAuth call fails here with 0xce210717 (CE-210717) before anything is sent.
Sysv6 g_apply_auth = nullptr;
__attribute__((sysv_abi)) void* probe_client_sign_in(void*, void*, void*, void*, void*, void*);
std::atomic<bool> g_forced_sign_in{false};
__attribute__((sysv_abi)) void* probe_apply_auth(void* client, void* call, void* requirement, void* d, void* e, void* f) {
    void* result = g_apply_auth(client, call, requirement, d, e, f);
    auto code = static_cast<unsigned>(reinterpret_cast<std::uintptr_t>(result));
    if (code != 0) {
        const std::uint64_t scheme = guest_read(requirement, 0);
        game_log_line("vegas auth refused: scheme '%s' -> %#x",
            guest_string(reinterpret_cast<const unsigned char*>(scheme) + 8).c_str(), code);
    }
    // Experiment: nothing in this setup makes the client sign in, so sign in here, once, the way
    // the token manager's callback does (Client::Impl::signIn(client)), and check again.
    if (code == 0xce210717u && !g_forced_sign_in.exchange(true)) {
        game_log_line("forcing Client::Impl::signIn");
        // Called directly: Client::Impl::signIn is not hooked.
        const auto sign_in = reinterpret_cast<Sysv6>(reinterpret_cast<unsigned char*>(GetModuleHandleA(nullptr)) + 0x10000 + g_gt7->sign_in);
        sign_in(client, nullptr, nullptr, nullptr, nullptr, nullptr);
        result = g_apply_auth(client, call, requirement, d, e, f);
        code = static_cast<unsigned>(reinterpret_cast<std::uintptr_t>(result));
        game_log_line("after forced sign-in: auth -> %#x", code);
        // GT7's login would take its server record from the portal, which needs a token this setup
        // does not have. Sport mode needs the record (static_file_uri for its agreement), so one is
        // built here the way vegas::portal::ServerInfo's constructor (0x4611e0 in 1.71, 0x4c67a0 in
        // 1.73) does, with its url_variables left empty, and handed to Client::Impl::setServer.
        {
            auto* const image = reinterpret_cast<unsigned char*>(GetModuleHandleA(nullptr)) + 0x10000;
            const auto guest = [image](std::uintptr_t offset) { return reinterpret_cast<Sysv6>(image + offset); };
            const auto allocate = [&](std::uintptr_t size) { return static_cast<unsigned char*>(guest(g_gt7->allocate)(reinterpret_cast<void*>(size), nullptr, nullptr, nullptr, nullptr, nullptr)); };
            const auto call = [&](std::uintptr_t offset, void* a, void* b = nullptr) { guest(offset)(a, b, nullptr, nullptr, nullptr, nullptr); };
            const auto put = [](unsigned char* at, std::uint64_t value) { std::memcpy(at, &value, sizeof(value)); };
            auto* const info = allocate(0x110);
            std::memset(info, 0, 0x110);
            put(info, reinterpret_cast<std::uint64_t>(image + g_gt7->server_info_vtables[0]));
            put(info + 8, reinterpret_cast<std::uint64_t>(image + g_gt7->server_info_vtables[1]));
            for (const int capacity : {0x30, 0x58, 0xa0, 0xc8}) put(info + capacity, 0xf);
            for (const int uri : {0x60, 0x70, 0xd0, 0xe0}) call(g_gt7->uri_init, info + uri);
            put(info + 0xf0, reinterpret_cast<std::uint64_t>(image + g_gt7->server_info_vtables[2]));
            auto* const head = allocate(0x70);
            for (const int link : {0, 8, 0x10}) put(head + link, reinterpret_cast<std::uint64_t>(head));
            head[0x18] = 1;
            head[0x19] = 1;
            put(info + 0x100, reinterpret_cast<std::uint64_t>(head));
            char site[] = "https://www.gran-turismo.com";
            char assets[] = "https://asset.gt7.game.gran-turismo.com";
            const std::pair<int, char*> addresses[] = {{0x60, site}, {0x70, site}, {0xd0, assets}, {0xe0, assets}};
            for (const auto& [field, text] : addresses) {
                void* uri = allocate(0x120);
                call(g_gt7->uri_parser_init, uri);
                call(g_gt7->uri_parse, uri, text);
                call(g_gt7->uri_assign, info + field, &uri);
                call(g_gt7->uri_release, uri);
            }
            game_log_line("setting the Vegas server record");
            call(g_gt7->set_server, client, info);
            game_log_line("server record set");
        }
    }
    return result;
}

// GT7's network stack set-up for PSN's web API (sceNetPoolCreate, sceSslInit, sceHttp2Init): its
// arguments include the pool sizes it checks first.
Sysv6 g_net_stack_init = nullptr;
__attribute__((sysv_abi)) void* probe_net_stack_init(void* a, void* b, void* c, void* d, void* e, void* f) {
    void* result = g_net_stack_init(a, b, c, d, e, f);
    game_log_line("net stack init(%p, %p, %#llx, %#llx, %#llx, %#llx) -> %#llx", a, b,
        (unsigned long long)(std::uintptr_t)c, (unsigned long long)(std::uintptr_t)d, (unsigned long long)(std::uintptr_t)e,
        (unsigned long long)(std::uintptr_t)f, (unsigned long long)((std::uintptr_t)result & 0xff));
    if (a)
        game_log_line("  state: pool %d ssl %d http2 %d error %#x", (int)guest_read(a, 4, 4), (int)guest_read(a, 0xc, 4),
            (int)guest_read(a, 8, 4), (unsigned)guest_read(a, 0x10, 4));
    return result;
}

#define RYGT_INSTALL_PROBE(name, address) \
    g_##name = reinterpret_cast<Sysv6>(hook_gt7(address, reinterpret_cast<const void*>(&probe_##name)))

void install_gt7_probes() {
    g_report_api_failure = reinterpret_cast<Sysv6>(hook_gt7(g_gt7->report_api_failure, reinterpret_cast<const void*>(&probe_api_failure)));
    g_may_send = reinterpret_cast<Sysv6>(hook_gt7(g_gt7->may_send, reinterpret_cast<const void*>(&probe_may_send)));
    g_apply_auth = reinterpret_cast<Sysv6>(hook_gt7(g_gt7->apply_auth, reinterpret_cast<const void*>(&probe_apply_auth)));
    // The traced functions (RYGT_TRACE_PROBE) are not hooked: the relay keeps only rax and the six
    // register arguments, which breaks functions returning rax:rdx or taking stack arguments.
    g_net_stack_init = reinterpret_cast<Sysv6>(hook_gt7(g_gt7->net_stack_init, reinterpret_cast<const void*>(&probe_net_stack_init)));
}
#undef RYGT_INSTALL_PROBE

void install_game_log() {
    static std::once_flag once;
    std::call_once(once, [] {
        // RYGT_GAME_LOG=1, or game_log=1 in the game's <serial>.RyGT.ini.
        const char* enabled = std::getenv("RYGT_GAME_LOG");
        bool on = enabled && std::strcmp(enabled, "1") == 0;
        if (!enabled) {
            if (std::FILE* ini = std::fopen(RuntimeSettingsIni_nid_no_patch(), "r")) {
                char line[256];
                while (std::fgets(line, sizeof(line), ini))
                    if (std::strncmp(line, "game_log=1", 10) == 0) on = true;
                std::fclose(ini);
            }
        }
        if (!on) return;
        static const unsigned char prologue[] = {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x53};
        // The start of the function that applies a call's security scheme, the same in 1.71 and 1.73.
        static const unsigned char auth[] = {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x53, 0x50,
                                             0x4c, 0x8b, 0x2a, 0x48, 0x89, 0x75, 0xd0, 0x4d, 0x8b, 0x65, 0x18, 0x4d, 0x85, 0xe4};
        auto* const image = reinterpret_cast<unsigned char*>(GetModuleHandleA(nullptr)) + 0x10000;
        const auto starts_with = [image](std::uintptr_t elf_address, const unsigned char* bytes, std::size_t size) {
            return readable_code(image + elf_address, size) && std::memcmp(image + elf_address, bytes, size) == 0;
        };
        for (const Gt7Online& gt7 : kGt7Online)
            if (starts_with(gt7.logger, prologue, sizeof(prologue)) && starts_with(gt7.apply_auth, auth, sizeof(auth))) g_gt7 = &gt7;
        if (!g_gt7) {
            std::fprintf(stderr, "[online] GT7 game log: logger not found (not GT7 1.71 or 1.73)\n");
            return;
        }
        auto* const target = image + g_gt7->logger;
        g_guest_vsnprintf = reinterpret_cast<GuestVsnprintf>(
            reinterpret_cast<void*>(GetProcAddress(GetModuleHandleA("libc.prx"), "Q2V+iqvjgC0")));  // vsnprintf
        if (!g_guest_vsnprintf) {
            std::fprintf(stderr, "[online] GT7 game log: no vsnprintf in libc.prx\n");
            return;
        }
        g_game_log = std::fopen("gt7_game.log", "w");
        if (!g_game_log) return;
        if (!write_jump(target, reinterpret_cast<const void*>(&gt7_log))) return;
        std::fprintf(stderr, "[online] GT7 game log: writing gt7_game.log (GT7 %s)\n", g_gt7->version);
        install_gt7_probes();
    });
}

namespace {
// FEAT-GT7-359: GT7 1.73's profile photo, cover photo and profile texts without an online service, kept the
// way 1.71's offline patch keeps them: the same files in the save folder's APP_DATA.
//   offline_profile_<user>.bin                      the photos' numbers and the three texts (ProfileFile)
//   avatar/<number>/avatar.jpg, avatar_x2.jpg       the profile photo
//   playerPhoto/<number>/player.png                 the cover photo
//   driverPhoto/<number>/helmet.png, body.png, helmet_x2.png, body_x2.png
//                                                   the driver, sent by the game after a change of helmet or suit;
//                                                   the helmet becomes the profile photo too
// Settings > Profile > Profile Photo sends the cropped picture to the service (Vegas) and gets a record with
// the photo's number back; the profile then carries that number, and the menus ask for the picture by it.
// Offline the first step fails (CE-210717). Here the upload is answered with a number made here, the local
// profile (made by the offline patch) carries it, and a request for it gets the kept file.
// The texts are checked for bad words by PSN first, and the game drops them when that fails: offline the
// check answers that the text is fine.
// Every other upload and download runs as before. With RyGT online too, as in 1.71: its server keeps no
// photos, and it only sends a player their own profile. RYGT_GT7_OFFLINE_PROFILE=0 turns it off.
struct Gt7Profile {
    std::uintptr_t upload_task, profile_reply, photo_request, photo_request_progress, driver_request, driver_request_progress, download, download_list, word_check, update_profile;  // hooked
    std::uintptr_t allocate, ugc_construct, finish_request, data_construct, assign_string, release;
    std::uintptr_t ugc_holder_vtable, download_holder_vtable;
};
constexpr Gt7Profile kGt7Profile = {0x2e8e6f0, 0x39342f0, 0x3e489a0, 0x3e48b70, 0x3e4c5c0, 0x3e4c6d0, 0x15ba2b0, 0x15baa00, 0x31f20b0, 0x52367d9,
                                0x3fc4a60, 0x2576c0, 0x236d360, 0x253b10, 0x48370, 0x35d80, 0x58c6f88, 0x58c7f48};

// The photos: the game's type number, where they are kept, and where the profile file and the game's profile
// hold the number. An upload brings one picture, for the driver two (helmet, body); file i holds picture i
// modulo that count. The files are in the order of the game's own numbers for them.
struct PhotoKind {
    std::uint32_t type;
    const char *name, *folder;
    std::size_t pictures, file_count;
    const char* files[4];
    std::size_t slot, profile_field;
};
constexpr PhotoKind kPhotoKinds[] = {
    {0x16, "profile", "avatar", 1, 2, {"avatar.jpg", "avatar_x2.jpg"}, 0, 0},
    {0x18, "cover", "playerPhoto", 1, 1, {"player.png"}, 2, 0x108},
    {0x17, "driver", "driverPhoto", 2, 4, {"helmet.png", "body.png", "helmet_x2.png", "body_x2.png"}, 1, 0x118}};
// About Me, the greeting and the greeting after a race in the game's profile.
constexpr std::size_t kTextFields[] = {0xe0, 0x128, 0x150};
constexpr std::size_t kCountryField = 0x10;  // two capitals: the menus look the country's name up by them

// offline_profile_<user>.bin, as 1.71's offline patch writes it.
struct ProfileFile {
    std::uint32_t magic, version;
    std::uint64_t photos[3];  // profile photo, driver photo, cover photo; 0: none
    std::uint32_t lengths[3];
    char texts[3][0x400];
    std::uint32_t checksum;  // FNV-1a of everything before it
};
static_assert(sizeof(ProfileFile) == 0xc30 && offsetof(ProfileFile, checksum) == 0xc2c);
constexpr std::uint32_t kProfileMagic = 0x31465047;  // "GPF1"
constexpr std::size_t kAvatar = 0, kDriver = 2;

void photo_log(const char* format, ...) {
    char text[600];
    va_list arguments;
    va_start(arguments, format);
    std::vsnprintf(text, sizeof(text), format, arguments);
    va_end(arguments);
    std::fprintf(stderr, "[photo] %s\n", text);
    std::fflush(stderr);
}

// The game's folders as libkernel knows them.
struct GuestFiles {
    int(APS5_VABI* open)(const char*, int, std::uint16_t) = nullptr;
    std::int64_t(APS5_VABI* read)(int, void*, std::size_t) = nullptr;
    std::int64_t(APS5_VABI* write)(int, const void*, std::size_t) = nullptr;
    int(APS5_VABI* close)(int) = nullptr;
    int(APS5_VABI* mkdir)(const char*, std::uint16_t) = nullptr;
    int(APS5_VABI* unlink)(const char*) = nullptr;
    int(APS5_VABI* rename)(const char*, const char*) = nullptr;
    int(APS5_VABI* rmdir)(const char*) = nullptr;
    bool ready = false;
};
const GuestFiles& guest_files() {
    static const GuestFiles files = [] {
        GuestFiles f;
        const HMODULE kernel = GetModuleHandleA("libkernel.prx");
        if (!kernel) return f;
        const auto find = [kernel](auto& slot, const char* nid) {
            slot = reinterpret_cast<std::remove_reference_t<decltype(slot)>>(reinterpret_cast<void*>(GetProcAddress(kernel, nid)));
            return slot != nullptr;
        };
        const bool found[] = {find(f.open, "1G3lF1Gg1k8"), find(f.read, "Cg4srZ6TKbU"), find(f.write, "4wSze92BhLI"),
                              find(f.close, "UK2Tl2DWUns"), find(f.mkdir, "1-LFLmRFxxM"), find(f.unlink, "AUXVxWeJU-A"),
                              find(f.rename, "52NcYU9+lEo"), find(f.rmdir, "naInUjYt3so")};
        f.ready = std::all_of(std::begin(found), std::end(found), [](bool ok) { return ok; });
        return f;
    }();
    return files;
}

bool guest_read_file(const std::string& path, std::vector<unsigned char>& data) {
    const GuestFiles& files = guest_files();
    if (!files.ready) return false;
    const int file = files.open(path.c_str(), 0, 0);
    if (file < 0) return false;
    data.clear();
    std::vector<unsigned char> block(0x10000);
    std::int64_t got = 0;
    while (data.size() < 0x2000000 && (got = files.read(file, block.data(), block.size())) > 0)
        data.insert(data.end(), block.begin(), block.begin() + static_cast<std::ptrdiff_t>(got));
    files.close(file);
    return got == 0 && !data.empty();
}

bool guest_write_file(const std::string& path, const void* data, std::size_t size) {
    const GuestFiles& files = guest_files();
    if (!files.ready) return false;
    const int file = files.open(path.c_str(), 0x601, 0777);  // write, create, truncate
    if (file < 0) return false;
    std::size_t done = 0;
    while (done < size) {
        const std::int64_t wrote = files.write(file, static_cast<const unsigned char*>(data) + done, size - done);
        if (wrote <= 0) break;
        done += static_cast<std::size_t>(wrote);
    }
    return files.close(file) >= 0 && done == size;
}

// GT7's own names for its folders, as libkernel wants them.
std::string kernel_path(const std::string& path) {
    if (path.rfind("/APP_DATA/", 0) == 0) return "/download0" + path;
    if (path.rfind("/APP_CACHE/", 0) == 0) return "/temp0/" + path.substr(11);
    return path;
}

constexpr char kProfileFolder[] = "/APP_DATA";
std::mutex g_profile_mutex;
ProfileFile g_profile{};
bool g_profile_loaded = false;

std::string photo_folder(std::size_t kind, std::uint64_t id) {
    return std::string(kProfileFolder) + "/" + kPhotoKinds[kind].folder + "/" + std::to_string(id);
}
std::string photo_path(std::size_t kind, std::uint64_t id, std::size_t file) {
    return photo_folder(kind, id) + "/" + kPhotoKinds[kind].files[file < kPhotoKinds[kind].file_count ? file : 0];
}

std::string profile_path(const char* extension) {
    int user = 0x10000000;
    if (const HMODULE users = GetModuleHandleA("libSceUserService.prx"))
        if (const auto initial = reinterpret_cast<int(APS5_VABI*)(int*)>(reinterpret_cast<void*>(GetProcAddress(users, "CdWp0oHWGr0"))))
            if (initial(&user) != 0) user = 0x10000000;
    char name[64];
    std::snprintf(name, sizeof(name), "/offline_profile_%08x.%s", static_cast<unsigned>(user), extension);
    return kernel_path(kProfileFolder + std::string(name));
}

std::uint32_t profile_checksum(const ProfileFile& profile) {
    std::uint32_t hash = 0x811c9dc5;
    const auto* const bytes = reinterpret_cast<const unsigned char*>(&profile);
    for (std::size_t i = 0; i < offsetof(ProfileFile, checksum); ++i) hash = (hash ^ bytes[i]) * 0x1000193;
    return hash;
}

// The kept profile, with g_profile_mutex held. A file that is missing or damaged counts as empty.
ProfileFile& kept_profile() {
    if (!g_profile_loaded && guest_files().ready) {
        g_profile_loaded = true;
        std::vector<unsigned char> data;
        ProfileFile read{};
        bool good = guest_read_file(profile_path("bin"), data) && data.size() == sizeof(read);
        if (good) {
            std::memcpy(&read, data.data(), sizeof(read));
            good = read.magic == kProfileMagic && read.version == 1 && read.checksum == profile_checksum(read) &&
                   std::all_of(std::begin(read.lengths), std::end(read.lengths), [](std::uint32_t length) { return length < 0x400; });
        }
        g_profile = good ? read : ProfileFile{};
        // The game empties its photo folders when another version of it used this save.
        std::vector<unsigned char> picture;
        for (std::size_t kind = 0; kind < std::size(kPhotoKinds); ++kind) {
            std::uint64_t& id = g_profile.photos[kPhotoKinds[kind].slot];
            if (id != 0 && !guest_read_file(kernel_path(photo_path(kind, id, 0)), picture)) id = 0;
        }
    }
    return g_profile;
}

bool keep_profile(ProfileFile profile) {
    profile.magic = kProfileMagic;
    profile.version = 1;
    profile.checksum = profile_checksum(profile);
    const std::string temporary = profile_path("tmp"), path = profile_path("bin");
    if (!guest_write_file(temporary, &profile, sizeof(profile)) || guest_files().rename(temporary.c_str(), path.c_str()) < 0) return false;
    g_profile = profile;
    return true;
}

std::uint64_t current_photo(std::size_t kind) { return kept_profile().photos[kPhotoKinds[kind].slot]; }

void remove_photo(std::size_t kind, std::uint64_t id) {
    if (id == 0) return;
    for (std::size_t i = 0; i < kPhotoKinds[kind].file_count; ++i) guest_files().unlink(kernel_path(photo_path(kind, id, i)).c_str());
    guest_files().rmdir(kernel_path(photo_folder(kind, id)).c_str());
}

// Writes a new photo's files and returns its number, 0 when that failed. As in 1.71 the number is the type
// above 47 bits of the time in microseconds.
std::uint64_t save_photo(std::size_t kind, std::uint64_t time, const std::vector<std::vector<unsigned char>>& pictures) {
    const PhotoKind& photo = kPhotoKinds[kind];
    const std::uint64_t id = std::uint64_t{photo.type} << 47 | (time & 0x7fffffffffff);
    guest_files().mkdir(kernel_path(std::string(kProfileFolder) + "/" + photo.folder).c_str(), 0777);
    guest_files().mkdir(kernel_path(photo_folder(kind, id)).c_str(), 0777);
    for (std::size_t i = 0; i < photo.file_count; ++i) {
        const auto& picture = pictures[i % photo.pictures];
        if (!guest_write_file(kernel_path(photo_path(kind, id, i)), picture.data(), picture.size())) {
            remove_photo(kind, id);
            return 0;
        }
    }
    return id;
}

// One picture of an upload: a file (string at +8) or memory (+0x28, size at +0x30); its name at +0x50.
bool upload_picture(const unsigned char* target, std::string& name, std::vector<unsigned char>& data) {
    name = guest_text(reinterpret_cast<const char*>(guest_read(target, 0x50)));
    const std::string file = guest_string(target + 8);
    if (guest_read(target, 0x18) != 0) {
        return guest_read_file(kernel_path(file), data);
    }
    const auto* memory = reinterpret_cast<const unsigned char*>(guest_read(target, 0x28));
    const std::uint64_t size = guest_read(target, 0x30);
    if (!memory || size == 0 || size > 0x2000000) return false;
    data.assign(memory, memory + size);
    return true;
}

// True when the upload was answered here; false leaves it to the game. (The hooks themselves only pass
// on: the work is in functions with the host's calling convention.)
[[gnu::noinline]] bool answer_upload(void* task, void* state_reference) {
    const int type = static_cast<int>(guest_read(task, 0x2b0, 4));
    std::size_t kind = 0;
    while (kind < std::size(kPhotoKinds) && kPhotoKinds[kind].type != static_cast<std::uint32_t>(type)) ++kind;
    if (kind == std::size(kPhotoKinds)) return false;

    // The game sends its pictures in one size; the service makes the others from them.
    std::vector<std::vector<unsigned char>> pictures;
    const auto* target = reinterpret_cast<const unsigned char*>(guest_read(task, 0x3b8));
    const auto* const end = reinterpret_cast<const unsigned char*>(guest_read(task, 0x3c0));
    for (int count = 0; target && target < end && count < 8; target += 0x58, ++count) {
        std::string name;
        std::vector<unsigned char> data;
        if (upload_picture(target, name, data) && name.find("_x2") == std::string::npos) pictures.push_back(std::move(data));
    }
    void* const state = reinterpret_cast<void*>(guest_read(state_reference, 0));
    if (pictures.size() != kPhotoKinds[kind].pictures || !state) {
        photo_log("%s photo: %zu pictures found, left to the game", kPhotoKinds[kind].name, pictures.size());
        return false;
    }

    const auto now = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::system_clock::now().time_since_epoch()).count());
    std::uint64_t id = 0;
    {
        std::lock_guard<std::mutex> lk(g_profile_mutex);
        const ProfileFile before = kept_profile();
        ProfileFile profile = before;
        id = save_photo(kind, now, pictures);
        profile.photos[kPhotoKinds[kind].slot] = id;
        // The driver's helmet is the new profile photo.
        const std::uint64_t helmet = kind == kDriver && id != 0 ? save_photo(kAvatar, now, pictures) : 0;
        if (helmet != 0) profile.photos[kPhotoKinds[kAvatar].slot] = helmet;
        const bool saved = id != 0 && (kind != kDriver || helmet != 0) && keep_profile(profile);
        photo_log("%s photo %llu: %s", kPhotoKinds[kind].name, static_cast<unsigned long long>(id), saved ? "saved" : "NOT saved");
        for (const std::size_t one : {kind, kAvatar}) {
            const std::size_t slot = kPhotoKinds[one].slot;
            if (before.photos[slot] != profile.photos[slot]) remove_photo(one, saved ? before.photos[slot] : profile.photos[slot]);
            if (kind != kDriver) break;
        }
        if (!saved) return false;
    }

    // What the task does after a successful upload: a shared vegas::ugc::Ugc (its count block first) goes
    // into the request's state, and the request is finished.
    auto* const image = reinterpret_cast<unsigned char*>(GetModuleHandleA(nullptr)) + 0x10000;
    const auto guest = [image](std::uintptr_t offset) { return reinterpret_cast<Sysv6>(image + offset); };
    auto* const holder = static_cast<unsigned char*>(
        guest(kGt7Profile.allocate)(reinterpret_cast<void*>(std::uintptr_t{0x2e0}), nullptr, nullptr, nullptr, nullptr, nullptr));
    std::memset(holder, 0, 0x2e0);
    const std::uint64_t vtable = reinterpret_cast<std::uint64_t>(image + kGt7Profile.ugc_holder_vtable), counts = 0x100000001;
    std::memcpy(holder, &vtable, sizeof(vtable));
    std::memcpy(holder + 8, &counts, sizeof(counts));
    unsigned char* const ugc = holder + 0x10;
    guest(kGt7Profile.ugc_construct)(ugc, nullptr, nullptr, nullptr, nullptr, nullptr);
    const std::uint32_t scope = static_cast<std::uint32_t>(guest_read(task, 0x234, 4)), status = 2 /* open */;
    std::memcpy(ugc + 0x100, &id, sizeof(id));
    std::memcpy(ugc + 0x23c, &scope, sizeof(scope));
    std::memcpy(ugc + 0x240, &status, sizeof(status));
    std::memcpy(ugc + 0x298, &type, sizeof(type));
    auto* const result = static_cast<unsigned char*>(state) + 0x190;
    std::memcpy(result, &ugc, sizeof(ugc));
    std::memcpy(result + 8, &holder, sizeof(holder));
    guest(kGt7Profile.finish_request)(state, nullptr, nullptr, nullptr, nullptr, nullptr);
    return true;
}

Sysv6 g_upload_task = nullptr;
__attribute__((sysv_abi)) void* probe_upload_task(void* task, void* state_reference, void* c, void* d, void* e, void* f) {
    if (answer_upload(task, state_reference)) return nullptr;
    return g_upload_task(task, state_reference, c, d, e, f);
}

// FIX-GT7-916: the country chosen in the launcher (player 1's np_country in user/users.json), in capitals. Empty
// for "us": that is the launcher's Default, which leaves GT7 its globe offline.
std::string read_chosen_country() {
    char path[MAX_PATH] = {};
    const DWORD length = GetModuleFileNameA(nullptr, path, MAX_PATH);
    if (length == 0 || length >= MAX_PATH) return {};
    std::string file(path, length);
    file.resize(file.find_last_of("\\/") + 1);
    file += "user/users.json";
    std::FILE* const in = std::fopen(file.c_str(), "rb");
    if (!in) return {};
    std::string text(0x10000, '\0');
    text.resize(std::fread(text.data(), 1, text.size(), in));
    std::fclose(in);
    // The value of a key of one player, without quotes.
    const auto value = [](const std::string& player, const char* key) -> std::string {
        std::size_t at = player.find(key);
        if (at == std::string::npos || (at = player.find(':', at)) == std::string::npos) return {};
        const std::size_t first = player.find_first_not_of(" \t\r\n\"", at + 1);
        if (first == std::string::npos) return {};
        return player.substr(first, player.find_first_of(" \t\r\n\",}", first) - first);
    };
    // A player is an object without objects in it.
    for (std::size_t end = text.find('}'); end != std::string::npos; end = text.find('}', end + 1)) {
        const std::size_t start = text.rfind('{', end);
        if (start == std::string::npos) continue;
        const std::string player = text.substr(start, end - start + 1);
        if (value(player, "\"player_index\"") != "1") continue;
        std::string code = value(player, "\"np_country\"");
        if (code.size() != 2) return {};
        for (char& c : code) {
            c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
            if (c < 'A' || c > 'Z') return {};
        }
        return code == "US" ? std::string{} : code;
    }
    return {};
}
const std::string& chosen_country() {
    static const std::string country = read_chosen_country();
    return country;
}

// Offline GT7 writes "UN" (a globe) for the player in the race list, the results and on the helmet. The launcher
// puts the chosen country there in 1.71 (loader/PlayerProfile.cs); this is the same place in 1.73:
// lea rsi, ["UN"]; mov edx, 4; mov rdi, r15; call memcpy becomes mov dword [r15], "<CC>"; jmp behind it.
bool write_chosen_country() {
    static const unsigned char before[] = {0x48, 0x8d, 0x35, 0x41, 0x54, 0x97, 0x00, 0xba, 0x04, 0x00, 0x00, 0x00, 0x4c, 0x89, 0xff, 0xe8, 0x25, 0x61, 0x47, 0x00};
    unsigned char after[] = {0x41, 0xc7, 0x07, 0, 0, 0, 0, 0xe9, 0x83, 0xfd, 0xff, 0xff, 0x0f, 0x1f, 0x84, 0x00, 0x00, 0x00, 0x00, 0x00};
    static_assert(sizeof(before) == sizeof(after));
    const std::string& country = chosen_country();
    if (country.empty()) return false;
    after[3] = static_cast<unsigned char>(country[0]);
    after[4] = static_cast<unsigned char>(country[1]);
    auto* const code = reinterpret_cast<unsigned char*>(GetModuleHandleA(nullptr)) + 0x10000 + 0x3b4e947;
    if (!readable_code(code, sizeof(before)) || std::memcmp(code, before, sizeof(before)) != 0) return false;
    DWORD old = 0;
    if (!VirtualProtect(code, sizeof(after), PAGE_EXECUTE_READWRITE, &old)) return false;
    std::memcpy(code, after, sizeof(after));
    VirtualProtect(code, sizeof(after), old, &old);
    FlushInstructionCache(GetCurrentProcess(), code, sizeof(after));
    return true;
}

// The account's country while signed in (RyGT online), which the game asks for the flag on helmets and suits too,
// else the chosen one. Two libraries have this function; the game takes the first one it loads.
std::string account_country() {
    for (const char* library : {"libSceNpAuth.prx", "libSceNpManager.prx"}) {
        const HMODULE module = GetModuleHandleA(library);
        const auto get = module ? reinterpret_cast<int(APS5_VABI*)(int, void*)>(
            reinterpret_cast<void*>(GetProcAddress(module, "JT+t00a3TxA"))) : nullptr;  // sceNpGetAccountCountryA
        if (!get) continue;
        char code[16] = {};
        if (get(0x10000000, code) != 0 || ::strnlen(code, sizeof(code)) != 2) return chosen_country();
        for (int i = 0; i < 2; ++i) code[i] = static_cast<char>(std::toupper(static_cast<unsigned char>(code[i])));
        return code;
    }
    return chosen_country();
}

// The offline patch's answer to "get user profile": fourth argument, the profile at +8, with an optional
// number (value, then "is set") for each photo and the texts' strings.
[[gnu::noinline]] void add_photo_to_profile(void* success, void* reply) {
    if (!reply || guest_read(success, 0, 1) == 0) return;
    unsigned char* const country = static_cast<unsigned char*>(reply) + 8 + kCountryField;
    if (guest_read(country, 0x18) == 0)
        if (const std::string code = account_country(); !code.empty())
            reinterpret_cast<Sysv6>(reinterpret_cast<unsigned char*>(GetModuleHandleA(nullptr)) + 0x10000 + kGt7Profile.assign_string)(
                country, const_cast<char*>(code.data()), reinterpret_cast<void*>(code.size()), nullptr, nullptr, nullptr);
    std::lock_guard<std::mutex> lk(g_profile_mutex);
    for (std::size_t kind = 0; kind < std::size(kPhotoKinds); ++kind)
        if (const std::uint64_t id = current_photo(kind)) {
            auto* const field = static_cast<unsigned char*>(reply) + 8 + kPhotoKinds[kind].profile_field;
            std::memcpy(field, &id, sizeof(id));
            field[8] = 1;
        }
    const ProfileFile& profile = kept_profile();
    auto* const image = reinterpret_cast<unsigned char*>(GetModuleHandleA(nullptr)) + 0x10000;
    for (std::size_t i = 0; i < std::size(kTextFields); ++i)
        if (profile.lengths[i] != 0)
            reinterpret_cast<Sysv6>(image + kGt7Profile.assign_string)(static_cast<unsigned char*>(reply) + 8 + kTextFields[i],
                const_cast<char*>(profile.texts[i]), reinterpret_cast<void*>(std::uintptr_t{profile.lengths[i]}), nullptr, nullptr, nullptr);
}
Sysv6 g_profile_reply = nullptr;
__attribute__((sysv_abi)) void* probe_profile_reply(void* promise, void* success, void* request, void* reply, void* error, void* f) {
    add_photo_to_profile(success, reply);
    return g_profile_reply(promise, success, request, reply, error, f);
}

// The menus' request for a profile or driver photo: number, wanted files (a vector of ints at +8/+0x10, as in
// PhotoKind::files) and the function to call with the files found.
[[gnu::noinline]] bool answer_photo_request(std::size_t kind, std::uint64_t id, void* sizes, void* callback) {
    std::string paths[4];
    unsigned char files[4][0x40] = {};
    std::size_t count = 0;
    {
        std::lock_guard<std::mutex> lk(g_profile_mutex);
        if (id == 0 || id != current_photo(kind)) return false;
        const std::uint64_t first = guest_read(sizes, 8), last = guest_read(sizes, 0x10);
        const std::uint64_t function = guest_read(callback, 0x20);
        count = static_cast<std::size_t>((last - first) / 4);
        if (last <= first || count > 4 || function == 0) return false;
        for (std::size_t i = 0; i < count; ++i)
            paths[i] = photo_path(kind, id, static_cast<std::size_t>(guest_read(reinterpret_cast<const void*>(first), i * 4, 4)));
    }
    for (std::size_t i = 0; i < count; ++i) {
        // Resource: path (a string), memory, type (1: a file) and error, changed.
        const char* const text = paths[i].c_str();
        const std::uint64_t length = paths[i].size(), type = 1;
        std::memcpy(files[i] + 8, &text, sizeof(text));
        std::memcpy(files[i] + 0x18, &length, sizeof(length));
        std::memcpy(files[i] + 0x20, &length, sizeof(length));
        std::memcpy(files[i] + 0x30, &type, sizeof(type));
        files[i][0x38] = 1;
    }
    void* list[4] = {nullptr, files, files + count, files + count};
    void* const function = reinterpret_cast<void*>(guest_read(callback, 0x20));
    const auto call = reinterpret_cast<Sysv6>(guest_read(reinterpret_cast<const void*>(guest_read(function, 0)), 0x10));
    call(function, list, nullptr, nullptr, nullptr, nullptr);
    return true;
}

Sysv6 g_photo_request = nullptr;
__attribute__((sysv_abi)) void* probe_photo_request(void* id, void* sizes, void* callback, void* d, void* e, void* f) {
    if (answer_photo_request(kAvatar, reinterpret_cast<std::uint64_t>(id), sizes, callback)) return nullptr;
    return g_photo_request(id, sizes, callback, d, e, f);
}
Sysv6 g_photo_request_progress = nullptr;
__attribute__((sysv_abi)) void* probe_photo_request_progress(void* id, void* sizes, void* callback, void* d, void* e, void* f) {
    if (answer_photo_request(kAvatar, reinterpret_cast<std::uint64_t>(id), sizes, callback)) return nullptr;
    return g_photo_request_progress(id, sizes, callback, d, e, f);
}
Sysv6 g_driver_request = nullptr;
__attribute__((sysv_abi)) void* probe_driver_request(void* id, void* files, void* callback, void* d, void* e, void* f) {
    if (answer_photo_request(kDriver, reinterpret_cast<std::uint64_t>(id), files, callback)) return nullptr;
    return g_driver_request(id, files, callback, d, e, f);
}
Sysv6 g_driver_request_progress = nullptr;
__attribute__((sysv_abi)) void* probe_driver_request_progress(void* id, void* files, void* callback, void* d, void* e, void* f) {
    if (answer_photo_request(kDriver, reinterpret_cast<std::uint64_t>(id), files, callback)) return nullptr;
    return g_driver_request_progress(id, files, callback, d, e, f);
}

std::string livery_picture(const unsigned char* request);

// The scripts' general download: a record's type, number (+8) and file name (string at +0x10). The path
// of the kept file, or nothing when it is not one of ours.
std::string kept_file(const unsigned char* request) {
    const auto type = static_cast<std::uint32_t>(guest_read(request, 0, 4));
    const std::uint64_t id = guest_read(request, 8);
    std::size_t kind = 0;
    while (kind < std::size(kPhotoKinds) && kPhotoKinds[kind].type != type) ++kind;
    if (kind == std::size(kPhotoKinds) || id == 0) return livery_picture(request);
    const std::string name = guest_string(request + 0x18);
    std::lock_guard<std::mutex> lk(g_profile_mutex);
    if (id != current_photo(kind)) return {};
    const PhotoKind& photo = kPhotoKinds[kind];
    const auto* const end = photo.files + photo.file_count;
    const auto* const file = std::find_if(photo.files, end, [&name](const char* one) { return name == one; });
    return photo_path(kind, id, file != end ? static_cast<std::size_t>(file - photo.files) : 0);
}

// A download's reply, as the game makes it: a counted block with the file's path (string at +0x18), the
// record's number (+0xf0), its type (+0xf8) and the file's name (string at +0x100).
unsigned char* make_download_reply(const unsigned char* request, const std::string& path) {
    auto* const image = reinterpret_cast<unsigned char*>(GetModuleHandleA(nullptr)) + 0x10000;
    const auto guest = [image](std::uintptr_t offset) { return reinterpret_cast<Sysv6>(image + offset); };
    const auto assign = [&guest](void* string, const std::string& text) {
        guest(kGt7Profile.assign_string)(string, const_cast<char*>(text.c_str()), reinterpret_cast<void*>(text.size()), nullptr, nullptr, nullptr);
    };
    auto* const holder = static_cast<unsigned char*>(
        guest(kGt7Profile.allocate)(reinterpret_cast<void*>(std::uintptr_t{0x138}), nullptr, nullptr, nullptr, nullptr, nullptr));
    std::memset(holder, 0, 0x138);
    const std::uint64_t vtable = reinterpret_cast<std::uint64_t>(image + kGt7Profile.download_holder_vtable), counts = 0x100000001, room = 15;
    std::memcpy(holder, &vtable, sizeof(vtable));
    std::memcpy(holder + 8, &counts, sizeof(counts));
    unsigned char* const reply = holder + 0x10;
    guest(kGt7Profile.data_construct)(reply, nullptr, nullptr, nullptr, nullptr, nullptr);
    assign(reply + 0x18, path);
    std::memcpy(reply + 0xf0, request + 8, 8);
    std::memcpy(reply + 0xf8, request, 4);
    std::memcpy(reply + 0x120, &room, sizeof(room));
    assign(reply + 0x100, guest_string(request + 0x18));
    return holder;
}

void release_download_reply(unsigned char* holder) {
    auto* const image = reinterpret_cast<unsigned char*>(GetModuleHandleA(nullptr)) + 0x10000;
    reinterpret_cast<Sysv6>(image + kGt7Profile.release)(holder, nullptr, nullptr, nullptr, nullptr, nullptr);
}

// Calls a download's function: success, the request's number, the reply and the error.
bool call_download_function(void* callback, void* reply) {
    void* const function = reinterpret_cast<void*>(guest_read(callback, 0x20));
    if (!function) return false;
    unsigned char success = 1;
    std::uint64_t number = 0;
    std::uint32_t error = 0;
    const auto call = reinterpret_cast<Sysv6>(guest_read(reinterpret_cast<const void*>(guest_read(function, 0)), 0x10));
    call(function, &success, &number, reply, &error, nullptr);
    return true;
}

[[gnu::noinline]] bool answer_download(const void* request, void* callback) {
    const auto* const wanted = static_cast<const unsigned char*>(request);
    const std::string path = kept_file(wanted);
    if (path.empty() || guest_read(callback, 0x20) == 0) return false;
    unsigned char* const holder = make_download_reply(wanted, path);
    const bool answered = call_download_function(callback, holder + 0x10);
    release_download_reply(holder);
    return answered;
}
Sysv6 g_download = nullptr;
__attribute__((sysv_abi)) void* probe_download(void* request, void* callback, void* c, void* d, void* e, void* f) {
    if (answer_download(request, callback)) return nullptr;
    return g_download(request, callback, c, d, e, f);
}

// The same for a list (a vector of requests, 0x38 bytes each). Answered here when every file is ours.
[[gnu::noinline]] bool answer_download_list(const void* request, void* callback) {
    const auto* const first = reinterpret_cast<const unsigned char*>(guest_read(request, 8));
    const auto* const last = reinterpret_cast<const unsigned char*>(guest_read(request, 0x10));
    if (!first || last <= first || last - first > 8 * 0x38 || guest_read(callback, 0x20) == 0) return false;
    std::vector<std::string> paths;
    for (const unsigned char* one = first; one < last; one += 0x38) {
        paths.push_back(kept_file(one));
        if (paths.back().empty()) return false;
    }
    // The reply: a vector of {reply, its counted block, -, error}.
    std::vector<std::array<std::uint64_t, 4>> entries;
    std::vector<unsigned char*> holders;
    for (std::size_t i = 0; i < paths.size(); ++i) {
        holders.push_back(make_download_reply(first + i * 0x38, paths[i]));
        entries.push_back({reinterpret_cast<std::uint64_t>(holders.back() + 0x10), reinterpret_cast<std::uint64_t>(holders.back()), 0, 0});
    }
    void* reply[4] = {nullptr, entries.data(), entries.data() + entries.size(), entries.data() + entries.size()};
    const bool answered = call_download_function(callback, reply);
    for (unsigned char* holder : holders) release_download_reply(holder);
    return answered;
}
Sysv6 g_download_list = nullptr;
__attribute__((sysv_abi)) void* probe_download_list(void* request, void* callback, void* c, void* d, void* e, void* f) {
    if (answer_download_list(request, callback)) return nullptr;
    return g_download_list(request, callback, c, d, e, f);
}

// The word check's work (first argument: the text's string at +0x10; second: the request). Its result:
// "was changed" at +0x188, the text at +0x190 and the text without bad words at +0x1b8.
Sysv6 g_word_check = nullptr;
[[gnu::noinline]] bool answer_word_check(const void* work, void* request_reference) {
    auto* const request = reinterpret_cast<unsigned char*>(guest_read(request_reference, 0));
    if (!request) return false;
    auto* const image = reinterpret_cast<unsigned char*>(GetModuleHandleA(nullptr)) + 0x10000;
    const auto guest = [image](std::uintptr_t offset) { return reinterpret_cast<Sysv6>(image + offset); };
    std::string text = guest_string(static_cast<const unsigned char*>(work) + 0x18);
    for (const std::size_t field : {std::size_t{0x190}, std::size_t{0x1b8}})
        guest(kGt7Profile.assign_string)(request + field, text.data(), reinterpret_cast<void*>(text.size()), nullptr, nullptr, nullptr);
    request[0x188] = 0;
    guest(kGt7Profile.finish_request)(request, nullptr, nullptr, nullptr, nullptr, nullptr);
    return true;
}
__attribute__((sysv_abi)) void* probe_word_check(void* work, void* request, void* c, void* d, void* e, void* f) {
    if (answer_word_check(work, request)) return nullptr;
    return g_word_check(work, request, c, d, e, f);
}

// The offline patch's own "update user profile": second argument, the request at +8, with an optional string
// (0x30 bytes each from +8, "is set" at its +0x28) for each text, then the nickname. The patch keeps all four in a
// file of its own; the texts go into the profile file too.
[[gnu::noinline]] void keep_texts(const void* arguments) {
    const auto* const request = reinterpret_cast<const unsigned char*>(guest_read(arguments, 8));
    if (!request) return;
    std::lock_guard<std::mutex> lk(g_profile_mutex);
    ProfileFile profile = kept_profile();
    bool changed = false;
    for (std::size_t i = 0; i < std::size(kTextFields); ++i) {
        const unsigned char* const field = request + 8 + i * 0x30;
        if (guest_read(field, 0x28, 1) == 0) continue;
        const std::string text = guest_string(field + 8);
        if (text.size() >= sizeof(profile.texts[i])) return;
        std::memset(profile.texts[i], 0, sizeof(profile.texts[i]));
        std::memcpy(profile.texts[i], text.data(), text.size());
        profile.lengths[i] = static_cast<std::uint32_t>(text.size());
        changed = true;
    }
    if (changed) photo_log("profile texts: %s", keep_profile(profile) ? "saved" : "NOT saved");
}
Sysv6 g_update_profile = nullptr;
__attribute__((sysv_abi)) void* probe_update_profile(void* promise, void* arguments, void* c, void* d, void* e, void* f) {
    keep_texts(arguments);
    return g_update_profile(promise, arguments, c, d, e, f);
}

void install_offline_profile() {
    static std::once_flag once;
    std::call_once(once, [] {
        const char* off = std::getenv("RYGT_GT7_OFFLINE_PROFILE");
        if (off && off[0] == '0') return;
        // The first bytes of each function used, as 1.73 has them.
        static const unsigned char upload[] = {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x53, 0x48, 0x81, 0xec, 0xa8, 0x01, 0x00, 0x00};
        static const unsigned char profile[] = {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x53, 0x48, 0x81, 0xec, 0x38, 0x02, 0x00, 0x00};
        static const unsigned char request[] = {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x53, 0x48, 0x83, 0xec, 0x38, 0x48, 0x8b, 0x05};
        static const unsigned char driver[] = {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x53, 0x48, 0x83, 0xec, 0x48, 0x48, 0x8b, 0x05};
        static const unsigned char progress[] = {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x53, 0x48, 0x83, 0xec, 0x48, 0x48, 0x8b, 0x05};
        static const unsigned char construct[] = {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x53, 0x48, 0x83, 0xec, 0x28, 0x48, 0x8b, 0x05};
        static const unsigned char finish[] = {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x53, 0x48, 0x83, 0xec, 0x28, 0x4c, 0x8b, 0x3d};
        static const unsigned char download[] = {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x53, 0x48, 0x81, 0xec, 0xc8, 0x00, 0x00, 0x00, 0x4c, 0x8b, 0x25};
        static const unsigned char list[] = {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x53, 0x48, 0x81, 0xec, 0xc8, 0x00, 0x00, 0x00, 0x4c, 0x8b, 0x2d};
        static const unsigned char words[] = {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x53, 0x48, 0x81, 0xec, 0x88, 0x02, 0x00, 0x00};
        static const unsigned char update[] = {0x53, 0x48, 0x89, 0xfb, 0x48, 0x83, 0xec, 0x20, 0x48, 0x85, 0xf6};
        static const unsigned char data[] = {0x55, 0x48, 0x89, 0xe5, 0x41, 0x56, 0x53, 0x48, 0x89, 0xfb, 0xb8, 0x0f, 0x00, 0x00, 0x00};
        static const unsigned char assign[] = {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x53, 0x48, 0x83, 0xec, 0x28};
        auto* const image = reinterpret_cast<unsigned char*>(GetModuleHandleA(nullptr)) + 0x10000;
        const auto is = [image](std::uintptr_t offset, const auto& bytes) {
            return readable_code(image + offset, sizeof(bytes)) && std::memcmp(image + offset, bytes, sizeof(bytes)) == 0;
        };
        if (!is(kGt7Profile.upload_task, upload) || !is(kGt7Profile.profile_reply, profile) || !is(kGt7Profile.photo_request, request) ||
            !is(kGt7Profile.photo_request_progress, progress) || !is(kGt7Profile.driver_request, driver) || !is(kGt7Profile.driver_request_progress, driver) ||
            !is(kGt7Profile.ugc_construct, construct) || !is(kGt7Profile.finish_request, finish) ||
            !is(kGt7Profile.download, download) || !is(kGt7Profile.download_list, list) || !is(kGt7Profile.data_construct, data) ||
            !is(kGt7Profile.assign_string, assign) || !is(kGt7Profile.word_check, words) ||
            !is(kGt7Profile.update_profile, update))
            return;
        // Each original is known before its hook can be reached.
        const bool hooked = hook_gt7(kGt7Profile.upload_task, reinterpret_cast<const void*>(&probe_upload_task), &g_upload_task) &&
                            hook_gt7(kGt7Profile.profile_reply, reinterpret_cast<const void*>(&probe_profile_reply), &g_profile_reply) &&
                            hook_gt7(kGt7Profile.photo_request, reinterpret_cast<const void*>(&probe_photo_request), &g_photo_request) &&
                            hook_gt7(kGt7Profile.photo_request_progress, reinterpret_cast<const void*>(&probe_photo_request_progress), &g_photo_request_progress) &&
                            hook_gt7(kGt7Profile.driver_request, reinterpret_cast<const void*>(&probe_driver_request), &g_driver_request) &&
                            hook_gt7(kGt7Profile.driver_request_progress, reinterpret_cast<const void*>(&probe_driver_request_progress), &g_driver_request_progress) &&
                            hook_gt7(kGt7Profile.download, reinterpret_cast<const void*>(&probe_download), &g_download) &&
                            hook_gt7(kGt7Profile.download_list, reinterpret_cast<const void*>(&probe_download_list), &g_download_list) &&
                            hook_gt7(kGt7Profile.word_check, reinterpret_cast<const void*>(&probe_word_check), &g_word_check) &&
                            hook_gt7(kGt7Profile.update_profile, reinterpret_cast<const void*>(&probe_update_profile), &g_update_profile);
        photo_log("GT7 1.73: profile photos and texts %s", hooked ? "on" : "could not be set up");
        if (write_chosen_country())
            photo_log("FIX-GT7-916: offline the player's country is %s", chosen_country().c_str());
    });
}
}  // namespace

namespace {
// FEAT-GT7-914: GT7 1.73's Showcase > My Items without an online service. The page asks the service (Vegas) for
// the player's car, helmet and suit liveries with one request and stays blank when that fails; the liveries
// themselves are in the save. 1.71's offline patch answers the request from them, 1.73's does not. Here it is
// answered the same way: car liveries from the game's own list of styles, helmets and suits from their folders
// (APP_DATA/helmetLiverySet and suitLiverySet, set_0.json). The requests for single items are answered too, and
// the ones for a livery's small picture (thumb_s.jpg, thumb_s_x2.jpg), which only the service makes, get the
// picture that was saved with it. Deleting one takes it out of the list (offline_deleted_items.txt, a number a line);
// its files stay, because a car or the driver may still wear it.
// With RyGT online too, as in 1.71: its server keeps no liveries. RYGT_GT7_OFFLINE_ITEMS=0 turns it off.
struct Gt7Items {
    std::uintptr_t get, get_list, get_list_by_ids, remove;  // hooked
    std::uintptr_t styles, read_style, style_tags, add_tag, date, construct_item, destroy_item, destroy_items, destroy_entries;
    std::uintptr_t style_file, helmet_file, suit_file, free;
};
constexpr Gt7Items kGt7Items = {0x15f7920, 0x15f8070, 0x15f8500, 0x15f6de0, 0x2d84dd0, 0x2d45530, 0x2c065d0,
                                0x94a780, 0x3490930, 0x268f90, 0x268860, 0x278af0, 0x279180,
                                0x3df6990, 0x3e08700, 0x3e0c8e0, 0x3fc49f0};
enum : std::uint32_t { kCarStyle = 10, kHelmetLivery = 11, kSuitLivery = 12 };
constexpr std::size_t kItemsPerPage = 100;

// One livery, as far as a record of it needs it.
struct LocalItem {
    std::uint64_t id = 0;
    std::uint32_t type = 0, code = 0;  // code: the car, helmet or suit
    bool wide = false;
    std::string name, author_id, author_name;
};

bool g_items_on = false;

Sysv6 gt7_function(std::uintptr_t offset) {
    return reinterpret_cast<Sysv6>(reinterpret_cast<unsigned char*>(GetModuleHandleA(nullptr)) + 0x10000 + offset);
}
void* gt7_call(std::uintptr_t offset, void* a = nullptr, void* b = nullptr, void* c = nullptr) {
    return gt7_function(offset)(a, b, c, nullptr, nullptr, nullptr);
}
void put(unsigned char* object, std::size_t offset, std::uint64_t value) { std::memcpy(object + offset, &value, 8); }
void put_int(unsigned char* object, std::size_t offset, std::uint32_t value) { std::memcpy(object + offset, &value, 4); }

std::uint32_t item_type(std::uint64_t id) { return static_cast<std::uint32_t>(id >> 47 & 0x7f); }

// The value of a key in one of the game's JSON files; the keys used here are there once.
std::string json_text(const std::string& json, const char* key) {
    std::size_t at = json.find("\"" + std::string(key) + "\":\"");
    if (at == std::string::npos) return {};
    std::string text;
    const auto hex = [&json](std::size_t from) { return static_cast<std::uint32_t>(std::strtoul(json.substr(from, 4).c_str(), nullptr, 16)); };
    for (at += std::strlen(key) + 4; at < json.size() && json[at] != '"'; ++at) {
        if (json[at] != '\\' || at + 1 >= json.size()) {
            text += json[at];
            continue;
        }
        const char code = json[++at];
        if (code != 'u') {
            text += code == 'n' || code == 'r' || code == 't' || code == 'b' || code == 'f' ? ' ' : code;
            continue;
        }
        std::uint32_t letter = hex(at + 1);
        at += 4;
        if (letter >= 0xd800 && letter < 0xdc00 && json.compare(at + 1, 2, "\\u") == 0) {
            letter = 0x10000 + ((letter - 0xd800) << 10) + (hex(at + 3) & 0x3ff);
            at += 6;
        }
        if (letter < 0x80) {
            text += static_cast<char>(letter);
        } else {
            const int more = letter < 0x800 ? 1 : letter < 0x10000 ? 2 : 3;
            text += static_cast<char>((0xff00 >> (more + 1) & 0xff) | letter >> (6 * more));
            for (int i = more - 1; i >= 0; --i) text += static_cast<char>(0x80 | (letter >> (6 * i) & 0x3f));
        }
    }
    return text;
}
bool json_number(const std::string& json, const char* key, std::uint32_t& number) {
    const std::size_t at = json.find("\"" + std::string(key) + "\":");
    if (at == std::string::npos) return false;
    number = static_cast<std::uint32_t>(std::strtoul(json.c_str() + at + std::strlen(key) + 3, nullptr, 10));
    return true;
}

// The file with the picture of a saved livery, for a request of its small picture (type, number at +8, file name at
// +0x10). The game's own lookup gives the path of a livery's file by number and kind of file (2: the picture).
std::string livery_picture(const unsigned char* request) {
    const auto type = static_cast<std::uint32_t>(guest_read(request, 0, 4));
    if (!g_items_on || type < kCarStyle || type > kSuitLivery || guest_string(request + 0x18).rfind("thumb_", 0) != 0) return {};
    const std::uint64_t wanted[2] = {guest_read(request, 8), 2};
    unsigned char path[0x28] = {};
    put(path, 0x20, 15);
    const std::uintptr_t lookup = type == kCarStyle ? kGt7Items.style_file : type == kHelmetLivery ? kGt7Items.helmet_file : kGt7Items.suit_file;
    const auto found = reinterpret_cast<std::uintptr_t>(gt7_call(lookup, path, const_cast<std::uint64_t*>(wanted))) & 0xff;
    const std::string file = found ? guest_string(path + 8) : std::string{};
    if (guest_read(path, 0x20) >= 16) gt7_call(kGt7Items.free, reinterpret_cast<void*>(guest_read(path, 8)));
    return file;
}

// The saved car liveries: a vector at +0xc8 of the game's list of styles, 0x210 bytes each.
void local_styles(std::vector<LocalItem>& items) {
    auto* const styles = static_cast<const unsigned char*>(gt7_call(kGt7Items.styles));
    auto* style = reinterpret_cast<unsigned char*>(guest_read(styles, 0xc8));
    auto* const end = reinterpret_cast<unsigned char*>(guest_read(styles, 0xd0));
    for (; style && style < end; style += 0x210) {
        std::uint64_t view[2] = {};  // the view and its counted block
        gt7_call(kGt7Items.read_style, view, style);
        const auto* const data = reinterpret_cast<const unsigned char*>(guest_read(reinterpret_cast<const void*>(view[0]), 0x18));
        LocalItem item;
        item.id = guest_read(data, 0x20);
        item.type = kCarStyle;
        item.code = static_cast<std::uint32_t>(guest_read(data, 0x28, 4));
        item.wide = guest_read(data, 0x58, 1) != 0;
        item.name = guest_string(data + 0x38);
        item.author_id = guest_string(data + 0x118);
        item.author_name = guest_string(data + 0x140);
        // In use, made on this console (not one of the game's own) and not the editor's own copy.
        if (guest_read(data, 0x18, 1) == 1 && item.id >> 62 == 0 && item_type(item.id) == kCarStyle && guest_read(data, 0x161, 1) == 0 &&
            item.name != "AutoSave")
            items.push_back(std::move(item));
        if (view[1] != 0) gt7_call(kGt7Profile.release, reinterpret_cast<void*>(view[1]));
    }
}

// The saved helmet or suit liveries: a folder each, named after its number.
void local_gear(std::uint32_t type, std::vector<LocalItem>& items) {
    static const auto list_folder = reinterpret_cast<int(APS5_VABI*)(int, char*, int)>(
        reinterpret_cast<void*>(GetProcAddress(GetModuleHandleA("libkernel.prx"), "j2AIqSqJP0w")));  // sceKernelGetdents
    const GuestFiles& files = guest_files();
    if (!files.ready || !list_folder) return;
    const std::string folder = kernel_path(type == kHelmetLivery ? "/APP_DATA/helmetLiverySet/" : "/APP_DATA/suitLiverySet/");
    const int directory = files.open(folder.substr(0, folder.size() - 1).c_str(), 0x20000, 0);  // read, a folder
    if (directory < 0) return;
    std::vector<std::uint64_t> ids;
    std::vector<char> block(0x4000);
    for (int got = 0; (got = list_folder(directory, block.data(), static_cast<int>(block.size()))) > 0;)
        for (int at = 0; at + 8 < got;) {
            std::uint16_t size = 0;
            std::memcpy(&size, block.data() + at + 4, sizeof(size));
            if (size < 9 || at + size > got) break;
            const std::string name(block.data() + at + 8, ::strnlen(block.data() + at + 8, size - 8u));
            const std::uint64_t id = std::strtoull(name.c_str(), nullptr, 10);
            if (item_type(id) == type && std::to_string(id) == name) ids.push_back(id);
            at += size;
        }
    files.close(directory);
    std::sort(ids.begin(), ids.end());
    for (const std::uint64_t id : ids) {
        std::vector<unsigned char> data;
        if (!guest_read_file(folder + std::to_string(id) + "/set_0.json", data)) continue;
        const std::string json(data.begin(), data.end());
        LocalItem item;
        std::uint32_t magic = 0;
        if (!json_number(json, "magic", magic) || magic != 0x48454954 || !json_number(json, "modelCode_", item.code)) continue;
        item.id = id;
        item.type = type;
        item.name = json_text(json, "name_");
        item.author_id = json_text(json, "id_");
        item.author_name = json_text(json, "display_");
        items.push_back(std::move(item));
    }
}

// Fills in the game's record of an item (vegas::common::Ugc, 0x270 bytes).
void make_item(unsigned char* ugc, const LocalItem& item) {
    const auto assign = [ugc](std::size_t field, const std::string& text) {
        gt7_call(kGt7Profile.assign_string, ugc + field, const_cast<char*>(text.data()), reinterpret_cast<void*>(text.size()));
    };
    std::memset(ugc, 0, 0x270);
    gt7_call(kGt7Items.construct_item, ugc);
    if (item.type == kCarStyle) {
        // The game's own tags for a car livery (car, maker, country, wide body), from the parts of a style it reads.
        unsigned char style[0x230] = {}, body[0x40] = {};
        put_int(style, 0x208, item.code);
        body[0x38] = item.wide;
        void* parts[16] = {style, nullptr, nullptr, nullptr, body};
        void* reference = parts;
        gt7_call(kGt7Items.style_tags, ugc + 0x1f0, &reference);
    }
    std::vector<std::string> tags = {"#UGCTYP" + std::to_string(item.type)};
    if (item.type != kCarStyle) tags.push_back((item.type == kHelmetLivery ? "#HLMT" : "#SUIT") + std::to_string(item.code));
    for (const std::string& tag : tags) {
        if (tag.size() > 15) continue;
        unsigned char string[0x28] = {};
        std::memcpy(string + 8, tag.data(), tag.size());
        put(string, 0x18, tag.size());
        put(string, 0x20, 15);
        gt7_call(kGt7Items.add_tag, ugc + 0x1f0, string);
    }
    // The number holds the time the item was made (47 bits of microseconds); the game counts seconds from year 1.
    constexpr std::uint64_t kPeriod = std::uint64_t{1} << 47;
    const auto now = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::system_clock::now().time_since_epoch()).count());
    std::uint64_t made = (now & ~(kPeriod - 1)) | (item.id & (kPeriod - 1));
    if (made > now) made -= kPeriod;
    const auto date = reinterpret_cast<std::uint64_t>(gt7_call(kGt7Items.date, reinterpret_cast<void*>(0x3118a36940 + made / 1000000)));
    assign(0x08, item.author_id);
    assign(0x60, item.author_name);
    ugc[0x88] = 1;
    ugc[0x90] = 1;
    put(ugc, 0x92, date);
    put(ugc, 0xe8, item.id);
    put_int(ugc, 0x1e4, 2);  // status: open
    put_int(ugc, 0x1e8, 1);
    assign(0x210, item.name);
    put_int(ugc, 0x238, item.type);
    put(ugc, 0x23c, date);
    assign(0x248, item.author_id);
}

// An entry of the list (0x390 bytes): the item's short name, the item and its author.
void make_entry(unsigned char* entry, const LocalItem& item) {
    const auto assign = [entry](std::size_t field, const std::string& text) {
        gt7_call(kGt7Profile.assign_string, entry + field, const_cast<char*>(text.data()), reinterpret_cast<void*>(text.size()));
    };
    std::memset(entry, 0, 0x390);
    unsigned char* const author = entry + 0x2b0;
    for (const std::size_t room : {std::size_t{0x28}, std::size_t{0x2b0 + 0x30}, std::size_t{0x2b0 + 0x60}, std::size_t{0x2b0 + 0x88},
                                   std::size_t{0x2b0 + 0xb0}, std::size_t{0x2b0 + 0xd8}})
        put(entry, room, 15);
    static constexpr char kLetters[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    std::string name = "u";
    for (std::uint64_t left = item.id << 8, i = 0; i < 10; ++i, left <<= 6) name += kLetters[left >> 58];
    assign(8, name);
    make_item(entry + 0x40, item);
    author[0x3c] = 1;
    assign(0x2b0 + 0x40, item.author_id);
    assign(0x2b0 + 0x90, item.author_id);
    assign(0x2b0 + 0xb8, item.author_name);
}

// The wanted tags (a vector of strings at +0x48, "is set" at +0x60) are all among the item's.
bool has_tags(const unsigned char* request, const unsigned char* ugc) {
    if (guest_read(request, 0x60, 1) == 0) return true;
    std::set<std::string> tags;
    for (std::uint64_t tag = guest_read(ugc, 0x1f8), end = guest_read(ugc, 0x200); tag < end; tag += 0x28)
        tags.insert(guest_string(reinterpret_cast<const unsigned char*>(tag) + 8));
    for (std::uint64_t tag = guest_read(request, 0x48), end = guest_read(request, 0x50); tag < end; tag += 0x28)
        if (!tags.count(guest_string(reinterpret_cast<const unsigned char*>(tag) + 8))) return false;
    return true;
}

// A vector of the game with room for this many elements: begin, end and room at +8, +0x10 and +0x18. As the game
// makes a large one: aligned, with the block's address before it; its own functions free it.
unsigned char* make_guest_vector(void** vector, std::size_t count, std::size_t element) {
    const std::size_t size = std::max(count * element, std::size_t{0x1000});
    auto* const block = static_cast<unsigned char*>(gt7_call(kGt7Profile.allocate, reinterpret_cast<void*>(size + 0x27)));
    auto* const first = reinterpret_cast<unsigned char*>((reinterpret_cast<std::uintptr_t>(block) + 0x27) & ~std::uintptr_t{0x1f});
    std::memcpy(first - 8, &block, sizeof(block));
    vector[1] = vector[2] = first;
    vector[3] = first + size;
    return first;
}

std::string deleted_items_path() { return kernel_path("/APP_DATA/offline_deleted_items.txt"); }

// The liveries the player deleted.
std::set<std::uint64_t> deleted_items() {
    std::set<std::uint64_t> ids;
    std::vector<unsigned char> data;
    if (!guest_read_file(deleted_items_path(), data)) return ids;
    const std::string text(data.begin(), data.end());
    for (const char* at = text.c_str(); *at;) {
        char* end = nullptr;
        const std::uint64_t id = std::strtoull(at, &end, 10);
        if (end == at) break;
        ids.insert(id);
        for (at = end; *at == '\n' || *at == '\r'; ++at) {}
    }
    return ids;
}

[[gnu::noinline]] bool answer_item_list(const void* wanted, void* callback) {
    const auto* const request = static_cast<const unsigned char*>(wanted);
    if (!request || guest_read(callback, 0x20) == 0) return false;
    std::set<std::uint32_t> types;
    if (guest_read(request, 0x88, 1) != 0)
        for (std::uint64_t type = guest_read(request, 0x70), end = guest_read(request, 0x78); type < end && types.size() < 64; type += 4)
            types.insert(static_cast<std::uint32_t>(guest_read(reinterpret_cast<const void*>(type), 0, 4)));
    const auto want = [&types](std::uint32_t type) { return types.empty() || types.count(type) != 0; };
    std::vector<LocalItem> items;
    if (want(kCarStyle)) local_styles(items);
    if (want(kHelmetLivery)) local_gear(kHelmetLivery, items);
    if (want(kSuitLivery)) local_gear(kSuitLivery, items);
    const std::set<std::uint64_t> deleted = deleted_items();
    items.erase(std::remove_if(items.begin(), items.end(), [&deleted](const LocalItem& item) { return deleted.count(item.id) != 0; }), items.end());

    // The reply: the page's entries and at +0x20 the number of pages.
    const auto page = static_cast<std::size_t>(guest_read(request, 8, 4));
    void* reply[5] = {};
    unsigned char* entry = make_guest_vector(reply, kItemsPerPage, 0x390);
    std::vector<unsigned char> place(0x390);
    std::size_t found = 0;
    for (const LocalItem& item : items) {
        const bool here = found / kItemsPerPage == page;
        unsigned char* const target = here ? entry : place.data();
        make_entry(target, item);
        const bool wanted_item = has_tags(request, target + 0x40);
        found += wanted_item;
        if (here && wanted_item) {
            entry += 0x390;
            continue;
        }
        void* one[4] = {};
        std::memcpy(make_guest_vector(one, 1, 0x390), target, 0x390);
        one[2] = static_cast<unsigned char*>(one[1]) + 0x390;
        gt7_call(kGt7Items.destroy_entries, one);
    }
    reply[2] = entry;
    put_int(reinterpret_cast<unsigned char*>(reply), 0x20, static_cast<std::uint32_t>((found + kItemsPerPage - 1) / kItemsPerPage));
    const bool answered = call_download_function(callback, reply);
    std::fprintf(stderr, "[items] GT7 1.73: %zu of %zu saved liveries listed\n", found, items.size());
    gt7_call(kGt7Items.destroy_entries, reply);
    return answered;
}
Sysv6 g_item_list = nullptr;
__attribute__((sysv_abi)) void* probe_item_list(void* request, void* callback, void* c, void* d, void* e, void* f) {
    if (answer_item_list(request, callback)) return nullptr;
    return g_item_list(request, callback, c, d, e, f);
}

std::vector<LocalItem> local_items(const std::set<std::uint64_t>& ids) {
    std::vector<LocalItem> items, found;
    std::set<std::uint32_t> types;
    for (const std::uint64_t id : ids) types.insert(id >> 62 == 0 ? item_type(id) : 0);
    if (types.count(kCarStyle)) local_styles(items);
    if (types.count(kHelmetLivery)) local_gear(kHelmetLivery, items);
    if (types.count(kSuitLivery)) local_gear(kSuitLivery, items);
    std::copy_if(items.begin(), items.end(), std::back_inserter(found), [&ids](const LocalItem& item) { return ids.count(item.id) != 0; });
    return found;
}

// One item by its number (+8). The reply: "is set", the item at +8. Anything but a saved livery is left to the game.
[[gnu::noinline]] bool answer_item(const void* request, void* callback) {
    if (guest_read(callback, 0x20) == 0) return false;
    const std::vector<LocalItem> items = local_items({guest_read(request, 8)});
    if (items.empty()) return false;
    alignas(16) unsigned char reply[8 + 0x270] = {1};
    make_item(reply + 8, items.front());
    const bool answered = call_download_function(callback, reply);
    gt7_call(kGt7Items.destroy_item, reply + 8);
    return answered;
}
Sysv6 g_item = nullptr;
__attribute__((sysv_abi)) void* probe_item(void* request, void* callback, void* c, void* d, void* e, void* f) {
    if (answer_item(request, callback)) return nullptr;
    return g_item(request, callback, c, d, e, f);
}

// Several items by their numbers (a vector at +0x10).
[[gnu::noinline]] bool answer_items(const void* request, void* callback) {
    const std::uint64_t first = guest_read(request, 0x10), last = guest_read(request, 0x18);
    if (guest_read(callback, 0x20) == 0 || last <= first || last - first > 8 * 1000) return false;
    std::set<std::uint64_t> ids;
    for (std::uint64_t id = first; id < last; id += 8) ids.insert(guest_read(reinterpret_cast<const void*>(id), 0));
    const std::vector<LocalItem> items = local_items(ids);
    if (items.empty()) return false;
    void* reply[4] = {};
    unsigned char* ugc = make_guest_vector(reply, items.size(), 0x270);
    for (const LocalItem& item : items) {
        make_item(ugc, item);
        ugc += 0x270;
    }
    reply[2] = ugc;
    const bool answered = call_download_function(callback, reply);
    gt7_call(kGt7Items.destroy_items, reply);
    return answered;
}
Sysv6 g_items = nullptr;
__attribute__((sysv_abi)) void* probe_items(void* request, void* callback, void* c, void* d, void* e, void* f) {
    if (answer_items(request, callback)) return nullptr;
    return g_items(request, callback, c, d, e, f);
}

// Deletes an item by its number (+8). The function to call gets success, the request's number and the error.
[[gnu::noinline]] bool answer_delete(const void* request, void* callback) {
    void* const function = reinterpret_cast<void*>(guest_read(callback, 0x20));
    const std::uint64_t id = guest_read(request, 8);
    if (!function || local_items({id}).empty()) return false;
    std::set<std::uint64_t> deleted = deleted_items();
    deleted.insert(id);
    std::string text;
    for (const std::uint64_t one : deleted) text += std::to_string(one) + "\n";
    // Written next to the list first, so a failed write cannot lose it.
    const std::string path = deleted_items_path(), temporary = path + ".tmp";
    const bool saved = guest_write_file(temporary, text.data(), text.size()) && guest_files().rename(temporary.c_str(), path.c_str()) >= 0;
    std::fprintf(stderr, "[items] GT7 1.73: livery %llu %s\n", static_cast<unsigned long long>(id), saved ? "deleted" : "NOT deleted");
    if (!saved) return false;
    unsigned char success = 1;
    std::uint64_t number = 0;
    std::uint32_t error = 0;
    reinterpret_cast<Sysv6>(guest_read(reinterpret_cast<const void*>(guest_read(function, 0)), 0x10))(function, &success, &number, &error, nullptr, nullptr);
    return true;
}
Sysv6 g_delete = nullptr;
__attribute__((sysv_abi)) void* probe_delete(void* request, void* callback, void* c, void* d, void* e, void* f) {
    if (answer_delete(request, callback)) return nullptr;
    return g_delete(request, callback, c, d, e, f);
}

// FIX-GT7-915: GT7 keeps liveries, helmets, suits and profile photos in folders for downloads (APP_DATA/style,
// helmetLiverySet, avatar, ...). While it starts it compares the account in APP_DATA/CacheInfo.json with its own
// and empties them all when that differs, to download everything again. 1.71 without RyGT online writes an empty
// name there, 1.71 with it and 1.73 the hash of one. So the first start of 1.73 with a save of 1.71, and in 1.71
// each change between offline and online, deleted these files, and neither has a service that still holds them.
// The call that empties them ("call rel32") is taken out here, in 1.71 and 1.73.
bool keep_local_folders() {
    static const unsigned char call[] = {0xe8, 0x4a, 0x01, 0x00, 0x00, 0xe9, 0x78, 0xff, 0xff, 0xff};
    static const unsigned char nothing[] = {0x0f, 0x1f, 0x44, 0x00, 0x00};
    for (const std::uintptr_t offset : {std::uintptr_t{0x3b8cf11}, std::uintptr_t{0x3dd3e81}}) {  // 1.71, 1.73
        auto* const code = reinterpret_cast<unsigned char*>(GetModuleHandleA(nullptr)) + 0x10000 + offset;
        if (!readable_code(code, sizeof(call)) || std::memcmp(code, call, sizeof(call)) != 0) continue;
        DWORD old = 0;
        if (!VirtualProtect(code, sizeof(nothing), PAGE_EXECUTE_READWRITE, &old)) return false;
        std::memcpy(code, nothing, sizeof(nothing));
        VirtualProtect(code, sizeof(nothing), old, &old);
        FlushInstructionCache(GetCurrentProcess(), code, sizeof(nothing));
        return true;
    }
    return false;
}

void install_offline_items() {
    static std::once_flag once;
    std::call_once(once, [] {
        const char* off = std::getenv("RYGT_GT7_OFFLINE_ITEMS");
        if (off && off[0] == '0') return;
        if (keep_local_folders()) std::fprintf(stderr, "[items] FIX-GT7-915: the folders of liveries and photos are not emptied\n");
        // The first bytes of each function used, as 1.73 has them (without addresses).
        struct Start { std::uintptr_t offset; std::vector<unsigned char> bytes; };
        const Start starts[] = {
            {kGt7Items.get, {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x53, 0x48, 0x81, 0xec, 0xc8, 0x00, 0x00, 0x00, 0x4c, 0x8b, 0x2d}},
            {kGt7Items.remove, {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x53, 0x48, 0x81, 0xec, 0xc8, 0x00, 0x00, 0x00, 0x4c, 0x8b, 0x2d}},
            {kGt7Items.get_list, {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x53, 0x48, 0x81, 0xec, 0xc8, 0x00, 0x00, 0x00, 0x4c, 0x8b, 0x2d}},
            {kGt7Items.get_list_by_ids, {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x53, 0x48, 0x81, 0xec, 0xc8, 0x00, 0x00, 0x00, 0x4c, 0x8b, 0x2d}},
            {kGt7Items.styles, {0x55, 0x48, 0x89, 0xe5, 0x41, 0x56, 0x53, 0x48, 0x83, 0xec, 0x30, 0x48, 0x8b, 0x1d}},
            {kGt7Items.read_style, {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x53, 0x48, 0x83, 0xec, 0x48, 0x48, 0x8b, 0x05}},
            {kGt7Items.style_tags, {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x53, 0x48, 0x83, 0xec, 0x58, 0x4c, 0x8b, 0x3d}},
            {kGt7Items.add_tag, {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x53, 0x50, 0x48, 0x8b, 0x47, 0x10, 0x48, 0x8b, 0x4f, 0x08, 0x49, 0x89, 0xf6}},
            {kGt7Items.date, {0x55, 0x48, 0x89, 0xe5, 0x53, 0x50, 0x48, 0x89, 0xfb, 0x48, 0xb9, 0x57, 0x29, 0x51, 0xce, 0xa0, 0xc8, 0x45, 0x18, 0x48, 0x81, 0xc3, 0xc0, 0xa8, 0x00, 0x00}},
            {kGt7Items.construct_item, {0xb9, 0x0f, 0x00, 0x00, 0x00, 0x31, 0xc0, 0x88, 0x07, 0xc5, 0xf8, 0x57, 0xc0, 0x48, 0x89, 0x4f, 0x28, 0x48, 0x89, 0x47, 0x20, 0x88, 0x47, 0x10}},
            {kGt7Items.destroy_item, {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x54, 0x53, 0x48, 0x8b, 0x87, 0x68, 0x02, 0x00, 0x00, 0x48, 0x89, 0xfb, 0x48, 0x83, 0xf8, 0x10}},
            {kGt7Items.destroy_items, {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x54, 0x53, 0x48, 0x8b, 0x5f, 0x08, 0x48, 0x85, 0xdb}},
            {kGt7Items.destroy_entries, {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x53, 0x48, 0x83, 0xec, 0x18, 0x4c, 0x8b, 0x3d}},
            // The offline patch puts a jump over the first six bytes of this one.
            {kGt7Items.style_file + 6, {0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x53, 0x48, 0x81, 0xec, 0x88, 0x00, 0x00, 0x00}},
            {kGt7Items.helmet_file, {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x53, 0x48, 0x81, 0xec, 0x88, 0x00, 0x00, 0x00, 0x48, 0x8b, 0x05}},
            {kGt7Items.suit_file, {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x53, 0x48, 0x81, 0xec, 0x88, 0x00, 0x00, 0x00, 0x48, 0x8b, 0x05}},
        };
        auto* const image = reinterpret_cast<unsigned char*>(GetModuleHandleA(nullptr)) + 0x10000;
        for (const Start& start : starts)
            if (!readable_code(image + start.offset, start.bytes.size()) ||
                std::memcmp(image + start.offset, start.bytes.data(), start.bytes.size()) != 0)
                return;
        const bool hooked = hook_gt7(kGt7Items.get, reinterpret_cast<const void*>(&probe_item), &g_item) &&
                            hook_gt7(kGt7Items.get_list, reinterpret_cast<const void*>(&probe_item_list), &g_item_list) &&
                            hook_gt7(kGt7Items.get_list_by_ids, reinterpret_cast<const void*>(&probe_items), &g_items) &&
                            hook_gt7(kGt7Items.remove, reinterpret_cast<const void*>(&probe_delete), &g_delete);
        g_items_on = hooked;
        std::fprintf(stderr, "[items] GT7 1.73: saved liveries in My Items %s\n", hooked ? "on" : "could not be set up");
    });
}
}  // namespace

// PERF-GT7-261: GT7 1.71's online client (Vegas) makes a failed request again, up to five times,
// and sleeps 0.1 to 0.85 s before each new attempt (pdistd/retry/detail.h, compiled into five
// functions: Client::Impl::signIn at ELF 0x2d4be00, 0x2d51930, 0x2d53610, 0x2d55ef0 and
// 0x30f1b00). Without RyGT online every host lookup fails at once (sceNetResolverStartNtoa), so a
// request costs its sleeps alone, 1.6 to 1.8 s, and the game makes three to five rounds of them
// while it starts and at each return to the world map. Each loop jumps over its sleep when the
// delay is zero ("jle rel32"); here that jump is taken always ("nop; jmp rel32", same target), so
// the five attempts fail one after the other. Only without RyGT online, and only where version
// 1.71 or 1.73 has these instructions. RYGT_GT7_RETRY_WAIT=1 keeps the game's waits.
struct RetryWait {
    std::uintptr_t elf_address;  // of the "jle rel32" over the sleep
    unsigned char target[4];     // its rel32
};
constexpr RetryWait kRetryWaits[] = {
    {0x2d4c80b, {0x0c, 0xf8, 0xff, 0xff}}, {0x2d51d8a, {0x74, 0xfd, 0xff, 0xff}}, {0x2d53ba7, {0xa7, 0xfb, 0xff, 0xff}},
    {0x2d56980, {0x7c, 0xf7, 0xff, 0xff}}, {0x30f21f3, {0x05, 0xfb, 0xff, 0xff}},
    // FEAT-GT7-326: the same five in 1.73.
    {0x2e609eb, {0x0c, 0xf8, 0xff, 0xff}}, {0x2e65dba, {0x74, 0xfd, 0xff, 0xff}}, {0x2e67c87, {0xa7, 0xfb, 0xff, 0xff}},
    {0x2e6af50, {0x7c, 0xf7, 0xff, 0xff}}, {0x3212773, {0x05, 0xfb, 0xff, 0xff}},
};

void skip_offline_retry_waits() {
    static std::once_flag once;
    std::call_once(once, [] {
        if (RyGTOnline::Enabled()) return;
        const char* keep = std::getenv("RYGT_GT7_RETRY_WAIT");
        if (keep && keep[0] == '1') return;
        auto* const image = reinterpret_cast<unsigned char*>(GetModuleHandleA(nullptr)) + 0x10000;
        int skipped = 0;
        for (const RetryWait& wait : kRetryWaits) {
            unsigned char* const code = image + wait.elf_address;
            if (!readable_code(code, 6) || code[0] != 0x0f || code[1] != 0x8e || std::memcmp(code + 2, wait.target, 4) != 0)
                continue;
            const unsigned char always[2] = {0x90, 0xe9};
            DWORD old = 0;
            if (!VirtualProtect(code, sizeof(always), PAGE_EXECUTE_READWRITE, &old)) continue;
            std::memcpy(code, always, sizeof(always));
            VirtualProtect(code, sizeof(always), old, &old);
            FlushInstructionCache(GetCurrentProcess(), code, sizeof(always));
            ++skipped;
        }
        if (skipped != 0)
            std::fprintf(stderr, "[patch] PERF-GT7-261: without RyGT online, GT7's failed requests are made again at once (%d of %d places)\n",
                skipped, static_cast<int>(std::size(kRetryWaits) / 2));
    });
}

// Install as early as possible, so the log covers the boot: this library loads before the game
// starts, but the hook needs RyGT's libc, which may load after it.
struct EarlyGameLog {
    EarlyGameLog() {
        std::thread([] {
            for (int waited = 0; waited < 20000 && !GetModuleHandleA("libc.prx"); ++waited)
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            install_game_log();
            install_offline_profile();
            install_offline_items();
        }).detach();
    }
} g_early_game_log;
#else
void install_game_log() {}
void install_offline_profile() {}
void install_offline_items() {}
void skip_offline_retry_waits() {}
#endif

int APS5_VABI sceNetInit_nid_postfix(void) {
    std::lock_guard<std::mutex> lk(g_mutex);
    install_game_log();
    install_offline_profile();
    install_offline_items();
    skip_offline_retry_waits();
    g_net_inited = true;
    return 0;
}

int APS5_VABI sceNetTerm(void) {
    std::lock_guard<std::mutex> lk(g_mutex);
    g_net_inited = false;
    return 0;
}

int APS5_VABI sceNetPoolCreate(const char* name, int size, int flags) {
    (void)name;
    (void)flags;
    if (size <= 0) {
        return fail(NET_EINVAL);
    }
    std::lock_guard<std::mutex> lk(g_mutex);
    const int id = g_next_pool++;
    g_pools.insert(id);
    std::fprintf(stderr, "[net] sceNetPoolCreate(%s, %d) -> %d\n", name ? name : "", size, id);
    return id;
}

int APS5_VABI sceNetPoolDestroy(int memid) {
    std::lock_guard<std::mutex> lk(g_mutex);
    return g_pools.erase(memid) != 0 ? 0 : fail(NET_EBADF);
}

int APS5_VABI sceNetSocket(const char* name, int family, int type, int protocol) {
    install_game_log();
    (void)name;
    if (family != NET_AF_INET && family != NET_AF_INET6) {
        return fail(NET_EAFNOSUPPORT);
    }
    if (type == NET_SOCK_DGRAM_P2P || type == NET_SOCK_STREAM_P2P) {
        if (family != NET_AF_INET) return fail(NET_EAFNOSUPPORT);
        if (!initialize_sockets()) return fail(5);
        sockaddr_in mailbox{};
        const NativeSocket native = p2p_open_mailbox(mailbox);
        if (native == INVALID_NATIVE_SOCKET) return fail(native_error());
        std::lock_guard<std::mutex> lk(g_mutex);
        const int fd = g_next_sock++;
        Sock s;
        s.family = family;
        s.type = type;
        s.p2p = true;
        s.mailbox = mailbox;
        s.native = std::make_shared<NativeSocketHandle>(native);
        g_socks[fd] = s;
        return fd;
    }
    if (type != NET_SOCK_STREAM && type != NET_SOCK_DGRAM && type != NET_SOCK_RAW) {
        return fail(NET_EPROTONOSUPPORT);
    }
    if (!initialize_sockets()) return fail(5);
    const NativeSocket native = ::socket(family == NET_AF_INET ? AF_INET : AF_INET6, type, protocol);
    if (native == INVALID_NATIVE_SOCKET) return fail(native_error());
    std::shared_ptr<NativeSocketHandle> handle;
    try {
        handle = std::make_shared<NativeSocketHandle>(native);
    } catch (const std::bad_alloc&) {
        close_socket(native);
        return fail(12);
    }
    std::lock_guard<std::mutex> lk(g_mutex);
    const int fd = g_next_sock++;
    Sock s;
    s.family = family;
    s.type = type;
    s.native = std::move(handle);
    g_socks[fd] = s;
    return fd;
}

int APS5_VABI sceNetSocketClose(int s) {
    std::shared_ptr<NativeSocketHandle> native;
    {
        std::lock_guard<std::mutex> lk(g_mutex);
        const auto it = g_socks.find(s);
        if (it == g_socks.end()) return fail(NET_EBADF);
        native = it->second.native;
        if (it->second.p2p && it->second.listening) {
            P2PStreamTransport& streams = p2p_streams();
            std::lock_guard<std::mutex> streams_lock(streams.mutex);
            auto listener = streams.listeners.find(it->second.vport);
            if (listener != streams.listeners.end() &&
                listener->second.doorbell.sin_port == it->second.mailbox.sin_port) {
                for (auto& pending : listener->second.pending) close_socket(pending.socket);
                streams.listeners.erase(listener);
            }
        } else if (it->second.p2p && it->second.type == NET_SOCK_DGRAM_P2P && it->second.bound) {
            P2PTransport& transport = p2p_transport();
            std::lock_guard<std::mutex> transport_lock(transport.mutex);
            auto mailbox = transport.mailboxes.find(it->second.vport);
            if (mailbox != transport.mailboxes.end() && mailbox->second.sin_port == it->second.mailbox.sin_port)
                transport.mailboxes.erase(mailbox);
        }
        g_socks.erase(it);
    }
    if (native) {
#ifdef _WIN32
        ::shutdown(native->value, SD_BOTH);
#else
        ::shutdown(native->value, SHUT_RDWR);
#endif
    }
    g_cv.notify_all();
    return 0;
}

int APS5_VABI sceNetSocketAbort(int s, int flags) {
    (void)flags;
    std::shared_ptr<NativeSocketHandle> native;
    {
        std::lock_guard<std::mutex> lk(g_mutex);
        auto it = g_socks.find(s);
        if (it == g_socks.end()) return fail(NET_EBADF);
        it->second.aborted = true;
        native = it->second.native;
    }
#ifdef _WIN32
    if (native) ::shutdown(native->value, SD_BOTH);
#else
    if (native) ::shutdown(native->value, SHUT_RDWR);
#endif
    g_cv.notify_all();
    return 0;
}

int APS5_VABI sceNetBind_nid_postfix(int s, const void* addr, uint32_t addrlen) {
    Sock socket;
    {
        std::lock_guard<std::mutex> lk(g_mutex);
        auto it = g_socks.find(s);
        if (it == g_socks.end()) return fail(NET_EBADF);
        socket = it->second;
        if (it->second.bound) return fail(NET_EINVAL);
    }
    if (socket.p2p) {
        if (!addr || addrlen < 10) return fail(NET_EINVAL);
        const auto* bytes = static_cast<const std::uint8_t*>(addr);
        std::uint16_t port;
        std::uint16_t vport;
        std::memcpy(&port, bytes + 2, 2);
        std::memcpy(&vport, bytes + 8, 2);
        if (socket.type == NET_SOCK_STREAM_P2P) {
            // The vport is claimed by listen(); a connecting stream socket only names its source vport.
            const int error = p2p_start_stream_transport(ntohs(port));
            if (error != 0) return fail(error);
            std::lock_guard<std::mutex> lk(g_mutex);
            auto it = g_socks.find(s);
            if (it != g_socks.end()) {
                it->second.bound = true;
                it->second.vport = ntohs(vport);
            }
            return 0;
        }
        const int error = p2p_start_transport(ntohs(port));
        if (error != 0) return fail(error);
        {
            P2PTransport& transport = p2p_transport();
            std::lock_guard<std::mutex> transport_lock(transport.mutex);
            if (transport.mailboxes.count(ntohs(vport)) != 0) return fail(NET_EADDRINUSE);
            transport.mailboxes[ntohs(vport)] = socket.mailbox;
        }
        std::lock_guard<std::mutex> lk(g_mutex);
        auto it = g_socks.find(s);
        if (it != g_socks.end()) {
            it->second.bound = true;
            it->second.vport = ntohs(vport);
        }
        return 0;
    }
    sockaddr_storage native{};
    NativeLength native_length = 0;
    if (!guest_to_native_address(addr, addrlen, native, native_length)) return fail(NET_EINVAL);
    if (native.ss_family != (socket.family == NET_AF_INET ? AF_INET : AF_INET6)) return fail(NET_EAFNOSUPPORT);
    if (::bind(socket.native->value, reinterpret_cast<const sockaddr*>(&native), native_length) != 0)
        return fail(native_error());
    std::lock_guard<std::mutex> lk(g_mutex);
    auto it = g_socks.find(s);
    if (it != g_socks.end()) it->second.bound = true;
    return 0;
}

int APS5_VABI sceNetListen(int s, int backlog) {
    Sock socket;
    {
        std::lock_guard<std::mutex> lk(g_mutex);
        auto it = g_socks.find(s);
        if (it == g_socks.end()) return fail(NET_EBADF);
        socket = it->second;
    }
    if (socket.p2p) {
        if (socket.type != NET_SOCK_STREAM_P2P) return fail(NET_EOPNOTSUPP);
        const int error = p2p_start_stream_transport(0);
        if (error != 0) return fail(error);
        {
            P2PStreamTransport& streams = p2p_streams();
            std::lock_guard<std::mutex> streams_lock(streams.mutex);
            if (streams.listeners.count(socket.vport) != 0) return fail(NET_EADDRINUSE);
            streams.listeners[socket.vport].doorbell = socket.mailbox;
        }
        p2p_trace("listen() on vport %u", socket.vport);
        std::lock_guard<std::mutex> lk(g_mutex);
        auto it = g_socks.find(s);
        if (it != g_socks.end()) {
            it->second.bound = true;
            it->second.listening = true;
        }
        return 0;
    }
    if (socket.type != NET_SOCK_STREAM) return fail(NET_EOPNOTSUPP);
    if (::listen(socket.native->value, backlog) != 0) return fail(native_error());
    std::lock_guard<std::mutex> lk(g_mutex);
    auto it = g_socks.find(s);
    if (it != g_socks.end()) {
        it->second.bound = true;
        it->second.listening = true;
    }
    return 0;
}

int APS5_VABI sceNetAccept(int s, void* addr, uint32_t* addrlen) {
    Sock listener;
    {
        std::lock_guard<std::mutex> lk(g_mutex);
        auto it = g_socks.find(s);
        if (it == g_socks.end()) return fail(NET_EBADF);
        listener = it->second;
    }
    if (!listener.listening) return fail(NET_EINVAL);
    if (addr && !addrlen) return fail(NET_EINVAL);
    if (listener.p2p) {
        char bell;
        if (::recv(listener.native->value, &bell, 1, 0) < 0) return fail(native_error());
        P2PPendingStream pending{};
        {
            P2PStreamTransport& streams = p2p_streams();
            std::lock_guard<std::mutex> streams_lock(streams.mutex);
            auto it = streams.listeners.find(listener.vport);
            if (it == streams.listeners.end() || it->second.pending.empty()) {
                p2p_trace("accept() on vport %u: doorbell rang but nothing is queued", listener.vport);
                return fail(NET_EAGAIN);
            }
            pending = it->second.pending.front();
            it->second.pending.pop_front();
        }
        p2p_trace("accept() on vport %u: %s", listener.vport,
                  p2p_text(&pending.from.sin_addr, pending.from.sin_port, pending.source_vport).c_str());
        Sock connection;
        connection.family = NET_AF_INET;
        connection.type = NET_SOCK_STREAM_P2P;
        connection.p2p = true;
        connection.bound = true;
        connection.vport = listener.vport;
        connection.peer = pending.from;
        connection.peer_vport = ntohs(pending.source_vport);
        connection.native = std::make_shared<NativeSocketHandle>(pending.socket);
        int descriptor;
        {
            std::lock_guard<std::mutex> lk(g_mutex);
            descriptor = g_next_sock++;
            g_socks.emplace(descriptor, connection);
        }
        if (addr) {
            // The peer's P2P port is the listening port, not the TCP source port it connected from.
            const std::uint16_t port = htons(p2p_configured_port(0));
            p2p_guest_address(addr, addrlen, &pending.from.sin_addr, &port, &pending.source_vport);
        }
        return descriptor;
    }
    sockaddr_storage peer{};
    NativeLength peer_length = sizeof(peer);
    const NativeSocket accepted = ::accept(listener.native->value,
        addr ? reinterpret_cast<sockaddr*>(&peer) : nullptr, addr ? &peer_length : nullptr);
    if (accepted == INVALID_NATIVE_SOCKET) return fail(native_error());
    std::shared_ptr<NativeSocketHandle> handle;
    try {
        handle = std::make_shared<NativeSocketHandle>(accepted);
    } catch (const std::bad_alloc&) {
        close_socket(accepted);
        return fail(12);
    }
    Sock connection;
    connection.family = listener.family;
    connection.type = NET_SOCK_STREAM;
    connection.native = std::move(handle);
    int descriptor;
    {
        std::lock_guard<std::mutex> lk(g_mutex);
        descriptor = g_next_sock++;
        g_socks.emplace(descriptor, connection);
    }
    if (addr && !native_to_guest_address(peer, addr, addrlen)) {
        sceNetSocketClose(descriptor);
        return fail(NET_EAFNOSUPPORT);
    }
    return descriptor;
}

// Addresses sceNetResolverStartNtoa gave out for Polyphony's hosts (RyGTServer's): connections to
// them on the HTTPS/HTTP ports go to RyGTServer's port instead (see sceNetConnect).
std::mutex g_polyphony_mutex;
std::set<std::uint32_t> g_polyphony_addresses;

int APS5_VABI sceNetConnect(int s, const void* addr, uint32_t addrlen) {
    Sock socket;
    {
        std::lock_guard<std::mutex> lk(g_mutex);
        auto it = g_socks.find(s);
        if (it == g_socks.end()) return fail(NET_EBADF);
        socket = it->second;
    }
    if (socket.p2p) {
        if (socket.type != NET_SOCK_STREAM_P2P || socket.listening) return fail(NET_EOPNOTSUPP);
        if (!addr || addrlen < 10) return fail(NET_EINVAL);
        const auto* bytes = static_cast<const std::uint8_t*>(addr);
        sockaddr_in destination{};
        destination.sin_family = AF_INET;
        std::memcpy(&destination.sin_port, bytes + 2, 2);
        std::memcpy(&destination.sin_addr, bytes + 4, 4);
        if (destination.sin_port == 0) destination.sin_port = htons(p2p_configured_port(0));
        std::uint16_t destination_vport;
        std::memcpy(&destination_vport, bytes + 8, 2);
        const NativeSocket tcp = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (tcp == INVALID_NATIVE_SOCKET) return fail(native_error());
        auto handle = std::make_shared<NativeSocketHandle>(tcp);
        int no_delay = 1;
        ::setsockopt(tcp, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&no_delay), sizeof(no_delay));
        if (::connect(tcp, reinterpret_cast<const sockaddr*>(&destination), sizeof(destination)) != 0) {
            const int error = native_error();
            p2p_trace("connect() to %s failed (%d)", p2p_text(&destination.sin_addr, destination.sin_port, destination_vport).c_str(), error);
            return fail(error);
        }
        p2p_trace("connect() to %s: connected", p2p_text(&destination.sin_addr, destination.sin_port, destination_vport).c_str());
        char header[P2P_WIRE_HEADER];
        header[0] = static_cast<char>(P2P_MAGIC[0]);
        header[1] = static_cast<char>(P2P_MAGIC[1]);
        const std::uint16_t source_vport = htons(socket.vport);
        std::memcpy(header + 2, &destination_vport, 2);
        std::memcpy(header + 4, &source_vport, 2);
        if (::send(tcp, header, static_cast<int>(P2P_WIRE_HEADER), 0) != static_cast<int>(P2P_WIRE_HEADER))
            return fail(native_error());
        if (socket.nonblock) {
#ifdef _WIN32
            u_long enabled = 1;
            ioctlsocket(tcp, FIONBIO, &enabled);
#else
            fcntl(tcp, F_SETFL, fcntl(tcp, F_GETFL, 0) | O_NONBLOCK);
#endif
        }
        std::lock_guard<std::mutex> lk(g_mutex);
        auto it = g_socks.find(s);
        if (it == g_socks.end()) return fail(NET_EBADF);
        it->second.native = handle;  // the doorbell socket closes with its last reference
        it->second.peer = destination;
        it->second.peer_vport = ntohs(destination_vport);
        return 0;
    }
    sockaddr_storage native{};
    NativeLength native_length = 0;
    if (!guest_to_native_address(addr, addrlen, native, native_length)) return fail(NET_EINVAL);
    if (native.ss_family != (socket.family == NET_AF_INET ? AF_INET : AF_INET6)) return fail(NET_EAFNOSUPPORT);
    if (native.ss_family == AF_INET) {
        auto& destination = reinterpret_cast<sockaddr_in&>(native);
        const auto port = ntohs(destination.sin_port);
        // Offline: nothing leaves this PC, so GT7 is told at once instead of waiting on the internet.
        if (!RyGTOnline::Enabled() && (ntohl(destination.sin_addr.s_addr) >> 24) != 127) return fail(NET_ECONNREFUSED);
        bool polyphony = false;
        {
            std::lock_guard<std::mutex> lk(g_polyphony_mutex);
            polyphony = g_polyphony_addresses.count(destination.sin_addr.s_addr) != 0;
        }
        if (polyphony && (port == 443 || port == 80)) {
            destination.sin_port = htons(RyGTOnline::Get().serverPort);
            log_soft(__func__, ("Polyphony server port " + std::to_string(port) + " sent to RyGTServer").c_str());
        }
    }
    if (::connect(socket.native->value, reinterpret_cast<const sockaddr*>(&native), native_length) == 0) return 0;
    // A non-blocking connect that is under way is EINPROGRESS on the PS4 (Windows says WOULDBLOCK);
    // games then wait for the socket to become writable.
    const int error = native_error();
    return fail(error == NET_EAGAIN ? 36 : error);
}

int64_t APS5_VABI sceNetRecvfrom(int s, void* buf, size_t len, int flags, void* from, uint32_t* fromlen);

int64_t APS5_VABI sceNetRecv(int s, void* buf, size_t len, int flags) {
    if (!buf && len) return fail(NET_EINVAL);
    if (len > INT_MAX) return fail(NET_EMSGSIZE);
    Sock socket;
    {
        std::lock_guard<std::mutex> lk(g_mutex);
        auto it = g_socks.find(s);
        if (it == g_socks.end()) return fail(NET_EBADF);
        socket = it->second;
    }
    if (socket.p2p && socket.type == NET_SOCK_DGRAM_P2P) return sceNetRecvfrom(s, buf, len, flags, nullptr, nullptr);
    int native_flags;
    if (!recv_flags(flags, socket, native_flags)) return fail(NET_EAGAIN);
    const int result = ::recv(socket.native->value, static_cast<char*>(buf), static_cast<int>(len), native_flags);
    if (result < 0) return stream_read_error(s, socket);
    if (socket.p2p) p2p_count("TCP in  from " + p2p_text(&socket.peer.sin_addr, htons(3658), htons(socket.peer_vport)) + (result == 0 ? " (closed)" : ""), result);
    return result;
}

int64_t APS5_VABI sceNetRecvfrom(int s, void* buf, size_t len, int flags, void* from, uint32_t* fromlen) {
    if (!buf && len) return fail(NET_EINVAL);
    if (len > INT_MAX) return fail(NET_EMSGSIZE);
    if (from && !fromlen) return fail(NET_EINVAL);
    Sock socket;
    {
        std::lock_guard<std::mutex> lk(g_mutex);
        auto it = g_socks.find(s);
        if (it == g_socks.end()) return fail(NET_EBADF);
        socket = it->second;
    }
    int native_flags;
    if (!recv_flags(flags, socket, native_flags)) return fail(NET_EAGAIN);
    if (socket.p2p && socket.type == NET_SOCK_DGRAM_P2P) {
        std::vector<char> datagram(P2P_MAILBOX_HEADER + len);
        const int got = ::recv(socket.native->value, datagram.data(), static_cast<int>(datagram.size()),
                               native_flags & MSG_PEEK);
#ifdef _WIN32
        // A guest buffer smaller than the datagram truncates it, as on the PS4.
        if (got < 0 && WSAGetLastError() == WSAEMSGSIZE) {
            if (from) p2p_guest_address(from, fromlen, datagram.data(), datagram.data() + 4, datagram.data() + 6);
            if (len) std::memcpy(buf, datagram.data() + P2P_MAILBOX_HEADER, len);
            return static_cast<int64_t>(len);
        }
#endif
        if (got < 0) return fail(native_error());
        if (static_cast<std::size_t>(got) < P2P_MAILBOX_HEADER) return fail(NET_EAGAIN);
        const std::size_t payload = static_cast<std::size_t>(got) - P2P_MAILBOX_HEADER;
        if (payload) std::memcpy(buf, datagram.data() + P2P_MAILBOX_HEADER, payload);
        if (from) p2p_guest_address(from, fromlen, datagram.data(), datagram.data() + 4, datagram.data() + 6);
        return static_cast<int64_t>(payload);
    }
    sockaddr_storage peer{};
    NativeLength peer_length = sizeof(peer);
    const int result = ::recvfrom(socket.native->value, static_cast<char*>(buf), static_cast<int>(len),
        native_flags, from ? reinterpret_cast<sockaddr*>(&peer) : nullptr, from ? &peer_length : nullptr);
    if (result < 0) return stream_read_error(s, socket);
    if (socket.p2p) p2p_count("TCP in  from " + p2p_text(&socket.peer.sin_addr, htons(3658), htons(socket.peer_vport)) + (result == 0 ? " (closed)" : ""), result);
    if (from && !native_to_guest_address(peer, from, fromlen)) return fail(NET_EAFNOSUPPORT);
    return result;
}

int64_t APS5_VABI sceNetSend(int s, const void* buf, size_t len, int flags) {
    if (!buf && len) return fail(NET_EINVAL);
    if (len > INT_MAX) return fail(NET_EMSGSIZE);
    Sock socket;
    {
        std::lock_guard<std::mutex> lk(g_mutex);
        auto it = g_socks.find(s);
        if (it == g_socks.end()) return fail(NET_EBADF);
        socket = it->second;
    }
    if (socket.p2p && socket.type == NET_SOCK_DGRAM_P2P) return fail(39);  // EDESTADDRREQ
    if (!send_ready(flags, socket)) return fail(NET_EAGAIN);
    const int result = ::send(socket.native->value, static_cast<const char*>(buf), static_cast<int>(len), 0);
    if (socket.p2p) p2p_count("TCP out to " + p2p_text(&socket.peer.sin_addr, htons(3658), htons(socket.peer_vport)) + (result >= 0 ? "" : " FAILED"), len);
    return result >= 0 ? result : fail(native_error());
}

int64_t APS5_VABI sceNetSendto(int s, const void* buf, size_t len, int flags, const void* to, uint32_t tolen) {
    if (!buf && len) return fail(NET_EINVAL);
    if (len > INT_MAX) return fail(NET_EMSGSIZE);
    Sock socket;
    {
        std::lock_guard<std::mutex> lk(g_mutex);
        auto it = g_socks.find(s);
        if (it == g_socks.end()) return fail(NET_EBADF);
        socket = it->second;
    }
    if (!(socket.p2p && socket.type == NET_SOCK_DGRAM_P2P) && !send_ready(flags, socket)) return fail(NET_EAGAIN);
    if (socket.p2p && socket.type == NET_SOCK_DGRAM_P2P) {
        if (!to || tolen < 10) return fail(39);  // EDESTADDRREQ: P2P sockets are never connected here
        if (len > P2P_MAX_DATAGRAM - P2P_WIRE_HEADER) return fail(NET_EMSGSIZE);
        const int error = p2p_start_transport(0);
        if (error != 0) return fail(error);
        const auto* address = static_cast<const std::uint8_t*>(to);
        if (socket.vport == P2P_RAW_VPORT) {
            sockaddr_in destination{};
            destination.sin_family = AF_INET;
            std::memcpy(&destination.sin_port, address + 2, 2);
            std::memcpy(&destination.sin_addr, address + 4, 4);
            const int sent = p2p_send(destination, static_cast<const char*>(buf), len);
            p2p_count("UDP out to " + p2p_text(&destination.sin_addr, destination.sin_port, 0) + " raw (signaling)" + (sent >= 0 ? "" : " FAILED"), len);
            return sent >= 0 ? static_cast<int64_t>(len) : fail(native_error());
        }
        std::vector<char> datagram(P2P_WIRE_HEADER + len);
        datagram[0] = static_cast<char>(P2P_MAGIC[0]);
        datagram[1] = static_cast<char>(P2P_MAGIC[1]);
        std::memcpy(datagram.data() + 2, address + 8, 2);  // destination vport, network order
        const std::uint16_t source_vport = htons(socket.vport);
        std::memcpy(datagram.data() + 4, &source_vport, 2);
        if (len) std::memcpy(datagram.data() + P2P_WIRE_HEADER, buf, len);
        sockaddr_in destination{};
        destination.sin_family = AF_INET;
        std::memcpy(&destination.sin_port, address + 2, 2);
        std::memcpy(&destination.sin_addr, address + 4, 4);
        if (destination.sin_port == 0) destination.sin_port = htons(p2p_configured_port(0));
        const int sent = p2p_send(destination, datagram.data(), datagram.size());
        p2p_count("UDP out from vport " + std::to_string(socket.vport) + " to " +
                  p2p_text(&destination.sin_addr, destination.sin_port, *reinterpret_cast<const std::uint16_t*>(address + 8)) +
                  (sent >= 0 ? "" : " FAILED"), len);
        return sent >= 0 ? static_cast<int64_t>(len) : fail(native_error());
    }
    int result;
    if (!to) {
        if (tolen != 0) return fail(NET_EINVAL);
        result = ::send(socket.native->value, static_cast<const char*>(buf), static_cast<int>(len), 0);
    } else {
        sockaddr_storage destination{};
        NativeLength destination_length = 0;
        if (!guest_to_native_address(to, tolen, destination, destination_length)) return fail(NET_EINVAL);
        if (destination.ss_family != (socket.family == NET_AF_INET ? AF_INET : AF_INET6)) return fail(NET_EAFNOSUPPORT);
        result = ::sendto(socket.native->value, static_cast<const char*>(buf), static_cast<int>(len), 0,
            reinterpret_cast<const sockaddr*>(&destination), destination_length);
    }
    return result >= 0 ? result : fail(native_error());
}

int APS5_VABI sceNetShutdown(int s, int how) {
    if (how < 0 || how > 2) return fail(NET_EINVAL);
    Sock socket;
    {
        std::lock_guard<std::mutex> lk(g_mutex);
        auto it = g_socks.find(s);
        if (it == g_socks.end()) return fail(NET_EBADF);
        socket = it->second;
    }
    return ::shutdown(socket.native->value, how) == 0 ? 0 : fail(native_error());
}

int APS5_VABI sceNetSetsockopt(int s, int level, int optname, const void* optval, uint32_t optlen) {
    Sock socket;
    {
        std::lock_guard<std::mutex> lk(g_mutex);
        auto it = g_socks.find(s);
        if (it == g_socks.end()) return fail(NET_EBADF);
        socket = it->second;
    }
    if (level != NET_SOL_SOCKET) return socket.p2p ? 0 : fail(NET_EOPNOTSUPP);
    if (!optval || optlen < sizeof(int)) return fail(NET_EINVAL);
    int value = 0;
    std::memcpy(&value, optval, sizeof(value));
    if (optname == NET_SO_NBIO) {
#ifdef _WIN32
        u_long enabled = value != 0;
        if (ioctlsocket(socket.native->value, FIONBIO, &enabled) != 0) return fail(native_error());
#else
        const int old_flags = fcntl(socket.native->value, F_GETFL, 0);
        if (old_flags < 0 || fcntl(socket.native->value, F_SETFL,
            value ? old_flags | O_NONBLOCK : old_flags & ~O_NONBLOCK) != 0) return fail(native_error());
#endif
    } else if (optname == NET_SO_RCVTIMEO || optname == NET_SO_SNDTIMEO) {
        if (value < 0) return fail(NET_EINVAL);
#ifdef _WIN32
        const DWORD timeout_ms = value == 0 ? 0 : static_cast<DWORD>((value + 999) / 1000);
        const int native_option = optname == NET_SO_RCVTIMEO ? SO_RCVTIMEO : SO_SNDTIMEO;
        if (::setsockopt(socket.native->value, SOL_SOCKET, native_option,
                         reinterpret_cast<const char*>(&timeout_ms), sizeof(timeout_ms)) != 0)
            return fail(native_error());
#else
        timeval timeout{};
        timeout.tv_sec = value / 1000000;
        timeout.tv_usec = value % 1000000;
        const int native_option = optname == NET_SO_RCVTIMEO ? SO_RCVTIMEO : SO_SNDTIMEO;
        if (::setsockopt(socket.native->value, SOL_SOCKET, native_option, &timeout, sizeof(timeout)) != 0)
            return fail(native_error());
#endif
    } else if (socket.p2p) {
        // SO_USECRYPTO, SO_USESIGNATURE, buffer sizes and the like: the transport handles these.
        return 0;
    } else if (optname == 0x4 || optname == 0x20 || optname == 0x1001 || optname == 0x1002) {
        // SO_REUSEADDR, SO_BROADCAST, SO_SNDBUF and SO_RCVBUF have the same meaning on the host.
        const int native_option = optname == 0x4 ? SO_REUSEADDR : optname == 0x20 ? SO_BROADCAST
                                : optname == 0x1001 ? SO_SNDBUF : SO_RCVBUF;
        if (::setsockopt(socket.native->value, SOL_SOCKET, native_option,
                         reinterpret_cast<const char*>(&value), sizeof(value)) != 0)
            return fail(native_error());
        return 0;
    } else {
        return fail(NET_EOPNOTSUPP);
    }
    std::lock_guard<std::mutex> lk(g_mutex);
    auto it = g_socks.find(s);
    if (it != g_socks.end()) {
        if (optname == NET_SO_NBIO) it->second.nonblock = value != 0;
        if (optname == NET_SO_RCVTIMEO) it->second.rcv_timeout_us = value;
        if (optname == NET_SO_SNDTIMEO) it->second.snd_timeout_us = value;
    }
    return 0;
}

int APS5_VABI sceNetGetsockopt(int s, int level, int optname, void* optval, uint32_t* optlen) {
    Sock socket;
    {
        std::lock_guard<std::mutex> lk(g_mutex);
        auto it = g_socks.find(s);
        if (it == g_socks.end()) return fail(NET_EBADF);
        socket = it->second;
    }
    if (optval == nullptr || optlen == nullptr || *optlen < sizeof(int)) {
        return fail(NET_EINVAL);
    }
    if (level != NET_SOL_SOCKET && !socket.p2p) return fail(NET_EOPNOTSUPP);
    int value = 0;
    switch (level != NET_SOL_SOCKET ? -1 : optname) {
        case NET_SO_NBIO: value = socket.nonblock ? 1 : 0; break;
        case NET_SO_RCVTIMEO: value = socket.rcv_timeout_us; break;
        case NET_SO_SNDTIMEO: value = socket.snd_timeout_us; break;
        case 0x1007: value = 0; break;            // SO_ERROR
        case 0x1008: value = socket.type; break;  // SO_TYPE
        case 0x1001:                              // SO_SNDBUF
        case 0x1002: {                            // SO_RCVBUF
            NativeLength length = sizeof(value);
            if (::getsockopt(socket.native->value, SOL_SOCKET, optname == 0x1001 ? SO_SNDBUF : SO_RCVBUF,
                             reinterpret_cast<char*>(&value), &length) != 0)
                value = 65536;
            break;
        }
        default:
            // P2P-only options (SO_USECRYPTO and the like) read back as off.
            if (!socket.p2p) return fail(NET_EOPNOTSUPP);
            value = 0;
            break;
    }
    std::memcpy(optval, &value, sizeof(value));
    *optlen = sizeof(value);
    return 0;
}

int APS5_VABI sceNetGetsockname(int s, void* addr, uint32_t* addrlen) {
    Sock socket;
    {
        std::lock_guard<std::mutex> lk(g_mutex);
        auto it = g_socks.find(s);
        if (it == g_socks.end()) return fail(NET_EBADF);
        socket = it->second;
    }
    if (!addr || !addrlen) return fail(NET_EINVAL);
    if (socket.p2p) {
        const std::uint32_t any = 0;
        const std::uint16_t port = htons(p2p_transport().port != 0 ? p2p_transport().port : p2p_configured_port(0));
        const std::uint16_t vport = htons(socket.vport);
        p2p_guest_address(addr, addrlen, &any, &port, &vport);
        return 0;
    }
    sockaddr_storage native{};
    NativeLength native_length = sizeof(native);
    if (::getsockname(socket.native->value, reinterpret_cast<sockaddr*>(&native), &native_length) != 0)
        return fail(native_error());
    return native_to_guest_address(native, addr, addrlen) ? 0 : fail(NET_EAFNOSUPPORT);
}

int APS5_VABI sceNetGetpeername(int s, void* addr, uint32_t* addrlen) {
    Sock socket;
    {
        std::lock_guard<std::mutex> lk(g_mutex);
        auto it = g_socks.find(s);
        if (it == g_socks.end()) return fail(NET_EBADF);
        socket = it->second;
    }
    if (!addr || !addrlen) return fail(NET_EINVAL);
    if (socket.p2p) {
        if (socket.peer.sin_family != AF_INET) return fail(57);  // ENOTCONN
        const std::uint16_t port = htons(p2p_configured_port(0));
        const std::uint16_t vport = htons(socket.peer_vport);
        p2p_guest_address(addr, addrlen, &socket.peer.sin_addr, &port, &vport);
        return 0;
    }
    sockaddr_storage native{};
    NativeLength native_length = sizeof(native);
    if (::getpeername(socket.native->value, reinterpret_cast<sockaddr*>(&native), &native_length) != 0)
        return fail(native_error());
    return native_to_guest_address(native, addr, addrlen) ? 0 : fail(NET_EAFNOSUPPORT);
}

int APS5_VABI sceNetSendmsg() {
    return fail(NET_EOPNOTSUPP);
}

int APS5_VABI sceNetRecvmsg() {
    return fail(NET_EOPNOTSUPP);
}

int APS5_VABI sceNetShowIfconfig() {
    return 0;
}

int APS5_VABI sceNetGetSockInfo(int s, void* info, int n, int flags) {
    (void)info;
    (void)n;
    (void)flags;
    std::lock_guard<std::mutex> lk(g_mutex);
    return g_socks.count(s) != 0 ? 0 : fail(NET_EBADF);
}

int APS5_VABI sceNetEpollCreate(const char* name, int flags) {
    (void)name;
    (void)flags;
    std::lock_guard<std::mutex> lk(g_mutex);
    const int id = g_next_epoll++;
    g_epolls.insert(id);
    g_epoll_socks.emplace(id, std::map<int, NetEpollEvent>{});
    return id;
}

int APS5_VABI sceNetEpollDestroy(int eid) {
    std::lock_guard<std::mutex> lk(g_mutex);
    if (g_epolls.erase(eid) == 0) {
        return fail(NET_EBADF);
    }
    g_epoll_socks.erase(eid);
    g_epoll_aborted.erase(eid);
    g_cv.notify_all();
    return 0;
}

int APS5_VABI sceNetEpollAbort(int eid, int flags) {
    (void)flags;
    std::lock_guard<std::mutex> lk(g_mutex);
    if (g_epolls.count(eid) == 0) {
        return fail(NET_EBADF);
    }
    g_epoll_aborted.insert(eid);
    g_cv.notify_all();
    return 0;
}

int APS5_VABI sceNetEpollControl(int eid, int op, int id, const NetEpollEvent* event) {
    std::lock_guard<std::mutex> lk(g_mutex);
    if (g_epolls.count(eid) == 0) {
        return fail(NET_EBADF);
    }
    if (op < 1 || op > 3) return fail(NET_EINVAL);
    if (op != 2 && !event) return fail(NET_EINVAL);
    if (op != 2 && g_socks.count(id) == 0) return fail(NET_EBADF);
    auto& registrations = g_epoll_socks[eid];
    if (op == 1) {
        if (!registrations.emplace(id, *event).second) return fail(NET_EADDRINUSE);
    } else if (op == 2) {
        if (registrations.erase(id) == 0) return fail(NET_ENOENT);
    } else {
        auto registration = registrations.find(id);
        if (registration == registrations.end()) return fail(NET_ENOENT);
        registration->second = *event;
    }
    g_cv.notify_all();
    return 0;
}

int APS5_VABI sceNetEpollWait(int eid, NetEpollEvent* events, int maxevents, int timeout) {
    if (!events || maxevents <= 0) return fail(NET_EINVAL);
    const auto deadline = timeout > 0
        ? std::chrono::steady_clock::now() + std::chrono::microseconds(timeout)
        : std::chrono::steady_clock::time_point::max();
    for (;;) {
        std::vector<NetEpollEvent> registered_events;
        std::vector<std::shared_ptr<NativeSocketHandle>> native_sockets;
        {
            std::lock_guard<std::mutex> lk(g_mutex);
            if (g_epolls.count(eid) == 0) return fail(NET_EBADF);
            if (g_epoll_aborted.erase(eid) != 0) return fail(NET_ECONNABORTED);
            const auto registration = g_epoll_socks.find(eid);
            if (registration != g_epoll_socks.end()) {
                for (const auto& entry : registration->second) {
                    const auto socket = g_socks.find(entry.first);
                    if (socket == g_socks.end()) continue;
                    registered_events.push_back(entry.second);
                    native_sockets.push_back(socket->second.native);
                }
            }
        }
        if (registered_events.empty()) {
            if (timeout == 0) return 0;
            std::unique_lock<std::mutex> lk(g_mutex);
            const auto now = std::chrono::steady_clock::now();
            if (timeout > 0 && now >= deadline) return 0;
            const auto slice = std::chrono::milliseconds(100);
            const auto wake = timeout > 0 ? std::min(deadline, now + slice) : now + slice;
            g_cv.wait_until(lk, wake);
            continue;
        }

#ifdef _WIN32
        std::vector<WSAPOLLFD> descriptors(registered_events.size());
        for (std::size_t index = 0; index < descriptors.size(); ++index) {
            descriptors[index].fd = native_sockets[index]->value;
            if (registered_events[index].events & 1) descriptors[index].events |= POLLRDNORM;
            if (registered_events[index].events & 4) descriptors[index].events |= POLLWRNORM;
        }
#else
        std::vector<pollfd> descriptors(registered_events.size());
        for (std::size_t index = 0; index < descriptors.size(); ++index) {
            descriptors[index].fd = native_sockets[index]->value;
            if (registered_events[index].events & 1) descriptors[index].events |= POLLIN;
            if (registered_events[index].events & 4) descriptors[index].events |= POLLOUT;
        }
#endif
        const auto now = std::chrono::steady_clock::now();
        if (timeout > 0 && now >= deadline) return 0;
        int wait_ms = 100;
        if (timeout == 0) wait_ms = 0;
        else if (timeout > 0) {
            const auto remaining = std::chrono::duration_cast<std::chrono::microseconds>(deadline - now).count();
            wait_ms = static_cast<int>(std::min<std::int64_t>(100, (remaining + 999) / 1000));
        }
#ifdef _WIN32
        const int ready_count = WSAPoll(descriptors.data(), static_cast<ULONG>(descriptors.size()), wait_ms);
#else
        const int ready_count = ::poll(descriptors.data(), descriptors.size(), wait_ms);
#endif
        if (ready_count < 0) return fail(native_error());
        {
            std::lock_guard<std::mutex> lk(g_mutex);
            if (g_epolls.count(eid) == 0) return fail(NET_EBADF);
            if (g_epoll_aborted.erase(eid) != 0) return fail(NET_ECONNABORTED);
        }
        if (ready_count > 0) {
            int count = 0;
            for (std::size_t index = 0; index < descriptors.size() && count < maxevents; ++index) {
                const auto native_events = descriptors[index].revents;
                if (!native_events) continue;
                std::uint32_t guest_events = 0;
#ifdef _WIN32
                if (native_events & (POLLRDNORM | POLLPRI)) guest_events |= 1;
                if (native_events & POLLWRNORM) guest_events |= 4;
#else
                if (native_events & (POLLIN | POLLPRI)) guest_events |= 1;
                if (native_events & POLLOUT) guest_events |= 4;
#endif
                if (native_events & POLLERR) guest_events |= 8;
                if (native_events & POLLHUP) guest_events |= 16;
                events[count] = registered_events[index];
                events[count].events = guest_events;
                ++count;
            }
            if (count > 0) return count;
        }
        if (timeout == 0) return 0;
    }
}

// select() over network sockets, for runtimes whose libkernel has none (GT7's): see libkernel's
// Socket.cpp, which does the same through these epoll calls. fd_set is FreeBSD's (a bit per
// descriptor in 64-bit words), timeval two 64-bit fields.
int APS5_VABI select_nid_postfix(int nfds, void* readfds, void* writefds, void* exceptfds, const void* timeout) {
    if (nfds < 0) return fail(NET_EINVAL);
    if (nfds > 1024) nfds = 1024;
    auto* read_bits = static_cast<std::uint64_t*>(readfds);
    auto* write_bits = static_cast<std::uint64_t*>(writefds);
    auto has = [](const std::uint64_t* bits, int fd) { return bits && ((bits[fd / 64] >> (fd % 64)) & 1); };

    int timeout_us = -1;
    if (timeout) {
        const auto* tv = static_cast<const std::int64_t*>(timeout);
        const std::int64_t total = tv[0] * 1000000 + tv[1];
        timeout_us = total <= 0 ? 0 : total > 0x7FFFFFFF ? 0x7FFFFFFF : static_cast<int>(total);
    }

    const int epoll = sceNetEpollCreate("select", 0);
    if (epoll < 0) return -1;
    int watched = 0;
    for (int fd = 0; fd < nfds; ++fd) {
        NetEpollEvent event{};
        event.events = (has(read_bits, fd) ? 1u : 0u) | (has(write_bits, fd) ? 4u : 0u);
        if (event.events == 0) continue;
        event.ident = static_cast<std::uint64_t>(fd);
        if (sceNetEpollControl(epoll, 1, fd, &event) == 0) ++watched;
    }
    std::vector<NetEpollEvent> ready(64);
    int got = 0;
    if (watched > 0) {
        got = sceNetEpollWait(epoll, ready.data(), static_cast<int>(ready.size()), timeout_us);
    } else if (timeout_us != 0) {
        std::this_thread::sleep_for(std::chrono::microseconds(timeout_us < 0 ? 100000 : timeout_us));
    }
    sceNetEpollDestroy(epoll);
    if (got < 0) got = 0;
    {
        static std::atomic<int> lines{0};
        if (lines.fetch_add(1) < 100)
            std::fprintf(stderr, "[select] nfds %d watched %d timeout %d us -> %d ready\n", nfds, watched, timeout_us, got);
    }

    const int words = (nfds + 63) / 64;
    std::vector<std::uint64_t> new_read(words > 0 ? words : 1, 0), new_write(words > 0 ? words : 1, 0);
    int count = 0;
    for (int i = 0; i < got; ++i) {
        const int fd = static_cast<int>(ready[i].ident);
        if (fd < 0 || fd >= nfds) continue;
        if ((ready[i].events & (1u | 8u | 16u)) && has(read_bits, fd)) {
            new_read[fd / 64] |= 1ull << (fd % 64);
            ++count;
        }
        if ((ready[i].events & (4u | 8u | 16u)) && has(write_bits, fd)) {
            new_write[fd / 64] |= 1ull << (fd % 64);
            ++count;
        }
    }
    if (read_bits) std::memcpy(read_bits, new_read.data(), words * sizeof(std::uint64_t));
    if (write_bits) std::memcpy(write_bits, new_write.data(), words * sizeof(std::uint64_t));
    if (exceptfds) std::memset(exceptfds, 0, words * sizeof(std::uint64_t));
    return count;
}

// Byte order and text conversion.
uint32_t APS5_VABI sceNetHtonl_nid_postfix(uint32_t host32) { return swap32(host32); }
uint16_t APS5_VABI sceNetHtons_nid_postfix(uint16_t host16) { return swap16(host16); }
uint32_t APS5_VABI sceNetNtohl_nid_postfix(uint32_t net32) { return swap32(net32); }
uint16_t APS5_VABI sceNetNtohs_nid_postfix(uint16_t net16) { return swap16(net16); }

int APS5_VABI sceNetInetPton(int af, const char* src, void* dst) {
    if (src == nullptr || dst == nullptr) {
        return fail(NET_EINVAL);
    }
    if (af != NET_AF_INET && af != NET_AF_INET6) {
        return fail(NET_EAFNOSUPPORT);
    }
#ifdef _WIN32
    return InetPtonA(af == NET_AF_INET ? AF_INET : AF_INET6, src, dst);
#else
    return ::inet_pton(af == NET_AF_INET ? AF_INET : AF_INET6, src, dst);
#endif
}

const char* APS5_VABI sceNetInetNtop(int af, const void* src, char* dst, uint32_t size) {
    if (src == nullptr || dst == nullptr || size == 0) {
        *errno_slot() = NET_EINVAL;
        return nullptr;
    }
    if (af != NET_AF_INET && af != NET_AF_INET6) {
        *errno_slot() = NET_EAFNOSUPPORT;
        return nullptr;
    }
#ifdef _WIN32
    return InetNtopA(af == NET_AF_INET ? AF_INET : AF_INET6, const_cast<void*>(src), dst, size);
#else
    return ::inet_ntop(af == NET_AF_INET ? AF_INET : AF_INET6, src, dst, size);
#endif
}

int APS5_VABI sceNetEtherNtostr(const NetEtherAddr* n, char* str, size_t len) {
    if (n == nullptr || str == nullptr || len < 18) {
        return fail(NET_EINVAL);
    }
    std::snprintf(str, len, "%02x:%02x:%02x:%02x:%02x:%02x", n->data[0], n->data[1], n->data[2], n->data[3], n->data[4], n->data[5]);
    return 0;
}

int APS5_VABI sceNetGetMacAddress(NetEtherAddr* addr, int flags) {
    (void)flags;
    if (addr == nullptr) {
        return fail(NET_EINVAL);
    }
    // Keep guest identity stable without exposing the host adapter address.
    const std::uint8_t mac[6] = {0x02, 0x50, 0x53, 0x35, 0x00, 0x01};
    std::memcpy(addr->data, mac, 6);
    return 0;
}

// Resolver results use the guest IPv4 address format while delegating lookup to host DNS.
int APS5_VABI sceNetResolverCreate(const char* name, int memid, int flags) {
    (void)name;
    (void)memid;
    (void)flags;
    std::lock_guard<std::mutex> lk(g_mutex);
    const int id = g_next_resolver++;
    g_resolvers.insert(id);
    return id;
}

int APS5_VABI sceNetResolverDestroy(int rid) {
    std::lock_guard<std::mutex> lk(g_mutex);
    return g_resolvers.erase(rid) != 0 ? 0 : fail(NET_EBADF);
}

int APS5_VABI sceNetResolverStartNtoa(int rid, const char* hostname, void* addr, int timeout, int retry, int flags) {
    install_game_log();
    (void)timeout;
    (void)retry;
    (void)flags;
    if (!hostname || !addr) return fail(NET_EINVAL);
    {
        std::lock_guard<std::mutex> lk(g_mutex);
        if (g_resolvers.count(rid) == 0) return fail(NET_EBADF);
    }
    if (!initialize_sockets()) return fail(5);
    addrinfo hints{};
    hints.ai_family = AF_INET;
    addrinfo* results = nullptr;
    // With online play on, Polyphony's servers are RyGTServer: GT7's online service (Vegas) looks
    // its hosts up itself before connecting, sometimes still as templates such as
    // "asset.{stage}.{base_domain}", which no DNS server knows.
    const std::string name = hostname;
    const bool polyphony = name.find('{') != std::string::npos || name.find("gran-turismo.com") != std::string::npos ||
        name.find("granturismo-online.net") != std::string::npos;
    if (!RyGTOnline::Enabled()) {
        skip_offline_retry_waits();  // PERF-GT7-261
        *errno_slot() = NET_ENOENT;
        return NET_ERROR_RESOLVER_ENODNS;
    }
    const char* lookup = polyphony ? RyGTOnline::Get().serverHost.c_str() : hostname;
    if (lookup != hostname) log_soft(__func__, ("sending " + name + " to RyGTServer").c_str());
    const int result = ::getaddrinfo(lookup, nullptr, &hints, &results);
    if (result != 0) {
        *errno_slot() = result == EAI_AGAIN ? NET_ETIMEDOUT : NET_ENOENT;
        log_soft(__func__, ("host DNS lookup failed for " + std::string(hostname)).c_str());
        return NET_ERROR_RESOLVER_ENODNS;
    }
    const auto* address = reinterpret_cast<const sockaddr_in*>(results->ai_addr);
    std::memcpy(addr, &address->sin_addr, sizeof(address->sin_addr));
    if (lookup != hostname) {
        std::lock_guard<std::mutex> lk(g_polyphony_mutex);
        g_polyphony_addresses.insert(address->sin_addr.s_addr);
    }
    ::freeaddrinfo(results);
    return 0;
}

int APS5_VABI sceNetResolverStartAton(int rid, const void* addr, char* hostname, int len, int timeout, int retry, int flags) {
    (void)timeout;
    (void)retry;
    (void)flags;
    if (!addr || !hostname || len <= 0) return fail(NET_EINVAL);
    {
        std::lock_guard<std::mutex> lk(g_mutex);
        if (g_resolvers.count(rid) == 0) return fail(NET_EBADF);
    }
    if (!initialize_sockets()) return fail(5);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    std::memcpy(&address.sin_addr, addr, sizeof(address.sin_addr));
    const int result = ::getnameinfo(reinterpret_cast<const sockaddr*>(&address), sizeof(address), hostname,
        static_cast<NativeLength>(len), nullptr, 0, NI_NAMEREQD);
    if (result != 0) {
        *errno_slot() = result == EAI_AGAIN ? NET_ETIMEDOUT : NET_ENOENT;
        log_soft(__func__, "host reverse DNS lookup failed");
        return NET_ERROR_RESOLVER_ENODNS;
    }
    return 0;
}
}
