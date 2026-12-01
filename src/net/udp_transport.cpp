#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

#include "net/transport.hpp"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <map>

namespace aw2::net {

namespace {

std::atomic<int> g_active_transport_sockets{0};

constexpr uint8_t kUdpFrameMagic = 0xA2;
constexpr uint8_t kFrameKeepAlive = 0x01;
constexpr uint8_t kFrameGoodbye = 0x02;
constexpr uint8_t kFramePayload = 0x03;
constexpr uint8_t kFrameFragment = 0x04;
constexpr size_t kMaxUdpFragPayload = 1100;  // Safe below 1200-byte internet/VPN MTU
constexpr uint16_t kMaxUdpFragParts = 4096;  // Up to ~4.4 MB per message

void PutU16LE(uint8_t* dst, uint16_t v) {
    dst[0] = static_cast<uint8_t>(v & 0xFFu);
    dst[1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
}

uint16_t GetU16LE(const uint8_t* src) {
    return static_cast<uint16_t>(src[0]) | (static_cast<uint16_t>(src[1]) << 8);
}

void PutU32LE(uint8_t* dst, uint32_t v) {
    for (int i = 0; i < 4; ++i) {
        dst[i] = static_cast<uint8_t>((v >> (8 * i)) & 0xFFu);
    }
}

uint32_t GetU32LE(const uint8_t* src) {
    uint32_t v = 0;
    for (int i = 0; i < 4; ++i) {
        v |= static_cast<uint32_t>(src[i]) << (8 * i);
    }
    return v;
}

void PutU64LE(uint8_t* dst, uint64_t v) {
    for (int i = 0; i < 8; ++i) {
        dst[i] = static_cast<uint8_t>((v >> (8 * i)) & 0xFFu);
    }
}

uint64_t GetU64LE(const uint8_t* src) {
    uint64_t v = 0;
    for (int i = 0; i < 8; ++i) {
        v |= static_cast<uint64_t>(src[i]) << (8 * i);
    }
    return v;
}

bool SameSockAddr(const sockaddr_in& a, const sockaddr_in& b) {
    return a.sin_family == b.sin_family &&
           a.sin_addr.s_addr == b.sin_addr.s_addr &&
           a.sin_port == b.sin_port;
}

bool ParseHostPort(const std::string& target, std::string& out_host, uint16_t& out_port) {
    std::string s = target;
    if (s.rfind("udp://", 0) == 0) {
        s = s.substr(6);
    }
    const size_t colon = s.rfind(':');
    if (colon == std::string::npos) {
        out_host = s.empty() ? "127.0.0.1" : s;
        out_port = kDefaultUdpPort;
        return true;
    }
    out_host = s.substr(0, colon);
    if (out_host.empty()) out_host = "127.0.0.1";
    const unsigned long p = std::strtoul(s.c_str() + colon + 1, nullptr, 10);
    if (p == 0 || p > 65535) return false;
    out_port = static_cast<uint16_t>(p);
    return true;
}

class DirectUdpTransport final : public ITransport {
public:
    explicit DirectUdpTransport(const TransportConfig& cfg) : cfg_(cfg) {
        if (cfg_.node_token == 0) {
            const uint64_t pid = static_cast<uint64_t>(GetCurrentProcessId());
            const uint64_t tick = static_cast<uint64_t>(GetTickCount64());
            cfg_.node_token = (pid << 32) ^ (tick * 0x9E3779B97F4A7C15ULL) ^ 0xA2C0055AA5500C2AULL;
        }
    }

    ~DirectUdpTransport() override {
        Stop();
    }

    TransportKind Kind() const override { return TransportKind::DirectUdp; }
    TransportRole Role() const override { return role_; }
    bool IsActive() const override { return sock_ != INVALID_SOCKET && role_ != TransportRole::None; }

    bool StartHost(uint16_t port, std::string& out_connect_info, std::string& out_err) override {
        Stop();
        if (!EnsureWsa(out_err)) return false;

        SOCKET s = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (s == INVALID_SOCKET) {
            out_err = "socket(AF_INET, SOCK_DGRAM) failed";
            return false;
        }
        g_active_transport_sockets.fetch_add(1, std::memory_order_relaxed);
        sock_ = s;

        u_long nb = 1;
        ::ioctlsocket(sock_, FIONBIO, &nb);

        int bufSize = 4 * 1024 * 1024;
        ::setsockopt(sock_, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char*>(&bufSize), sizeof(bufSize));
        ::setsockopt(sock_, SOL_SOCKET, SO_SNDBUF, reinterpret_cast<const char*>(&bufSize), sizeof(bufSize));

        // Disable Windows UDP WSAECONNRESET (SIO_UDP_CONNRESET) when a local peer closes its socket.
        DWORD bytesReturned = 0;
        BOOL newBehavior = FALSE;
        constexpr DWORD kSioUdpConnReset = _WSAIOW(IOC_VENDOR, 12);
        ::WSAIoctl(sock_, kSioUdpConnReset, &newBehavior, sizeof(newBehavior),
                   nullptr, 0, &bytesReturned, nullptr, nullptr);

        sockaddr_in bindAddr{};
        bindAddr.sin_family = AF_INET;
        bindAddr.sin_addr.s_addr = htonl(INADDR_ANY);
        bindAddr.sin_port = htons(port);

        if (::bind(sock_, reinterpret_cast<const sockaddr*>(&bindAddr), sizeof(bindAddr)) == SOCKET_ERROR) {
            const int err = WSAGetLastError();
            Stop();
            out_err = "UDP bind failed on port " + std::to_string(port) + " (WSA " + std::to_string(err) + ")";
            return false;
        }

        sockaddr_in actual{};
        int actualLen = sizeof(actual);
        if (::getsockname(sock_, reinterpret_cast<sockaddr*>(&actual), &actualLen) == 0) {
            local_port_ = ntohs(actual.sin_port);
        } else {
            local_port_ = port;
        }

        role_ = TransportRole::Host;
        connect_info_ = "127.0.0.1:" + std::to_string(local_port_);
        out_connect_info = connect_info_;
        return true;
    }

    bool StartClient(const std::string& target, std::string& out_err) override {
        Stop();
        if (!EnsureWsa(out_err)) return false;

        std::string hostStr;
        uint16_t hostPort = 0;
        if (!ParseHostPort(target, hostStr, hostPort)) {
            out_err = "invalid UDP target (expected ip:port): " + target;
            return false;
        }

        sockaddr_in hostAddr{};
        hostAddr.sin_family = AF_INET;
        hostAddr.sin_port = htons(hostPort);
        if (::inet_pton(AF_INET, hostStr.c_str(), &hostAddr.sin_addr) != 1) {
            addrinfo hints{};
            hints.ai_family = AF_INET;
            hints.ai_socktype = SOCK_DGRAM;
            addrinfo* res = nullptr;
            if (::getaddrinfo(hostStr.c_str(), nullptr, &hints, &res) != 0 || !res) {
                out_err = "failed to resolve UDP host: " + hostStr;
                return false;
            }
            hostAddr.sin_addr = reinterpret_cast<sockaddr_in*>(res->ai_addr)->sin_addr;
            ::freeaddrinfo(res);
        }

        SOCKET s = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (s == INVALID_SOCKET) {
            out_err = "socket(AF_INET, SOCK_DGRAM) failed";
            return false;
        }
        g_active_transport_sockets.fetch_add(1, std::memory_order_relaxed);
        sock_ = s;

        u_long nb = 1;
        ::ioctlsocket(sock_, FIONBIO, &nb);

        int bufSize = 4 * 1024 * 1024;
        ::setsockopt(sock_, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char*>(&bufSize), sizeof(bufSize));
        ::setsockopt(sock_, SOL_SOCKET, SO_SNDBUF, reinterpret_cast<const char*>(&bufSize), sizeof(bufSize));

        DWORD bytesReturned = 0;
        BOOL newBehavior = FALSE;
        constexpr DWORD kSioUdpConnReset = _WSAIOW(IOC_VENDOR, 12);
        ::WSAIoctl(sock_, kSioUdpConnReset, &newBehavior, sizeof(newBehavior),
                   nullptr, 0, &bytesReturned, nullptr, nullptr);

        sockaddr_in bindAddr{};
        bindAddr.sin_family = AF_INET;
        bindAddr.sin_addr.s_addr = htonl(INADDR_ANY);
        bindAddr.sin_port = 0;
        if (::bind(sock_, reinterpret_cast<const sockaddr*>(&bindAddr), sizeof(bindAddr)) == SOCKET_ERROR) {
            Stop();
            out_err = "UDP client bind failed";
            return false;
        }

        sockaddr_in actual{};
        int actualLen = sizeof(actual);
        if (::getsockname(sock_, reinterpret_cast<sockaddr*>(&actual), &actualLen) == 0) {
            local_port_ = ntohs(actual.sin_port);
        }

        PeerEntry hostPeer{};
        hostPeer.peer_id = kHostPeerId;
        hostPeer.addr = hostAddr;
        hostPeer.node_token = 0;
        hostPeer.last_recv_ms = 0;
        hostPeer.connected = true;
        peers_[kHostPeerId] = hostPeer;

        role_ = TransportRole::Client;
        connect_info_ = hostStr + ":" + std::to_string(hostPort);

        // Immediately send an initial keepalive/hello frame so the host registers our peer slot right away.
        SendControlFrame(hostAddr, kFrameKeepAlive);
        return true;
    }

    void Stop() override {
        if (sock_ != INVALID_SOCKET) {
            for (const auto& kv : peers_) {
                if (kv.second.connected) {
                    SendControlFrame(kv.second.addr, kFrameGoodbye);
                    SendControlFrame(kv.second.addr, kFrameGoodbye);
                }
            }
            ::closesocket(sock_);
            sock_ = INVALID_SOCKET;
            g_active_transport_sockets.fetch_sub(1, std::memory_order_relaxed);
        }
        peers_.clear();
        frag_reassembly_.clear();
        role_ = TransportRole::None;
        local_port_ = 0;
        connect_info_.clear();
        last_keepalive_sent_ms_ = 0;
        last_poll_ms_ = 0;
    }

    bool Send(uint32_t to_peer, uint8_t channel, SendMode /*mode*/, const uint8_t* data, size_t size) override {
        if (!IsActive()) return false;
        auto it = peers_.find(to_peer);
        if (it == peers_.end() || !it->second.connected) return false;

        if (size <= kMaxUdpFragPayload) {
            std::vector<uint8_t> frame(11 + size);
            frame[0] = kUdpFrameMagic;
            frame[1] = kFramePayload;
            frame[2] = channel;
            PutU64LE(&frame[3], cfg_.node_token);
            if (size > 0 && data) {
                std::memcpy(&frame[11], data, size);
            }
            return SendRaw(it->second.addr, frame.data(), frame.size());
        }

        const size_t partCountSz = (size + kMaxUdpFragPayload - 1) / kMaxUdpFragPayload;
        if (partCountSz == 0 || partCountSz > kMaxUdpFragParts) {
            ++stats_.send_errors;
            return false;
        }
        const uint16_t partCount = static_cast<uint16_t>(partCountSz);
        const uint32_t msgId = ++next_frag_msg_id_;
        bool allOk = true;
        for (uint16_t partIdx = 0; partIdx < partCount; ++partIdx) {
            const size_t offset = static_cast<size_t>(partIdx) * kMaxUdpFragPayload;
            const size_t chunk = std::min<size_t>(kMaxUdpFragPayload, size - offset);
            std::vector<uint8_t> frame(19 + chunk);
            frame[0] = kUdpFrameMagic;
            frame[1] = kFrameFragment;
            frame[2] = channel;
            PutU64LE(&frame[3], cfg_.node_token);
            PutU32LE(&frame[11], msgId);
            PutU16LE(&frame[15], partIdx);
            PutU16LE(&frame[17], partCount);
            std::memcpy(&frame[19], data + offset, chunk);
            if (!SendRaw(it->second.addr, frame.data(), frame.size())) {
                allOk = false;
            }
        }
        if (allOk) {
            ++stats_.packets_sent;
            stats_.bytes_sent += size;
        }
        return allOk;
    }

    void Broadcast(uint8_t channel, SendMode mode, const uint8_t* data, size_t size) override {
        for (const auto& kv : peers_) {
            if (kv.second.connected) {
                Send(kv.first, channel, mode, data, size);
            }
        }
    }

    void Poll(uint64_t now_ms,
              std::vector<IncomingPacket>& out_packets,
              std::vector<uint32_t>& out_disconnected_peers) override {
        out_packets.clear();
        out_disconnected_peers.clear();
        if (!IsActive()) return;

        // Local main-thread stall compensation: Northlight level loads can block the main thread
        // for 15-45s between Poll() calls. Shift peer timestamps forward by the local freeze gap
        // so we never falsely time out a healthy remote peer while our own thread was loading.
        if (last_poll_ms_ != 0 && now_ms > last_poll_ms_ + 1500) {
            const uint64_t stallMs = now_ms - last_poll_ms_;
            for (auto& kv : peers_) {
                if (kv.second.connected && kv.second.last_recv_ms != 0) {
                    kv.second.last_recv_ms += stallMs;
                }
            }
        }

        for (auto& kv : peers_) {
            if (kv.second.last_recv_ms == 0) {
                kv.second.last_recv_ms = now_ms;
            }
        }

        uint8_t buf[65536];
        for (int iter = 0; iter < 2048; ++iter) {
            sockaddr_in fromAddr{};
            int fromLen = sizeof(fromAddr);
            const int n = ::recvfrom(sock_, reinterpret_cast<char*>(buf), sizeof(buf), 0,
                                     reinterpret_cast<sockaddr*>(&fromAddr), &fromLen);
            if (n <= 0) {
                break;
            }
            if (n < 11 || buf[0] != kUdpFrameMagic) {
                continue;
            }

            const uint8_t frameType = buf[1];
            const uint8_t channel = buf[2];
            const uint64_t senderToken = GetU64LE(&buf[3]);

            if (frameType == kFrameGoodbye) {
                const uint32_t existingPeer = FindExistingPeer(fromAddr, senderToken);
                if (existingPeer != kInvalidPeerId) {
                    auto it = peers_.find(existingPeer);
                    if (it != peers_.end() && it->second.connected) {
                        if (role_ == TransportRole::Host) {
                            it->second.connected = false;
                            it->second.node_token = 0;
                        }
                        out_disconnected_peers.push_back(existingPeer);
                    }
                }
                continue;
            }

            const uint32_t peerId = ResolveOrAssignPeer(fromAddr, senderToken, now_ms);
            if (peerId == kInvalidPeerId) {
                continue;
            }

            if (frameType == kFrameKeepAlive) {
                ++stats_.keepalives_received;
                // If we are the host and a client just sent a keepalive, answer once if we haven't sent recently.
                if (role_ == TransportRole::Host && (now_ms - last_keepalive_sent_ms_ >= cfg_.keepalive_interval_ms / 2)) {
                    SendControlFrame(fromAddr, kFrameKeepAlive);
                    last_keepalive_sent_ms_ = now_ms;
                }
                continue;
            }
            if (frameType == kFramePayload) {
                const size_t payloadLen = static_cast<size_t>(n - 11);
                ++stats_.packets_received;
                stats_.bytes_received += payloadLen;
                IncomingPacket pkt;
                pkt.from_peer = peerId;
                pkt.channel = channel;
                pkt.data.assign(buf + 11, buf + 11 + payloadLen);
                out_packets.push_back(std::move(pkt));
            } else if (frameType == kFrameFragment && n >= 19) {
                const uint32_t msgId = GetU32LE(&buf[11]);
                const uint16_t partIdx = GetU16LE(&buf[15]);
                const uint16_t partCount = GetU16LE(&buf[17]);
                if (partCount == 0 || partCount > kMaxUdpFragParts || partIdx >= partCount) {
                    continue;
                }
                const uint64_t fragKey = (static_cast<uint64_t>(peerId) << 32) | msgId;
                auto& entry = frag_reassembly_[fragKey];
                if (entry.part_count == 0) {
                    entry.channel = channel;
                    entry.part_count = partCount;
                    entry.created_ms = now_ms;
                    entry.parts.resize(partCount);
                    entry.got.assign(partCount, 0);
                }
                if (entry.part_count == partCount && !entry.got[partIdx]) {
                    entry.got[partIdx] = 1;
                    entry.parts[partIdx].assign(buf + 19, buf + n);
                    ++entry.received_count;
                    if (entry.received_count == entry.part_count) {
                        size_t totalLen = 0;
                        for (const auto& pt : entry.parts) totalLen += pt.size();
                        IncomingPacket pkt;
                        pkt.from_peer = peerId;
                        pkt.channel = entry.channel;
                        pkt.data.reserve(totalLen);
                        for (const auto& pt : entry.parts) {
                            pkt.data.insert(pkt.data.end(), pt.begin(), pt.end());
                        }
                        ++stats_.packets_received;
                        ++stats_.fragments_reassembled;
                        stats_.bytes_received += pkt.data.size();
                        out_packets.push_back(std::move(pkt));
                        frag_reassembly_.erase(fragKey);
                    }
                }
            }
        }

        // Prune stale incomplete fragment assemblies (> 10s old)
        for (auto it = frag_reassembly_.begin(); it != frag_reassembly_.end();) {
            if (now_ms > it->second.created_ms + 10000 || frag_reassembly_.size() > 64) {
                it = frag_reassembly_.erase(it);
            } else {
                ++it;
            }
        }

        if (last_keepalive_sent_ms_ == 0 || (now_ms >= last_keepalive_sent_ms_ + cfg_.keepalive_interval_ms)) {
            for (const auto& kv : peers_) {
                if (kv.second.connected || (role_ == TransportRole::Client && kv.first == kHostPeerId)) {
                    SendControlFrame(kv.second.addr, kFrameKeepAlive);
                }
            }
            last_keepalive_sent_ms_ = now_ms;
        }

        if (cfg_.peer_timeout_ms > 0) {
            for (auto& kv : peers_) {
                if (!kv.second.connected || kv.second.last_recv_ms == 0) continue;
                if (now_ms > kv.second.last_recv_ms + cfg_.peer_timeout_ms) {
                    kv.second.connected = false;
                    ++stats_.peer_timeouts;
                    out_disconnected_peers.push_back(kv.first);
                }
            }
        }
        last_poll_ms_ = now_ms;
    }

    std::string ConnectInfo() const override { return connect_info_; }
    uint16_t LocalPort() const override { return local_port_; }
    uint64_t LocalIdentity() const override { return cfg_.node_token; }
    uint64_t LobbyId() const override { return 0; }

    std::vector<uint32_t> ConnectedPeers() const override {
        std::vector<uint32_t> res;
        for (const auto& kv : peers_) {
            if (kv.second.connected) res.push_back(kv.first);
        }
        return res;
    }

    TransportStats Stats() const override { return stats_; }

private:
    struct PeerEntry {
        uint32_t peer_id = kInvalidPeerId;
        sockaddr_in addr{};
        uint64_t node_token = 0;
        uint64_t last_recv_ms = 0;
        bool connected = false;
    };

    bool EnsureWsa(std::string& out_err) {
        if (wsa_initialized_) return true;
        WSADATA wsa{};
        if (::WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
            out_err = "WSAStartup failed";
            return false;
        }
        wsa_initialized_ = true;
        return true;
    }

    bool SendRaw(const sockaddr_in& addr, const uint8_t* data, size_t size) {
        if (sock_ == INVALID_SOCKET) return false;
        const int sent = ::sendto(sock_, reinterpret_cast<const char*>(data), static_cast<int>(size), 0,
                                  reinterpret_cast<const sockaddr*>(&addr), sizeof(addr));
        if (sent == SOCKET_ERROR) {
            ++stats_.send_errors;
            return false;
        }
        if (size >= 11 && data[1] == kFramePayload) {
            ++stats_.packets_sent;
            stats_.bytes_sent += (size - 11);
        }
        return true;
    }

    void SendControlFrame(const sockaddr_in& addr, uint8_t frameType) {
        uint8_t frame[11]{};
        frame[0] = kUdpFrameMagic;
        frame[1] = frameType;
        frame[2] = kChannelControlAndStory;
        PutU64LE(&frame[3], cfg_.node_token);
        if (SendRaw(addr, frame, sizeof(frame)) && frameType == kFrameKeepAlive) {
            ++stats_.keepalives_sent;
        }
    }

    uint32_t FindExistingPeer(const sockaddr_in& fromAddr, uint64_t senderToken) const {
        if (role_ == TransportRole::Client) {
            return peers_.count(kHostPeerId) ? kHostPeerId : kInvalidPeerId;
        }
        if (senderToken != 0) {
            for (const auto& kv : peers_) {
                if (kv.second.node_token == senderToken) return kv.first;
            }
        }
        for (const auto& kv : peers_) {
            if (SameSockAddr(kv.second.addr, fromAddr)) return kv.first;
        }
        return kInvalidPeerId;
    }

    uint32_t ResolveOrAssignPeer(const sockaddr_in& fromAddr, uint64_t senderToken, uint64_t now_ms) {
        if (role_ == TransportRole::Client) {
            auto it = peers_.find(kHostPeerId);
            if (it == peers_.end()) return kInvalidPeerId;
            it->second.last_recv_ms = now_ms;
            it->second.connected = true;
            if (senderToken != 0) it->second.node_token = senderToken;
            return kHostPeerId;
        }

        // Host: match by node_token first (so a client whose socket rebound on hot-reload keeps its peer slot!)
        if (senderToken != 0) {
            for (auto& kv : peers_) {
                if (kv.second.node_token == senderToken) {
                    kv.second.addr = fromAddr;
                    kv.second.last_recv_ms = now_ms;
                    kv.second.connected = true;
                    return kv.first;
                }
            }
        }

        // Next match by exact sockaddr_in
        for (auto& kv : peers_) {
            if (SameSockAddr(kv.second.addr, fromAddr)) {
                if (senderToken != 0) kv.second.node_token = senderToken;
                kv.second.last_recv_ms = now_ms;
                kv.second.connected = true;
                return kv.first;
            }
        }

        // Allocate or immediately reuse the lowest free/disconnected slot in 1..3 (matching 4-player SyncNode!)
        uint32_t chosenSlot = kInvalidPeerId;
        for (uint32_t s = 1; s <= 3; ++s) {
            auto it = peers_.find(s);
            if (it == peers_.end() || !it->second.connected) {
                chosenSlot = s;
                break;
            }
        }
        // Fallback when all 3 slots appear occupied (e.g. lost UDP goodbye during rapid mid-game rejoin):
        // prefer evicting a stale slot from the same IP (>1s idle), else the oldest idle slot (>3s idle).
        if (chosenSlot == kInvalidPeerId) {
            uint64_t oldestSameIpMs = UINT64_MAX;
            uint32_t sameIpSlot = kInvalidPeerId;
            uint64_t oldestAnyMs = UINT64_MAX;
            uint32_t anySlot = kInvalidPeerId;
            for (uint32_t s = 1; s <= 3; ++s) {
                auto it = peers_.find(s);
                if (it == peers_.end()) continue;
                const uint64_t lr = it->second.last_recv_ms;
                if (it->second.addr.sin_addr.s_addr == fromAddr.sin_addr.s_addr &&
                    now_ms > lr + 1000 && lr < oldestSameIpMs) {
                    oldestSameIpMs = lr;
                    sameIpSlot = s;
                }
                if (now_ms > lr + 3000 && lr < oldestAnyMs) {
                    oldestAnyMs = lr;
                    anySlot = s;
                }
            }
            chosenSlot = (sameIpSlot != kInvalidPeerId) ? sameIpSlot : anySlot;
        }
        if (chosenSlot == kInvalidPeerId) return kInvalidPeerId;

        PeerEntry pe{};
        pe.peer_id = chosenSlot;
        pe.addr = fromAddr;
        pe.node_token = senderToken;
        pe.last_recv_ms = now_ms;
        pe.connected = true;
        peers_[chosenSlot] = pe;
        return chosenSlot;
    }

    struct FragEntry {
        uint8_t channel = 0;
        uint16_t part_count = 0;
        uint16_t received_count = 0;
        uint64_t created_ms = 0;
        std::vector<std::vector<uint8_t>> parts;
        std::vector<uint8_t> got;
    };

    TransportConfig cfg_;
    bool wsa_initialized_ = false;
    SOCKET sock_ = INVALID_SOCKET;
    TransportRole role_ = TransportRole::None;
    uint16_t local_port_ = 0;
    std::string connect_info_;
    uint64_t last_keepalive_sent_ms_ = 0;
    uint64_t last_poll_ms_ = 0;
    uint32_t next_frag_msg_id_ = 0;
    std::map<uint32_t, PeerEntry> peers_;
    std::map<uint64_t, FragEntry> frag_reassembly_;
    TransportStats stats_{};
};

}  // namespace

const char* ToString(TransportKind k) {
    switch (k) {
        case TransportKind::None: return "none";
        case TransportKind::DirectUdp: return "udp";
        case TransportKind::SteamSpacewar: return "steam";
    }
    return "unknown";
}

const char* ToString(TransportRole r) {
    switch (r) {
        case TransportRole::None: return "none";
        case TransportRole::Host: return "host";
        case TransportRole::Client: return "client";
    }
    return "unknown";
}

std::unique_ptr<ITransport> CreateDirectUdpTransport(const TransportConfig& cfg) {
    return std::make_unique<DirectUdpTransport>(cfg);
}

int ActiveTransportSocketCount() {
    return g_active_transport_sockets.load(std::memory_order_relaxed);
}

}  // namespace aw2::net
