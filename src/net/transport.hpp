#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace aw2::net {

enum class TransportKind : uint8_t {
    None = 0,
    DirectUdp = 1,
    SteamSpacewar = 2,
};

enum class TransportRole : uint8_t {
    None = 0,
    Host = 1,
    Client = 2,
};

enum class SendMode : uint8_t {
    Unreliable = 0,
    Reliable = 1,
};

enum NetChannel : uint8_t {
    kChannelControlAndStory = 0,
    kChannelUnreliableState = 1,
};

constexpr uint32_t kHostPeerId = 0;
constexpr uint32_t kInvalidPeerId = 0xFFFFFFFFu;
constexpr uint16_t kDefaultUdpPort = 27970;

const char* ToString(TransportKind k);
const char* ToString(TransportRole r);

struct IncomingPacket {
    uint32_t from_peer = kInvalidPeerId;
    uint8_t channel = kChannelControlAndStory;
    std::vector<uint8_t> data;
};

struct TransportStats {
    uint64_t packets_sent = 0;
    uint64_t packets_received = 0;
    uint64_t bytes_sent = 0;
    uint64_t bytes_received = 0;
    uint64_t send_errors = 0;
    uint64_t keepalives_sent = 0;
    uint64_t keepalives_received = 0;
    uint64_t peer_timeouts = 0;
    uint64_t session_requests_accepted = 0;
    uint64_t fragments_reassembled = 0;
};

struct TransportConfig {
    uint32_t keepalive_interval_ms = 500;
    uint32_t peer_timeout_ms = 15000;
    uint64_t node_token = 0;          // stable across hot-reload so host recognizes re-bound socket
    uint32_t local_slot_hint = 0;     // 0 for host, 1..7 for client
    std::string steam_dll_path;       // optional explicit path to steam_api64.dll (or mock)
    std::string instance_dir;         // game directory where steam_appid.txt = 480 is ensured
};

class ITransport {
public:
    virtual ~ITransport() = default;

    virtual TransportKind Kind() const = 0;
    virtual TransportRole Role() const = 0;
    virtual bool IsActive() const = 0;

    // Host: for DirectUdp, `port` is the UDP listen port (0 = ephemeral, default 27970).
    // For SteamSpacewar, `port` is ignored and a friends-only AppID 480 lobby is created.
    // Sets `out_connect_info` to "127.0.0.1:<port>" or "steam_lobby:<id>".
    virtual bool StartHost(uint16_t port, std::string& out_connect_info, std::string& out_err) = 0;

    // Client: for DirectUdp, `target` is "ip:port".
    // For SteamSpacewar, `target` is "<lobby_id_decimal_or_hex>" or "steam_lobby:<id>" or "auto" (friend/lobby discovery).
    virtual bool StartClient(const std::string& target, std::string& out_err) = 0;

    virtual void Stop() = 0;

    virtual bool Send(uint32_t to_peer, uint8_t channel, SendMode mode, const uint8_t* data, size_t size) = 0;
    virtual void Broadcast(uint8_t channel, SendMode mode, const uint8_t* data, size_t size) = 0;

    // Drains incoming packets, sends periodic keep-alives, and detects timed-out or cleanly closed peers.
    virtual void Poll(uint64_t now_ms,
                      std::vector<IncomingPacket>& out_packets,
                      std::vector<uint32_t>& out_disconnected_peers) = 0;

    virtual std::string ConnectInfo() const = 0;
    virtual uint16_t LocalPort() const = 0;
    virtual uint64_t LocalIdentity() const = 0;   // node token (UDP) or SteamID64 (Steam)
    virtual uint64_t LobbyId() const = 0;         // 0 for UDP, Steam Lobby CSteamID for Steam
    virtual std::vector<uint32_t> ConnectedPeers() const = 0;
    virtual TransportStats Stats() const = 0;
};

std::unique_ptr<ITransport> CreateDirectUdpTransport(const TransportConfig& cfg);
std::unique_ptr<ITransport> CreateSteamSpacewarTransport(const TransportConfig& cfg);

// Leak probe helper: total live sockets / transport handles across the current DLL instance.
int ActiveTransportSocketCount();

}  // namespace aw2::net
