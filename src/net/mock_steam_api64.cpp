#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <vector>

// Standalone x64 Mock steam_api64.dll implementing the Steamworks flat C API
// per coop-anything/playbook/networking-steam-spacewar.md.
// Enables two local AlanWake2.exe instances (or multi-instance tests) on one PC
// to exercise the full Steam Spacewar AppID 480 lobby + ISteamNetworkingMessages path
// without requiring two physical Steam accounts.

#define STEAM_FLAT_EXPORT extern "C" __declspec(dllexport)

namespace {

using HSteamPipe = int32_t;
using SteamAPICall_t = uint64_t;

constexpr HSteamPipe kMockPipe = 1;
constexpr uint64_t kSteamIdBase = 0x0110000135A40000ULL;
constexpr uint64_t kLobbyIdBase = 0x0186000000000000ULL;

constexpr int32_t kCbLobbyEnter = 504;
constexpr int32_t kCbLobbyChatUpdate = 506;
constexpr int32_t kCbLobbyCreated = 513;
constexpr int32_t kCbAPICallCompleted = 703;
constexpr int32_t kCbSessionRequest = 1251;

constexpr uint8_t kWireMagic = 0x53;  // 'S'
constexpr uint8_t kWireP2PData = 0x01;
constexpr uint8_t kWireLobbyJoinNotify = 0x02;
constexpr uint8_t kWireLobbyLeaveNotify = 0x03;

#pragma pack(push, 8)
struct CallbackMsg_t {
    int32_t hSteamUser;
    int32_t callback;
    uint8_t* param;
    int32_t param_size;
};

struct SteamAPICallCompleted_t {
    uint64_t call;
    int32_t callback;
    uint32_t param_size;
};

struct LobbyCreated_t {
    int32_t result;
    uint64_t lobby;
};

struct LobbyEnter_t {
    uint64_t lobby;
    uint32_t perms;
    bool locked;
    uint32_t response;
};

struct LobbyChatUpdate_t {
    uint64_t lobby;
    uint64_t user_changed;
    uint64_t making_change;
    uint32_t state_change;
};

// Exact 136-byte SteamNetworkingIdentity layout; we store a magic tag + SteamID64.
struct MockNetworkingIdentity {
    uint32_t type_tag;      // 1 = SteamID
    uint32_t size_tag;      // 8
    uint64_t steam_id64;    // at offset 8
    uint8_t padding[120];
};
static_assert(sizeof(MockNetworkingIdentity) == 136, "SteamNetworkingIdentity must be 136 bytes");

// Exact x64 SteamNetworkingMessage_t layout required by playbook/networking-steam-spacewar.md:
// offset 0: void* data (8 bytes)
// offset 8: int32 size (4 bytes)
// offset 12: int32 pad (4 bytes)
// offset 16: SteamNetworkingIdentity peer (136 bytes)
struct MockNetworkingMessage {
    void* data;
    int32_t size;
    int32_t pad_x64;
    MockNetworkingIdentity identity_peer;
    uint8_t trailing_pad[64];
};
static_assert(offsetof(MockNetworkingMessage, data) == 0, "data at offset 0");
static_assert(offsetof(MockNetworkingMessage, size) == 8, "size at offset 8");
static_assert(offsetof(MockNetworkingMessage, identity_peer) == 16, "identity_peer at offset 16");
#pragma pack(pop)

struct QueuedCallback {
    int32_t callback_id = 0;
    std::vector<uint8_t> param;
};

struct CallResultEntry {
    int32_t callback_id = 0;
    std::vector<uint8_t> data;
};

struct HeldPacket {
    uint64_t sender_steam_id = 0;
    int channel = 0;
    std::vector<uint8_t> payload;
};

struct LobbyState {
    uint64_t lobby_id = 0;
    uint64_t owner_steam_id = 0;
    bool joinable = true;
    std::vector<uint64_t> members;
    std::map<std::string, std::string> data;
};

struct MockContext {
    std::mutex mu;
    bool initialized = false;
    bool wsa_ok = false;
    SOCKET sock = INVALID_SOCKET;
    uint16_t local_port = 0;
    uint64_t local_steam_id = 0;
    uint64_t next_call_handle = 100;
    uint16_t next_lobby_seq = 1;

    int dummy_user = 1;
    int dummy_matchmaking = 2;
    int dummy_friends = 3;
    int dummy_net_msgs = 4;
    int dummy_net_utils = 5;

    std::deque<QueuedCallback> callbacks;
    std::vector<uint8_t> active_callback_buf;
    std::map<SteamAPICall_t, CallResultEntry> call_results;

    std::set<uint64_t> accepted_peers;
    std::set<uint64_t> session_request_sent;
    std::map<uint64_t, std::deque<HeldPacket>> held_packets;
    std::map<int, std::deque<HeldPacket>> ready_packets;

    std::map<uint64_t, LobbyState> lobbies;
    std::string last_lobby_data_return;
    std::map<std::string, std::string> rich_presence;
    std::map<int, int32_t> config_values;
};

MockContext g_mock;

std::string GetBusDir() {
    char buf[512]{};
    if (::GetEnvironmentVariableA("AW2_MOCK_STEAM_DIR", buf, sizeof(buf)) > 0) {
        ::CreateDirectoryA(buf, nullptr);
        return buf;
    }
    char tmp[512]{};
    if (::GetTempPathA(sizeof(tmp), tmp) > 0) {
        std::string dir = std::string(tmp) + "aw2_mock_steam_bus";
        ::CreateDirectoryA(dir.c_str(), nullptr);
        return dir;
    }
    ::CreateDirectoryA("mock_steam_bus", nullptr);
    return "mock_steam_bus";
}

std::string LobbyFilePath(uint64_t lobbyId) {
    char name[64]{};
    std::snprintf(name, sizeof(name), "\\lobby_%016llx.dat", static_cast<unsigned long long>(lobbyId));
    return GetBusDir() + name;
}

void SaveLobbyToFile(const LobbyState& ls) {
    const std::string path = LobbyFilePath(ls.lobby_id);
    const std::string tmpPath = path + "." + std::to_string(::GetCurrentProcessId()) + ".tmp";
    FILE* f = std::fopen(tmpPath.c_str(), "wb");
    if (!f) return;
    std::fprintf(f, "owner=%llu\n", static_cast<unsigned long long>(ls.owner_steam_id));
    std::fprintf(f, "joinable=%d\n", ls.joinable ? 1 : 0);
    for (uint64_t m : ls.members) {
        std::fprintf(f, "member=%llu\n", static_cast<unsigned long long>(m));
    }
    for (const auto& kv : ls.data) {
        std::fprintf(f, "kv=%s=%s\n", kv.first.c_str(), kv.second.c_str());
    }
    std::fclose(f);
    ::MoveFileExA(tmpPath.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING);
}

bool LoadLobbyFromFile(uint64_t lobbyId, LobbyState& out) {
    const std::string path = LobbyFilePath(lobbyId);
    FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) return false;
    out = LobbyState{};
    out.lobby_id = lobbyId;
    char line[1024]{};
    while (std::fgets(line, sizeof(line), f)) {
        size_t len = std::strlen(line);
        while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r')) {
            line[--len] = '\0';
        }
        if (std::strncmp(line, "owner=", 6) == 0) {
            out.owner_steam_id = std::strtoull(line + 6, nullptr, 10);
        } else if (std::strncmp(line, "joinable=", 9) == 0) {
            out.joinable = (std::atoi(line + 9) != 0);
        } else if (std::strncmp(line, "member=", 7) == 0) {
            const uint64_t m = std::strtoull(line + 7, nullptr, 10);
            if (m != 0 && std::find(out.members.begin(), out.members.end(), m) == out.members.end()) {
                out.members.push_back(m);
            }
        } else if (std::strncmp(line, "kv=", 3) == 0) {
            const char* eq = std::strchr(line + 3, '=');
            if (eq) {
                std::string k(line + 3, static_cast<size_t>(eq - (line + 3)));
                std::string v(eq + 1);
                out.data[k] = v;
            }
        }
    }
    std::fclose(f);
    return out.owner_steam_id != 0;
}

void PutU64LE(uint8_t* dst, uint64_t v) {
    for (int i = 0; i < 8; ++i) dst[i] = static_cast<uint8_t>((v >> (8 * i)) & 0xFFu);
}

uint64_t GetU64LE(const uint8_t* src) {
    uint64_t v = 0;
    for (int i = 0; i < 8; ++i) v |= static_cast<uint64_t>(src[i]) << (8 * i);
    return v;
}

void PutU32LE(uint8_t* dst, uint32_t v) {
    for (int i = 0; i < 4; ++i) dst[i] = static_cast<uint8_t>((v >> (8 * i)) & 0xFFu);
}

uint32_t GetU32LE(const uint8_t* src) {
    uint32_t v = 0;
    for (int i = 0; i < 4; ++i) v |= static_cast<uint32_t>(src[i]) << (8 * i);
    return v;
}

void EnqueueCallbackLocked(int32_t cbId, const void* data, size_t size) {
    QueuedCallback qc;
    qc.callback_id = cbId;
    const auto* bytes = static_cast<const uint8_t*>(data);
    qc.param.assign(bytes, bytes + size);
    g_mock.callbacks.push_back(std::move(qc));
}

SteamAPICall_t EnqueueCallResultLocked(int32_t innerCbId, const void* data, size_t size) {
    const SteamAPICall_t handle = ++g_mock.next_call_handle;
    CallResultEntry cre;
    cre.callback_id = innerCbId;
    const auto* bytes = static_cast<const uint8_t*>(data);
    cre.data.assign(bytes, bytes + size);
    g_mock.call_results[handle] = std::move(cre);

    SteamAPICallCompleted_t done{};
    done.call = handle;
    done.callback = innerCbId;
    done.param_size = static_cast<uint32_t>(size);
    EnqueueCallbackLocked(kCbAPICallCompleted, &done, sizeof(done));
    return handle;
}

bool SendUdpToSteamIdLocked(uint64_t targetSteamId, const uint8_t* data, size_t size) {
    if (g_mock.sock == INVALID_SOCKET) return false;
    const uint16_t port = static_cast<uint16_t>(targetSteamId & 0xFFFFu);
    if (port == 0) return false;
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(port);
    const int rc = ::sendto(g_mock.sock, reinterpret_cast<const char*>(data), static_cast<int>(size), 0,
                            reinterpret_cast<const sockaddr*>(&addr), sizeof(addr));
    return rc != SOCKET_ERROR;
}

void DrainSocketLocked() {
    if (g_mock.sock == INVALID_SOCKET) return;
    uint8_t buf[65536];
    for (int iter = 0; iter < 256; ++iter) {
        sockaddr_in from{};
        int fromLen = sizeof(from);
        const int n = ::recvfrom(g_mock.sock, reinterpret_cast<char*>(buf), sizeof(buf), 0,
                                 reinterpret_cast<sockaddr*>(&from), &fromLen);
        if (n <= 0) break;
        if (n < 18 || buf[0] != kWireMagic) continue;

        const uint8_t wireKind = buf[1];
        const uint64_t senderId = GetU64LE(&buf[2]);
        const uint64_t auxU64 = GetU64LE(&buf[10]);

        if (wireKind == kWireLobbyJoinNotify) {
            const uint64_t lobbyId = auxU64;
            LobbyState ls;
            if (!LoadLobbyFromFile(lobbyId, ls)) {
                auto it = g_mock.lobbies.find(lobbyId);
                if (it != g_mock.lobbies.end()) ls = it->second;
            }
            if (ls.lobby_id != 0) {
                if (std::find(ls.members.begin(), ls.members.end(), senderId) == ls.members.end()) {
                    ls.members.push_back(senderId);
                }
                g_mock.lobbies[lobbyId] = ls;
                SaveLobbyToFile(ls);

                LobbyChatUpdate_t lcu{};
                lcu.lobby = lobbyId;
                lcu.user_changed = senderId;
                lcu.making_change = senderId;
                lcu.state_change = 0x01;  // entered
                EnqueueCallbackLocked(kCbLobbyChatUpdate, &lcu, sizeof(lcu));
            }
            continue;
        }

        if (wireKind == kWireLobbyLeaveNotify) {
            const uint64_t lobbyId = auxU64;
            LobbyState ls;
            if (LoadLobbyFromFile(lobbyId, ls)) {
                ls.members.erase(std::remove(ls.members.begin(), ls.members.end(), senderId), ls.members.end());
                g_mock.lobbies[lobbyId] = ls;
                SaveLobbyToFile(ls);
            }
            LobbyChatUpdate_t lcu{};
            lcu.lobby = lobbyId;
            lcu.user_changed = senderId;
            lcu.making_change = senderId;
            lcu.state_change = 0x02;  // left
            EnqueueCallbackLocked(kCbLobbyChatUpdate, &lcu, sizeof(lcu));
            continue;
        }

        if (wireKind == kWireP2PData) {
            const int channel = static_cast<int>(auxU64 & 0xFFFFu);
            HeldPacket hp;
            hp.sender_steam_id = senderId;
            hp.channel = channel;
            hp.payload.assign(buf + 18, buf + n);

            // Real Steam holds packets from strangers until AcceptSessionWithUser is called
            if (g_mock.accepted_peers.count(senderId) != 0) {
                g_mock.ready_packets[channel].push_back(std::move(hp));
            } else {
                g_mock.held_packets[senderId].push_back(std::move(hp));
                if (g_mock.session_request_sent.insert(senderId).second) {
                    MockNetworkingIdentity id{};
                    id.type_tag = 1;
                    id.size_tag = 8;
                    id.steam_id64 = senderId;
                    EnqueueCallbackLocked(kCbSessionRequest, &id, sizeof(id));
                }
            }
        }
    }
}

}  // namespace

STEAM_FLAT_EXPORT bool __cdecl SteamAPI_IsSteamRunning() {
    return true;
}

STEAM_FLAT_EXPORT int __cdecl SteamAPI_InitFlat(char* errMsg) {
    std::lock_guard<std::mutex> lock(g_mock.mu);
    if (g_mock.initialized) return 0;

    if (!g_mock.wsa_ok) {
        WSADATA wsa{};
        if (::WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
            if (errMsg) std::snprintf(errMsg, 1024, "Mock Steam WSAStartup failed");
            return 1;
        }
        g_mock.wsa_ok = true;
    }

    g_mock.sock = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (g_mock.sock == INVALID_SOCKET) {
        if (errMsg) std::snprintf(errMsg, 1024, "Mock Steam UDP socket creation failed");
        return 1;
    }

    u_long nb = 1;
    ::ioctlsocket(g_mock.sock, FIONBIO, &nb);
    int bufSize = 4 * 1024 * 1024;
    ::setsockopt(g_mock.sock, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char*>(&bufSize), sizeof(bufSize));
    ::setsockopt(g_mock.sock, SOL_SOCKET, SO_SNDBUF, reinterpret_cast<const char*>(&bufSize), sizeof(bufSize));

    DWORD bytesReturned = 0;
    BOOL newBehavior = FALSE;
    constexpr DWORD kSioUdpConnReset = _WSAIOW(IOC_VENDOR, 12);
    ::WSAIoctl(g_mock.sock, kSioUdpConnReset, &newBehavior, sizeof(newBehavior),
               nullptr, 0, &bytesReturned, nullptr, nullptr);

    sockaddr_in bindAddr{};
    bindAddr.sin_family = AF_INET;
    bindAddr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    bindAddr.sin_port = 0;
    if (::bind(g_mock.sock, reinterpret_cast<const sockaddr*>(&bindAddr), sizeof(bindAddr)) == SOCKET_ERROR) {
        ::closesocket(g_mock.sock);
        g_mock.sock = INVALID_SOCKET;
        if (errMsg) std::snprintf(errMsg, 1024, "Mock Steam UDP bind failed");
        return 1;
    }

    sockaddr_in actual{};
    int actualLen = sizeof(actual);
    ::getsockname(g_mock.sock, reinterpret_cast<sockaddr*>(&actual), &actualLen);
    g_mock.local_port = ntohs(actual.sin_port);
    g_mock.local_steam_id = kSteamIdBase | static_cast<uint64_t>(g_mock.local_port);
    g_mock.initialized = true;
    return 0;
}

STEAM_FLAT_EXPORT void __cdecl SteamAPI_Shutdown() {
    std::lock_guard<std::mutex> lock(g_mock.mu);
    if (g_mock.sock != INVALID_SOCKET) {
        ::closesocket(g_mock.sock);
        g_mock.sock = INVALID_SOCKET;
    }
    g_mock.initialized = false;
    g_mock.callbacks.clear();
    g_mock.call_results.clear();
    g_mock.accepted_peers.clear();
    g_mock.session_request_sent.clear();
    g_mock.held_packets.clear();
    g_mock.ready_packets.clear();
}

STEAM_FLAT_EXPORT HSteamPipe __cdecl SteamAPI_GetHSteamPipe() {
    return kMockPipe;
}

STEAM_FLAT_EXPORT void __cdecl SteamAPI_ManualDispatch_Init() {}

STEAM_FLAT_EXPORT void __cdecl SteamAPI_ManualDispatch_RunFrame(HSteamPipe) {
    std::lock_guard<std::mutex> lock(g_mock.mu);
    DrainSocketLocked();
}

STEAM_FLAT_EXPORT bool __cdecl SteamAPI_ManualDispatch_GetNextCallback(HSteamPipe, CallbackMsg_t* msg) {
    std::lock_guard<std::mutex> lock(g_mock.mu);
    DrainSocketLocked();
    if (g_mock.callbacks.empty() || !msg) return false;
    QueuedCallback front = std::move(g_mock.callbacks.front());
    g_mock.callbacks.pop_front();
    g_mock.active_callback_buf = std::move(front.param);
    msg->hSteamUser = 1;
    msg->callback = front.callback_id;
    msg->param = g_mock.active_callback_buf.empty() ? nullptr : g_mock.active_callback_buf.data();
    msg->param_size = static_cast<int32_t>(g_mock.active_callback_buf.size());
    return true;
}

STEAM_FLAT_EXPORT void __cdecl SteamAPI_ManualDispatch_FreeLastCallback(HSteamPipe) {
    std::lock_guard<std::mutex> lock(g_mock.mu);
    g_mock.active_callback_buf.clear();
}

STEAM_FLAT_EXPORT bool __cdecl SteamAPI_ManualDispatch_GetAPICallResult(
    HSteamPipe, SteamAPICall_t call, void* buf, int bufSize, int expectedCallback, bool* failed) {
    std::lock_guard<std::mutex> lock(g_mock.mu);
    auto it = g_mock.call_results.find(call);
    if (it == g_mock.call_results.end() || it->second.callback_id != expectedCallback) {
        if (failed) *failed = true;
        return false;
    }
    if (bufSize < static_cast<int>(it->second.data.size())) {
        if (failed) *failed = true;
        return false;
    }
    std::memcpy(buf, it->second.data.data(), it->second.data.size());
    if (failed) *failed = false;
    g_mock.call_results.erase(it);
    return true;
}

STEAM_FLAT_EXPORT void* __cdecl SteamAPI_SteamUser_v023() { return &g_mock.dummy_user; }
STEAM_FLAT_EXPORT void* __cdecl SteamAPI_SteamMatchmaking_v009() { return &g_mock.dummy_matchmaking; }
STEAM_FLAT_EXPORT void* __cdecl SteamAPI_SteamFriends_v018() { return &g_mock.dummy_friends; }
STEAM_FLAT_EXPORT void* __cdecl SteamAPI_SteamNetworkingMessages_SteamAPI_v002() { return &g_mock.dummy_net_msgs; }
STEAM_FLAT_EXPORT void* __cdecl SteamAPI_SteamNetworkingUtils_SteamAPI_v004() { return &g_mock.dummy_net_utils; }

STEAM_FLAT_EXPORT uint64_t __cdecl SteamAPI_ISteamUser_GetSteamID(void*) {
    std::lock_guard<std::mutex> lock(g_mock.mu);
    return g_mock.local_steam_id;
}

STEAM_FLAT_EXPORT bool __cdecl SteamAPI_ISteamUser_BLoggedOn(void*) {
    return true;
}

STEAM_FLAT_EXPORT SteamAPICall_t __cdecl SteamAPI_ISteamMatchmaking_CreateLobby(void*, int /*lobbyType*/, int /*maxMembers*/) {
    std::lock_guard<std::mutex> lock(g_mock.mu);
    const uint16_t seq = g_mock.next_lobby_seq++;
    const uint64_t lobbyId = kLobbyIdBase | (static_cast<uint64_t>(g_mock.local_port) << 16) | seq;

    LobbyState ls{};
    ls.lobby_id = lobbyId;
    ls.owner_steam_id = g_mock.local_steam_id;
    ls.joinable = true;
    ls.members.push_back(g_mock.local_steam_id);
    g_mock.lobbies[lobbyId] = ls;
    SaveLobbyToFile(ls);

    LobbyCreated_t lc{};
    lc.result = 1;  // k_EResultOK
    lc.lobby = lobbyId;

    // Real Steam sends LobbyCreated_t twice: once via 703 call result, once via 513 broadcast callback!
    const SteamAPICall_t handle = EnqueueCallResultLocked(kCbLobbyCreated, &lc, sizeof(lc));
    EnqueueCallbackLocked(kCbLobbyCreated, &lc, sizeof(lc));
    return handle;
}

STEAM_FLAT_EXPORT SteamAPICall_t __cdecl SteamAPI_ISteamMatchmaking_JoinLobby(void*, uint64_t steamIDLobby) {
    std::lock_guard<std::mutex> lock(g_mock.mu);
    LobbyState ls{};
    const bool found = LoadLobbyFromFile(steamIDLobby, ls);

    LobbyEnter_t le{};
    le.lobby = steamIDLobby;
    le.perms = 0;
    le.locked = false;
    le.response = (found && ls.joinable) ? 1u : 2u;

    if (found && ls.joinable) {
        if (std::find(ls.members.begin(), ls.members.end(), g_mock.local_steam_id) == ls.members.end()) {
            ls.members.push_back(g_mock.local_steam_id);
        }
        g_mock.lobbies[steamIDLobby] = ls;
        SaveLobbyToFile(ls);

        // Notify lobby owner over UDP so its in-memory member list and LobbyChatUpdate callback fire
        uint8_t pkt[18]{};
        pkt[0] = kWireMagic;
        pkt[1] = kWireLobbyJoinNotify;
        PutU64LE(&pkt[2], g_mock.local_steam_id);
        PutU64LE(&pkt[10], steamIDLobby);
        SendUdpToSteamIdLocked(ls.owner_steam_id, pkt, sizeof(pkt));
    }

    return EnqueueCallResultLocked(kCbLobbyEnter, &le, sizeof(le));
}

STEAM_FLAT_EXPORT void __cdecl SteamAPI_ISteamMatchmaking_LeaveLobby(void*, uint64_t steamIDLobby) {
    std::lock_guard<std::mutex> lock(g_mock.mu);
    LobbyState ls{};
    if (LoadLobbyFromFile(steamIDLobby, ls)) {
        ls.members.erase(std::remove(ls.members.begin(), ls.members.end(), g_mock.local_steam_id), ls.members.end());
        SaveLobbyToFile(ls);
        if (ls.owner_steam_id != 0 && ls.owner_steam_id != g_mock.local_steam_id) {
            uint8_t pkt[18]{};
            pkt[0] = kWireMagic;
            pkt[1] = kWireLobbyLeaveNotify;
            PutU64LE(&pkt[2], g_mock.local_steam_id);
            PutU64LE(&pkt[10], steamIDLobby);
            SendUdpToSteamIdLocked(ls.owner_steam_id, pkt, sizeof(pkt));
        }
    }
    g_mock.lobbies.erase(steamIDLobby);
}

STEAM_FLAT_EXPORT bool __cdecl SteamAPI_ISteamMatchmaking_SetLobbyData(void*, uint64_t steamIDLobby, const char* key, const char* val) {
    std::lock_guard<std::mutex> lock(g_mock.mu);
    if (!key || !val) return false;
    LobbyState ls{};
    if (!LoadLobbyFromFile(steamIDLobby, ls)) {
        auto it = g_mock.lobbies.find(steamIDLobby);
        if (it == g_mock.lobbies.end()) return false;
        ls = it->second;
    }
    ls.data[key] = val;
    g_mock.lobbies[steamIDLobby] = ls;
    SaveLobbyToFile(ls);
    return true;
}

STEAM_FLAT_EXPORT const char* __cdecl SteamAPI_ISteamMatchmaking_GetLobbyData(void*, uint64_t steamIDLobby, const char* key) {
    std::lock_guard<std::mutex> lock(g_mock.mu);
    if (!key) return "";
    LobbyState ls{};
    if (LoadLobbyFromFile(steamIDLobby, ls)) {
        g_mock.lobbies[steamIDLobby] = ls;
    } else {
        auto it = g_mock.lobbies.find(steamIDLobby);
        if (it == g_mock.lobbies.end()) return "";
        ls = it->second;
    }
    auto kv = ls.data.find(key);
    if (kv == ls.data.end()) return "";
    g_mock.last_lobby_data_return = kv->second;
    return g_mock.last_lobby_data_return.c_str();
}

STEAM_FLAT_EXPORT bool __cdecl SteamAPI_ISteamMatchmaking_SetLobbyJoinable(void*, uint64_t steamIDLobby, bool joinable) {
    std::lock_guard<std::mutex> lock(g_mock.mu);
    LobbyState ls{};
    if (!LoadLobbyFromFile(steamIDLobby, ls)) {
        auto it = g_mock.lobbies.find(steamIDLobby);
        if (it == g_mock.lobbies.end()) return false;
        ls = it->second;
    }
    ls.joinable = joinable;
    g_mock.lobbies[steamIDLobby] = ls;
    SaveLobbyToFile(ls);
    return true;
}

STEAM_FLAT_EXPORT uint64_t __cdecl SteamAPI_ISteamMatchmaking_GetLobbyOwner(void*, uint64_t steamIDLobby) {
    std::lock_guard<std::mutex> lock(g_mock.mu);
    LobbyState ls{};
    if (LoadLobbyFromFile(steamIDLobby, ls)) {
        g_mock.lobbies[steamIDLobby] = ls;
        return ls.owner_steam_id;
    }
    auto it = g_mock.lobbies.find(steamIDLobby);
    if (it != g_mock.lobbies.end()) return it->second.owner_steam_id;
    const uint16_t ownerPort = static_cast<uint16_t>((steamIDLobby >> 16) & 0xFFFFu);
    return ownerPort ? (kSteamIdBase | ownerPort) : 0;
}

STEAM_FLAT_EXPORT int __cdecl SteamAPI_ISteamMatchmaking_GetNumLobbyMembers(void*, uint64_t steamIDLobby) {
    std::lock_guard<std::mutex> lock(g_mock.mu);
    LobbyState ls{};
    if (LoadLobbyFromFile(steamIDLobby, ls)) {
        g_mock.lobbies[steamIDLobby] = ls;
        return static_cast<int>(ls.members.size());
    }
    auto it = g_mock.lobbies.find(steamIDLobby);
    return it == g_mock.lobbies.end() ? 0 : static_cast<int>(it->second.members.size());
}

STEAM_FLAT_EXPORT uint64_t __cdecl SteamAPI_ISteamMatchmaking_GetLobbyMemberByIndex(void*, uint64_t steamIDLobby, int memberIndex) {
    std::lock_guard<std::mutex> lock(g_mock.mu);
    LobbyState ls{};
    if (LoadLobbyFromFile(steamIDLobby, ls)) {
        g_mock.lobbies[steamIDLobby] = ls;
    } else {
        auto it = g_mock.lobbies.find(steamIDLobby);
        if (it == g_mock.lobbies.end()) return 0;
        ls = it->second;
    }
    if (memberIndex < 0 || static_cast<size_t>(memberIndex) >= ls.members.size()) return 0;
    return ls.members[static_cast<size_t>(memberIndex)];
}

STEAM_FLAT_EXPORT bool __cdecl SteamAPI_ISteamFriends_SetRichPresence(void*, const char* key, const char* val) {
    std::lock_guard<std::mutex> lock(g_mock.mu);
    if (!key) return false;
    g_mock.rich_presence[key] = val ? val : "";
    return true;
}

STEAM_FLAT_EXPORT void __cdecl SteamAPI_ISteamFriends_ClearRichPresence(void*) {
    std::lock_guard<std::mutex> lock(g_mock.mu);
    g_mock.rich_presence.clear();
}

STEAM_FLAT_EXPORT void __cdecl SteamAPI_ISteamFriends_ActivateGameOverlayInviteDialog(void*, uint64_t) {}

STEAM_FLAT_EXPORT void __cdecl SteamAPI_SteamNetworkingIdentity_Clear(void* self) {
    if (self) std::memset(self, 0, sizeof(MockNetworkingIdentity));
}

STEAM_FLAT_EXPORT void __cdecl SteamAPI_SteamNetworkingIdentity_SetSteamID64(void* self, uint64_t steamID) {
    if (!self) return;
    auto* id = static_cast<MockNetworkingIdentity*>(self);
    std::memset(id, 0, sizeof(MockNetworkingIdentity));
    id->type_tag = 1;
    id->size_tag = 8;
    id->steam_id64 = steamID;
}

STEAM_FLAT_EXPORT uint64_t __cdecl SteamAPI_SteamNetworkingIdentity_GetSteamID64(const void* self) {
    if (!self) return 0;
    const auto* id = static_cast<const MockNetworkingIdentity*>(self);
    if (id->type_tag != 1) return 0;
    return id->steam_id64;
}

STEAM_FLAT_EXPORT int __cdecl SteamAPI_ISteamNetworkingMessages_SendMessageToUser(
    void*, const void* identityRemote, const void* pubData, uint32_t cubData, int /*nSendFlags*/, int nRemoteChannel) {
    std::lock_guard<std::mutex> lock(g_mock.mu);
    const uint64_t remoteId = SteamAPI_SteamNetworkingIdentity_GetSteamID64(identityRemote);
    if (remoteId == 0 || (!pubData && cubData > 0)) return 2;  // k_EResultFail

    // Sending to a peer implicitly accepts incoming traffic from that peer
    g_mock.accepted_peers.insert(remoteId);
    auto heldIt = g_mock.held_packets.find(remoteId);
    if (heldIt != g_mock.held_packets.end()) {
        for (auto& hp : heldIt->second) {
            g_mock.ready_packets[hp.channel].push_back(std::move(hp));
        }
        g_mock.held_packets.erase(heldIt);
    }

    std::vector<uint8_t> pkt(18 + cubData);
    pkt[0] = kWireMagic;
    pkt[1] = kWireP2PData;
    PutU64LE(&pkt[2], g_mock.local_steam_id);
    PutU64LE(&pkt[10], static_cast<uint64_t>(nRemoteChannel & 0xFFFF));
    if (cubData > 0) {
        std::memcpy(&pkt[18], pubData, cubData);
    }
    return SendUdpToSteamIdLocked(remoteId, pkt.data(), pkt.size()) ? 1 : 2;  // 1 == k_EResultOK
}

STEAM_FLAT_EXPORT int __cdecl SteamAPI_ISteamNetworkingMessages_ReceiveMessagesOnChannel(
    void*, int nLocalChannel, void** ppOutMessages, int nMaxMessages) {
    std::lock_guard<std::mutex> lock(g_mock.mu);
    DrainSocketLocked();
    if (!ppOutMessages || nMaxMessages <= 0) return 0;

    auto it = g_mock.ready_packets.find(nLocalChannel);
    if (it == g_mock.ready_packets.end() || it->second.empty()) return 0;

    int count = 0;
    while (count < nMaxMessages && !it->second.empty()) {
        HeldPacket hp = std::move(it->second.front());
        it->second.pop_front();

        auto* msg = new MockNetworkingMessage{};
        msg->size = static_cast<int32_t>(hp.payload.size());
        if (!hp.payload.empty()) {
            auto* raw = new uint8_t[hp.payload.size()];
            std::memcpy(raw, hp.payload.data(), hp.payload.size());
            msg->data = raw;
        } else {
            msg->data = new uint8_t[1]{0};
        }
        SteamAPI_SteamNetworkingIdentity_SetSteamID64(&msg->identity_peer, hp.sender_steam_id);
        ppOutMessages[count++] = msg;
    }
    return count;
}

STEAM_FLAT_EXPORT bool __cdecl SteamAPI_ISteamNetworkingMessages_AcceptSessionWithUser(void*, const void* identityRemote) {
    std::lock_guard<std::mutex> lock(g_mock.mu);
    const uint64_t remoteId = SteamAPI_SteamNetworkingIdentity_GetSteamID64(identityRemote);
    if (remoteId == 0) return false;
    g_mock.accepted_peers.insert(remoteId);
    auto heldIt = g_mock.held_packets.find(remoteId);
    if (heldIt != g_mock.held_packets.end()) {
        for (auto& hp : heldIt->second) {
            g_mock.ready_packets[hp.channel].push_back(std::move(hp));
        }
        g_mock.held_packets.erase(heldIt);
    }
    return true;
}

STEAM_FLAT_EXPORT bool __cdecl SteamAPI_ISteamNetworkingMessages_CloseSessionWithUser(void*, const void* identityRemote) {
    std::lock_guard<std::mutex> lock(g_mock.mu);
    const uint64_t remoteId = SteamAPI_SteamNetworkingIdentity_GetSteamID64(identityRemote);
    if (remoteId == 0) return false;
    g_mock.accepted_peers.erase(remoteId);
    g_mock.session_request_sent.erase(remoteId);
    g_mock.held_packets.erase(remoteId);
    return true;
}

STEAM_FLAT_EXPORT void __cdecl SteamAPI_SteamNetworkingMessage_t_Release(void* self) {
    if (!self) return;
    auto* msg = static_cast<MockNetworkingMessage*>(self);
    delete[] static_cast<uint8_t*>(msg->data);
    msg->data = nullptr;
    delete msg;
}

STEAM_FLAT_EXPORT bool __cdecl SteamAPI_ISteamNetworkingUtils_SetGlobalConfigValueInt32(void*, int eValue, int32_t val) {
    std::lock_guard<std::mutex> lock(g_mock.mu);
    g_mock.config_values[eValue] = val;
    return true;
}
