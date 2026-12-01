#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include "net/transport.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <vector>

namespace aw2::net {

namespace {

// ---- Steamworks Flat C API types & constants (Windows x64, #pragma pack(push, 8)) ----
// Matches coop-anything/playbook/networking-steam-spacewar.md (zero SDK headers required).
using HSteamPipe = int32_t;
using SteamAPICall_t = uint64_t;

constexpr int32_t kCallbackGameLobbyJoinRequested = 333;
constexpr int32_t kCallbackGameRichPresenceJoinRequested = 337;
constexpr int32_t kCallbackLobbyEnter = 504;
constexpr int32_t kCallbackLobbyChatUpdate = 506;
constexpr int32_t kCallbackLobbyCreated = 513;
constexpr int32_t kCallbackSteamAPICallCompleted = 703;
constexpr int32_t kCallbackSessionRequest = 1251;
constexpr int32_t kCallbackSessionFailed = 1252;

constexpr int kSteamSendUnreliable = 0;
constexpr int kSteamSendNoNagle = 1;
constexpr int kSteamSendReliable = 8;
constexpr int kSteamSendAutoRestartBrokenSession = 32;

constexpr int kSteamChannelGame = 0;
constexpr int kSteamChannelControl = 1;

constexpr uint8_t kFragWhole = 0x00;
constexpr uint8_t kFragPart = 0x01;
constexpr uint8_t kFragLast = 0x02;
constexpr size_t kMaxSteamChunkPayload = 60000;

constexpr uint8_t kCtrlKeepAlive = 0xA1;
constexpr uint8_t kCtrlGoodbye = 0xA2;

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
    uint32_t response;  // 1 == k_EChatRoomEnterResponseSuccess
};

struct LobbyChatUpdate_t {
    uint64_t lobby;
    uint64_t user_changed;
    uint64_t making_change;
    uint32_t state_change;  // left 0x2, disconnected 0x4, kicked 0x8, banned 0x10
};

struct SteamNetworkingIdentityOpaque {
    uint8_t bytes[160];  // real size is 136 bytes; 160 gives safety margin
};
#pragma pack(pop)

struct FlatSteamApi {
    HMODULE dll = nullptr;

    bool (__cdecl* IsSteamRunning)() = nullptr;
    int (__cdecl* InitFlat)(char* errMsg) = nullptr;
    void (__cdecl* Shutdown)() = nullptr;
    HSteamPipe (__cdecl* GetHSteamPipe)() = nullptr;

    void (__cdecl* ManualDispatch_Init)() = nullptr;
    void (__cdecl* ManualDispatch_RunFrame)(HSteamPipe pipe) = nullptr;
    bool (__cdecl* ManualDispatch_GetNextCallback)(HSteamPipe pipe, CallbackMsg_t* msg) = nullptr;
    void (__cdecl* ManualDispatch_FreeLastCallback)(HSteamPipe pipe) = nullptr;
    bool (__cdecl* ManualDispatch_GetAPICallResult)(HSteamPipe pipe, SteamAPICall_t call,
                                                    void* buf, int bufSize, int expectedCallback, bool* failed) = nullptr;

    void* (__cdecl* SteamUser_v023)() = nullptr;
    void* (__cdecl* SteamMatchmaking_v009)() = nullptr;
    void* (__cdecl* SteamFriends_v018)() = nullptr;
    void* (__cdecl* SteamNetworkingMessages_v002)() = nullptr;
    void* (__cdecl* SteamNetworkingUtils_v004)() = nullptr;

    uint64_t (__cdecl* ISteamUser_GetSteamID)(void* self) = nullptr;
    bool (__cdecl* ISteamUser_BLoggedOn)(void* self) = nullptr;

    SteamAPICall_t (__cdecl* ISteamMatchmaking_CreateLobby)(void* self, int lobbyType, int maxMembers) = nullptr;
    SteamAPICall_t (__cdecl* ISteamMatchmaking_JoinLobby)(void* self, uint64_t steamIDLobby) = nullptr;
    void (__cdecl* ISteamMatchmaking_LeaveLobby)(void* self, uint64_t steamIDLobby) = nullptr;
    bool (__cdecl* ISteamMatchmaking_SetLobbyData)(void* self, uint64_t steamIDLobby, const char* key, const char* val) = nullptr;
    const char* (__cdecl* ISteamMatchmaking_GetLobbyData)(void* self, uint64_t steamIDLobby, const char* key) = nullptr;
    bool (__cdecl* ISteamMatchmaking_SetLobbyJoinable)(void* self, uint64_t steamIDLobby, bool joinable) = nullptr;
    uint64_t (__cdecl* ISteamMatchmaking_GetLobbyOwner)(void* self, uint64_t steamIDLobby) = nullptr;
    int (__cdecl* ISteamMatchmaking_GetNumLobbyMembers)(void* self, uint64_t steamIDLobby) = nullptr;
    uint64_t (__cdecl* ISteamMatchmaking_GetLobbyMemberByIndex)(void* self, uint64_t steamIDLobby, int memberIndex) = nullptr;

    bool (__cdecl* ISteamFriends_SetRichPresence)(void* self, const char* key, const char* val) = nullptr;
    void (__cdecl* ISteamFriends_ClearRichPresence)(void* self) = nullptr;

    void (__cdecl* Identity_Clear)(void* self) = nullptr;
    void (__cdecl* Identity_SetSteamID64)(void* self, uint64_t steamID) = nullptr;
    uint64_t (__cdecl* Identity_GetSteamID64)(const void* self) = nullptr;

    int (__cdecl* ISteamNetworkingMessages_SendMessageToUser)(void* self, const void* identityRemote,
                                                              const void* pubData, uint32_t cubData,
                                                              int nSendFlags, int nRemoteChannel) = nullptr;
    int (__cdecl* ISteamNetworkingMessages_ReceiveMessagesOnChannel)(void* self, int nLocalChannel,
                                                                     void** ppOutMessages, int nMaxMessages) = nullptr;
    bool (__cdecl* ISteamNetworkingMessages_AcceptSessionWithUser)(void* self, const void* identityRemote) = nullptr;
    bool (__cdecl* ISteamNetworkingMessages_CloseSessionWithUser)(void* self, const void* identityRemote) = nullptr;

    void (__cdecl* Message_Release)(void* self) = nullptr;
    bool (__cdecl* ISteamNetworkingUtils_SetGlobalConfigValueInt32)(void* self, int eValue, int32_t val) = nullptr;
    void (__cdecl* ISteamNetworkingUtils_InitRelayNetworkAccess)(void* self) = nullptr;
};

std::string GetExeDirA() {
    char buf[MAX_PATH]{};
    DWORD n = ::GetModuleFileNameA(nullptr, buf, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return {};
    std::string p(buf, n);
    size_t sep = p.find_last_of("\\/");
    return (sep != std::string::npos) ? p.substr(0, sep) : std::string{};
}

template <typename Fn>
bool LoadSym(HMODULE dll, const char* name, Fn& out, std::string& err, bool required = true) {
    out = reinterpret_cast<Fn>(::GetProcAddress(dll, name));
    if (!out && required) {
        err = std::string("missing Steam flat API export: ") + name;
        return false;
    }
    return true;
}

bool LoadFlatSteamApi(const std::string& explicitPath, const std::string& instanceDir, FlatSteamApi& api, std::string& err) {
    std::vector<std::string> candidates;
    if (!explicitPath.empty()) {
        candidates.push_back(explicitPath);
    }
    char envBuf[512]{};
    if (::GetEnvironmentVariableA("AW2_STEAM_DLL_PATH", envBuf, sizeof(envBuf)) > 0) {
        candidates.push_back(envBuf);
    }
    if (!instanceDir.empty()) {
        candidates.push_back(instanceDir + "\\steam_api64.dll");
    }
    const std::string exeDir = GetExeDirA();
    if (!exeDir.empty()) {
        candidates.push_back(exeDir + "\\steam_api64.dll");
    }
    candidates.push_back("steam_api64.dll");

    for (const auto& c : candidates) {
        api.dll = ::LoadLibraryA(c.c_str());
        if (api.dll) break;
    }
    if (!api.dll) {
        err = "could not load steam_api64.dll (checked AW2_STEAM_DLL_PATH, instance_dir, and PATH)";
        return false;
    }

    if (!LoadSym(api.dll, "SteamAPI_IsSteamRunning", api.IsSteamRunning, err)) return false;
    if (!LoadSym(api.dll, "SteamAPI_InitFlat", api.InitFlat, err)) return false;
    LoadSym(api.dll, "SteamAPI_Shutdown", api.Shutdown, err, false);
    if (!LoadSym(api.dll, "SteamAPI_GetHSteamPipe", api.GetHSteamPipe, err)) return false;
    if (!LoadSym(api.dll, "SteamAPI_ManualDispatch_Init", api.ManualDispatch_Init, err)) return false;
    if (!LoadSym(api.dll, "SteamAPI_ManualDispatch_RunFrame", api.ManualDispatch_RunFrame, err)) return false;
    if (!LoadSym(api.dll, "SteamAPI_ManualDispatch_GetNextCallback", api.ManualDispatch_GetNextCallback, err)) return false;
    if (!LoadSym(api.dll, "SteamAPI_ManualDispatch_FreeLastCallback", api.ManualDispatch_FreeLastCallback, err)) return false;
    if (!LoadSym(api.dll, "SteamAPI_ManualDispatch_GetAPICallResult", api.ManualDispatch_GetAPICallResult, err)) return false;

    if (!LoadSym(api.dll, "SteamAPI_SteamUser_v023", api.SteamUser_v023, err)) return false;
    if (!LoadSym(api.dll, "SteamAPI_SteamMatchmaking_v009", api.SteamMatchmaking_v009, err)) return false;
    if (!LoadSym(api.dll, "SteamAPI_SteamFriends_v018", api.SteamFriends_v018, err)) return false;
    if (!LoadSym(api.dll, "SteamAPI_SteamNetworkingMessages_SteamAPI_v002", api.SteamNetworkingMessages_v002, err)) return false;
    LoadSym(api.dll, "SteamAPI_SteamNetworkingUtils_SteamAPI_v004", api.SteamNetworkingUtils_v004, err, false);

    if (!LoadSym(api.dll, "SteamAPI_ISteamUser_GetSteamID", api.ISteamUser_GetSteamID, err)) return false;
    if (!LoadSym(api.dll, "SteamAPI_ISteamUser_BLoggedOn", api.ISteamUser_BLoggedOn, err)) return false;

    if (!LoadSym(api.dll, "SteamAPI_ISteamMatchmaking_CreateLobby", api.ISteamMatchmaking_CreateLobby, err)) return false;
    if (!LoadSym(api.dll, "SteamAPI_ISteamMatchmaking_JoinLobby", api.ISteamMatchmaking_JoinLobby, err)) return false;
    if (!LoadSym(api.dll, "SteamAPI_ISteamMatchmaking_LeaveLobby", api.ISteamMatchmaking_LeaveLobby, err)) return false;
    if (!LoadSym(api.dll, "SteamAPI_ISteamMatchmaking_SetLobbyData", api.ISteamMatchmaking_SetLobbyData, err)) return false;
    if (!LoadSym(api.dll, "SteamAPI_ISteamMatchmaking_GetLobbyData", api.ISteamMatchmaking_GetLobbyData, err)) return false;
    if (!LoadSym(api.dll, "SteamAPI_ISteamMatchmaking_SetLobbyJoinable", api.ISteamMatchmaking_SetLobbyJoinable, err)) return false;
    if (!LoadSym(api.dll, "SteamAPI_ISteamMatchmaking_GetLobbyOwner", api.ISteamMatchmaking_GetLobbyOwner, err)) return false;
    if (!LoadSym(api.dll, "SteamAPI_ISteamMatchmaking_GetNumLobbyMembers", api.ISteamMatchmaking_GetNumLobbyMembers, err)) return false;
    if (!LoadSym(api.dll, "SteamAPI_ISteamMatchmaking_GetLobbyMemberByIndex", api.ISteamMatchmaking_GetLobbyMemberByIndex, err)) return false;

    LoadSym(api.dll, "SteamAPI_ISteamFriends_SetRichPresence", api.ISteamFriends_SetRichPresence, err, false);
    LoadSym(api.dll, "SteamAPI_ISteamFriends_ClearRichPresence", api.ISteamFriends_ClearRichPresence, err, false);

    LoadSym(api.dll, "SteamAPI_SteamNetworkingIdentity_Clear", api.Identity_Clear, err, false);
    if (!LoadSym(api.dll, "SteamAPI_SteamNetworkingIdentity_SetSteamID64", api.Identity_SetSteamID64, err)) return false;
    if (!LoadSym(api.dll, "SteamAPI_SteamNetworkingIdentity_GetSteamID64", api.Identity_GetSteamID64, err)) return false;

    if (!LoadSym(api.dll, "SteamAPI_ISteamNetworkingMessages_SendMessageToUser", api.ISteamNetworkingMessages_SendMessageToUser, err)) return false;
    if (!LoadSym(api.dll, "SteamAPI_ISteamNetworkingMessages_ReceiveMessagesOnChannel", api.ISteamNetworkingMessages_ReceiveMessagesOnChannel, err)) return false;
    if (!LoadSym(api.dll, "SteamAPI_ISteamNetworkingMessages_AcceptSessionWithUser", api.ISteamNetworkingMessages_AcceptSessionWithUser, err)) return false;
    if (!LoadSym(api.dll, "SteamAPI_ISteamNetworkingMessages_CloseSessionWithUser", api.ISteamNetworkingMessages_CloseSessionWithUser, err)) return false;
    if (!LoadSym(api.dll, "SteamAPI_SteamNetworkingMessage_t_Release", api.Message_Release, err)) return false;
    LoadSym(api.dll, "SteamAPI_ISteamNetworkingUtils_SetGlobalConfigValueInt32", api.ISteamNetworkingUtils_SetGlobalConfigValueInt32, err, false);
    LoadSym(api.dll, "SteamAPI_ISteamNetworkingUtils_InitRelayNetworkAccess", api.ISteamNetworkingUtils_InitRelayNetworkAccess, err, false);

    return true;
}

void WriteAppIdIfMissing(const std::string& path) {
    if (path.empty()) return;
    DWORD attrs = ::GetFileAttributesA(path.c_str());
    if (attrs != INVALID_FILE_ATTRIBUTES) return;
    FILE* f = std::fopen(path.c_str(), "wb");
    if (f) {
        std::fwrite("480\n", 1, 4, f);
        std::fclose(f);
    }
}

void EnsureSteamAppIdFile(const std::string& instanceDir) {
    char cur[32]{};
    if (::GetEnvironmentVariableA("SteamAppId", cur, sizeof(cur)) == 0) {
        ::SetEnvironmentVariableA("SteamAppId", "480");
    }
    if (::GetEnvironmentVariableA("SteamGameId", cur, sizeof(cur)) == 0) {
        ::SetEnvironmentVariableA("SteamGameId", "480");
    }
    const std::string exeDir = GetExeDirA();
    if (!exeDir.empty()) {
        WriteAppIdIfMissing(exeDir + "\\steam_appid.txt");
    }
    if (!instanceDir.empty()) {
        WriteAppIdIfMissing(instanceDir + "\\steam_appid.txt");
    } else {
        WriteAppIdIfMissing("steam_appid.txt");
    }
}

uint64_t ParseLobbyIdTarget(const std::string& target) {
    std::string s = target;
    if (s.rfind("steam_lobby:", 0) == 0) {
        s = s.substr(12);
    } else if (s.rfind("steam://", 0) == 0) {
        s = s.substr(8);
    }
    if (s.empty() || s == "auto") return 0;
    const int base = (s.rfind("0x", 0) == 0 || s.rfind("0X", 0) == 0) ? 16 : 10;
    return std::strtoull(s.c_str(), nullptr, base);
}

struct CachedValveSteam {
    SRWLOCK lock = SRWLOCK_INIT;
    bool active = false;
    FlatSteamApi api{};
    HSteamPipe pipe = 0;
    void* user = nullptr;
    void* matchmaking = nullptr;
    void* friends = nullptr;
    void* net_msgs = nullptr;
    void* net_utils = nullptr;
    uint64_t local_steam_id = 0;
};

CachedValveSteam g_valve_steam{};

class SteamSpacewarTransport final : public ITransport {
public:
    explicit SteamSpacewarTransport(const TransportConfig& cfg) : cfg_(cfg) {}

    ~SteamSpacewarTransport() override {
        Stop();
    }

    TransportKind Kind() const override { return TransportKind::SteamSpacewar; }
    TransportRole Role() const override { return role_; }
    bool IsActive() const override { return initialized_ && role_ != TransportRole::None; }

    bool StartHost(uint16_t /*port*/, std::string& out_connect_info, std::string& out_err) override {
        Stop();
        if (!InitializeSteam(out_err)) return false;

        role_ = TransportRole::Host;
        // k_ELobbyTypePublic = 2 (allows join by exact 64-bit lobby ID even if accounts aren't Steam friends yet;
        // still gated by aw2_coop=1 lobby data + IsAllowedPeer lobby membership checks), maxMembers = 4
        const SteamAPICall_t call = api_.ISteamMatchmaking_CreateLobby(matchmaking_, 2, 4);
        if (call == 0) {
            Stop();
            out_err = "ISteamMatchmaking::CreateLobby returned 0";
            return false;
        }

        // Pump callbacks up to 1500 ms so if the mock or local Steam responds immediately, lobby_id_ is ready right away.
        std::vector<IncomingPacket> dummyPkts;
        std::vector<uint32_t> dummyDisc;
        const uint64_t t0 = ::GetTickCount64();
        while (lobby_id_ == 0 && (::GetTickCount64() - t0) < 1500) {
            Poll(::GetTickCount64(), dummyPkts, dummyDisc);
            if (lobby_id_ != 0) break;
            ::Sleep(5);
        }

        if (lobby_id_ != 0) {
            connect_info_ = "steam_lobby:" + std::to_string(lobby_id_);
        } else {
            connect_info_ = "steam_lobby:pending";
        }
        out_connect_info = connect_info_;
        return true;
    }

    bool StartClient(const std::string& target, std::string& out_err) override {
        Stop();
        const uint64_t targetLobby = ParseLobbyIdTarget(target);
        if (targetLobby == 0) {
            out_err = "SteamSpacewar StartClient requires a valid lobby ID (e.g. steam_lobby:<id>): " + target;
            return false;
        }
        if (!InitializeSteam(out_err)) return false;

        role_ = TransportRole::Client;
        target_lobby_id_ = targetLobby;
        const SteamAPICall_t call = api_.ISteamMatchmaking_JoinLobby(matchmaking_, targetLobby);
        if (call == 0) {
            Stop();
            out_err = "ISteamMatchmaking::JoinLobby returned 0";
            return false;
        }

        std::vector<IncomingPacket> dummyPkts;
        std::vector<uint32_t> dummyDisc;
        const uint64_t t0 = ::GetTickCount64();
        while (lobby_id_ == 0 && (::GetTickCount64() - t0) < 1500) {
            Poll(::GetTickCount64(), dummyPkts, dummyDisc);
            if (lobby_id_ != 0) break;
            ::Sleep(5);
        }

        if (!join_error_.empty()) {
            out_err = join_error_;
            Stop();
            return false;
        }

        connect_info_ = "steam_lobby:" + std::to_string(targetLobby);
        return true;
    }

    void Stop() override {
        if (initialized_) {
            for (const auto& kv : peers_) {
                if (kv.second.connected) {
                    SendControlByte(kv.second.steam_id, kCtrlGoodbye);
                    SteamNetworkingIdentityOpaque id{};
                    if (api_.Identity_Clear) api_.Identity_Clear(&id);
                    api_.Identity_SetSteamID64(&id, kv.second.steam_id);
                    api_.ISteamNetworkingMessages_CloseSessionWithUser(net_msgs_, &id);
                }
            }
            if (lobby_id_ != 0 && matchmaking_ && api_.ISteamMatchmaking_LeaveLobby) {
                api_.ISteamMatchmaking_LeaveLobby(matchmaking_, lobby_id_);
            }
            if (friends_ && api_.ISteamFriends_ClearRichPresence) {
                api_.ISteamFriends_ClearRichPresence(friends_);
            }
        }
        if (api_.dll && !using_cached_valve_steam_) {
            if (api_.Shutdown) api_.Shutdown();
            ::FreeLibrary(api_.dll);
        }
        api_ = FlatSteamApi{};
        using_cached_valve_steam_ = false;
        initialized_ = false;
        role_ = TransportRole::None;
        local_steam_id_ = 0;
        lobby_id_ = 0;
        target_lobby_id_ = 0;
        connect_info_.clear();
        join_error_.clear();
        last_keepalive_sent_ms_ = 0;
        last_proactive_accept_ms_ = 0;
        last_poll_ms_ = 0;
        peers_.clear();
        reassembly_.clear();
    }

    bool Send(uint32_t to_peer, uint8_t channel, SendMode mode, const uint8_t* data, size_t size) override {
        if (!IsActive()) return false;
        auto it = peers_.find(to_peer);
        if (it == peers_.end() || !it->second.connected) return false;

        SteamNetworkingIdentityOpaque remoteId{};
        if (api_.Identity_Clear) api_.Identity_Clear(&remoteId);
        api_.Identity_SetSteamID64(&remoteId, it->second.steam_id);

        const int flags = (mode == SendMode::Reliable)
                              ? (kSteamSendReliable | kSteamSendNoNagle | kSteamSendAutoRestartBrokenSession)
                              : (kSteamSendUnreliable | kSteamSendNoNagle | kSteamSendAutoRestartBrokenSession);

        // Split messages > 60000 bytes with a 2-byte header: [fragFlag, logicChannel]
        if (size <= kMaxSteamChunkPayload) {
            std::vector<uint8_t> frame(2 + size);
            frame[0] = kFragWhole;
            frame[1] = channel;
            if (size > 0 && data) {
                std::memcpy(&frame[2], data, size);
            }
            const int rc = api_.ISteamNetworkingMessages_SendMessageToUser(
                net_msgs_, &remoteId, frame.data(), static_cast<uint32_t>(frame.size()), flags, kSteamChannelGame);
            if (rc != 1) {  // k_EResultOK == 1
                ++stats_.send_errors;
                return false;
            }
            ++stats_.packets_sent;
            stats_.bytes_sent += size;
            return true;
        }

        // Large payload fragmentation (always sent reliable-ordered so parts arrive in sequence)
        const int fragFlags = kSteamSendReliable | kSteamSendNoNagle | kSteamSendAutoRestartBrokenSession;
        size_t offset = 0;
        while (offset < size) {
            const size_t chunk = std::min(kMaxSteamChunkPayload, size - offset);
            const bool isLast = (offset + chunk == size);
            std::vector<uint8_t> frame(2 + chunk);
            frame[0] = isLast ? kFragLast : kFragPart;
            frame[1] = channel;
            std::memcpy(&frame[2], data + offset, chunk);
            const int rc = api_.ISteamNetworkingMessages_SendMessageToUser(
                net_msgs_, &remoteId, frame.data(), static_cast<uint32_t>(frame.size()), fragFlags, kSteamChannelGame);
            if (rc != 1) {
                ++stats_.send_errors;
                return false;
            }
            offset += chunk;
        }
        ++stats_.packets_sent;
        stats_.bytes_sent += size;
        return true;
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

        if (last_poll_ms_ != 0 && now_ms > last_poll_ms_ + 1500) {
            const uint64_t stallMs = now_ms - last_poll_ms_;
            for (auto& kv : peers_) {
                if (kv.second.connected && kv.second.last_recv_ms != 0) {
                    kv.second.last_recv_ms += stallMs;
                }
            }
        }

        for (auto& kv : peers_) {
            if (kv.second.last_recv_ms == 0) kv.second.last_recv_ms = now_ms;
        }

        // 1. Run manual callback dispatch loop
        if (pipe_ != 0) {
            api_.ManualDispatch_RunFrame(pipe_);
            CallbackMsg_t msg{};
            while (api_.ManualDispatch_GetNextCallback(pipe_, &msg)) {
                if (msg.callback == kCallbackSteamAPICallCompleted && msg.param &&
                    msg.param_size >= static_cast<int32_t>(sizeof(SteamAPICallCompleted_t))) {
                    const auto* done = reinterpret_cast<const SteamAPICallCompleted_t*>(msg.param);
                    std::vector<uint8_t> callBuf(done->param_size > 0 ? done->param_size : 64);
                    bool failed = false;
                    if (api_.ManualDispatch_GetAPICallResult(pipe_, done->call, callBuf.data(),
                                                             static_cast<int>(callBuf.size()),
                                                             done->callback, &failed) && !failed) {
                        HandleSteamCallback(done->callback, callBuf.data(), static_cast<int32_t>(done->param_size), now_ms, out_disconnected_peers);
                    }
                } else if (msg.param) {
                    HandleSteamCallback(msg.callback, msg.param, msg.param_size, now_ms, out_disconnected_peers);
                }
                api_.ManualDispatch_FreeLastCallback(pipe_);
            }
        }

        // 2. Proactively accept sessions for current lobby members every 500 ms (Dave the Diver pattern from playbook)
        if (lobby_id_ != 0 && (last_proactive_accept_ms_ == 0 || now_ms >= last_proactive_accept_ms_ + 500)) {
            last_proactive_accept_ms_ = now_ms;
            const int count = api_.ISteamMatchmaking_GetNumLobbyMembers(matchmaking_, lobby_id_);
            for (int i = 0; i < count; ++i) {
                const uint64_t memberId = api_.ISteamMatchmaking_GetLobbyMemberByIndex(matchmaking_, lobby_id_, i);
                if (memberId != 0 && memberId != local_steam_id_) {
                    SteamNetworkingIdentityOpaque id{};
                    if (api_.Identity_Clear) api_.Identity_Clear(&id);
                    api_.Identity_SetSteamID64(&id, memberId);
                    api_.ISteamNetworkingMessages_AcceptSessionWithUser(net_msgs_, &id);
                }
            }
        }

        // 3. Drain control channel (channel 1: keep-alives and goodbye)
        DrainControlChannel(now_ms, out_disconnected_peers);

        // 4. Drain game data channel (channel 0: payload and fragments)
        DrainGameChannel(now_ms, out_packets);

        // 5. Send periodic keepalives on channel 1
        if (last_keepalive_sent_ms_ == 0 || now_ms >= last_keepalive_sent_ms_ + cfg_.keepalive_interval_ms) {
            for (const auto& kv : peers_) {
                if (kv.second.connected) {
                    SendControlByte(kv.second.steam_id, kCtrlKeepAlive);
                }
            }
            last_keepalive_sent_ms_ = now_ms;
        }

        // 6. Check peer idle timeouts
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
    uint16_t LocalPort() const override { return 0; }
    uint64_t LocalIdentity() const override { return local_steam_id_; }
    uint64_t LobbyId() const override { return lobby_id_; }

    std::vector<uint32_t> ConnectedPeers() const override {
        std::vector<uint32_t> res;
        for (const auto& kv : peers_) {
            if (kv.second.connected) res.push_back(kv.first);
        }
        return res;
    }

    TransportStats Stats() const override { return stats_; }

private:
    struct SteamPeer {
        uint32_t peer_id = kInvalidPeerId;
        uint64_t steam_id = 0;
        uint64_t last_recv_ms = 0;
        bool connected = false;
    };

    bool InitializeSteam(std::string& out_err) {
        EnsureSteamAppIdFile(cfg_.instance_dir);

        // Reuse process-lifetime real Valve Steamworks session across disconnects / [F10] rejoins:
        // calling SteamAPI_Shutdown + FreeLibrary + SteamAPI_InitFlat repeatedly in one process crashes
        // Valve's tier0_s64.dll / steamclient64.dll!
        ::AcquireSRWLockExclusive(&g_valve_steam.lock);
        if (g_valve_steam.active && cfg_.steam_dll_path.empty()) {
            api_ = g_valve_steam.api;
            pipe_ = g_valve_steam.pipe;
            user_ = g_valve_steam.user;
            matchmaking_ = g_valve_steam.matchmaking;
            friends_ = g_valve_steam.friends;
            net_msgs_ = g_valve_steam.net_msgs;
            net_utils_ = g_valve_steam.net_utils;
            local_steam_id_ = g_valve_steam.local_steam_id;
            using_cached_valve_steam_ = true;
            initialized_ = true;
            ::ReleaseSRWLockExclusive(&g_valve_steam.lock);
            return true;
        }
        ::ReleaseSRWLockExclusive(&g_valve_steam.lock);

        if (!LoadFlatSteamApi(cfg_.steam_dll_path, cfg_.instance_dir, api_, out_err)) {
            return false;
        }
        char errMsg[1024]{};
        const int rc = api_.InitFlat(errMsg);
        if (rc != 0) {
            out_err = std::string("SteamAPI_InitFlat failed (code ") + std::to_string(rc) + "): " + errMsg;
            return false;
        }
        api_.ManualDispatch_Init();
        pipe_ = api_.GetHSteamPipe();
        user_ = api_.SteamUser_v023();
        matchmaking_ = api_.SteamMatchmaking_v009();
        friends_ = api_.SteamFriends_v018();
        net_msgs_ = api_.SteamNetworkingMessages_v002();
        net_utils_ = api_.SteamNetworkingUtils_v004 ? api_.SteamNetworkingUtils_v004() : nullptr;

        if (!user_ || !matchmaking_ || !net_msgs_) {
            out_err = "SteamAPI interface getters returned null";
            return false;
        }

        // Raise SendBufferSize (13), RecvBufferSize (14), RecvMaxMessageSize (15) to 32 MB if Utils is available
        if (net_utils_ && api_.ISteamNetworkingUtils_SetGlobalConfigValueInt32) {
            constexpr int32_t k32MB = 32 * 1024 * 1024;
            api_.ISteamNetworkingUtils_SetGlobalConfigValueInt32(net_utils_, 13, k32MB);
            api_.ISteamNetworkingUtils_SetGlobalConfigValueInt32(net_utils_, 14, k32MB);
            api_.ISteamNetworkingUtils_SetGlobalConfigValueInt32(net_utils_, 15, k32MB);
        }
        // Pre-warm Valve Steam Datagram Relay network access immediately
        if (net_utils_ && api_.ISteamNetworkingUtils_InitRelayNetworkAccess) {
            api_.ISteamNetworkingUtils_InitRelayNetworkAccess(net_utils_);
        }

        local_steam_id_ = api_.ISteamUser_GetSteamID(user_);
        initialized_ = true;

        // Detect real Valve Steam runtime (loads steamclient64.dll / tier0_s64.dll) and keep it alive
        // for the lifetime of the game process so rejoins never unload tier0_s64.dll!
        const bool isRealValveSteam =
            cfg_.steam_dll_path.empty() &&
            (::GetModuleHandleA("steamclient64.dll") != nullptr || ::GetModuleHandleA("tier0_s64.dll") != nullptr);
        if (isRealValveSteam) {
            ::AcquireSRWLockExclusive(&g_valve_steam.lock);
            g_valve_steam.active = true;
            g_valve_steam.api = api_;
            g_valve_steam.pipe = pipe_;
            g_valve_steam.user = user_;
            g_valve_steam.matchmaking = matchmaking_;
            g_valve_steam.friends = friends_;
            g_valve_steam.net_msgs = net_msgs_;
            g_valve_steam.net_utils = net_utils_;
            g_valve_steam.local_steam_id = local_steam_id_;
            using_cached_valve_steam_ = true;
            ::ReleaseSRWLockExclusive(&g_valve_steam.lock);
        }
        return true;
    }

    // Extract sender SteamID64 from x64 SteamNetworkingMessage_t*:
    // offset 0: void* m_pData (8 bytes)
    // offset 8: int32 m_cbSize (4 bytes)
    // offset 16: SteamNetworkingIdentity m_identityPeer (136 bytes)
    // Fallback check at offset 12 in case of packed layout differences.
    bool ReadSteamMessage(void* msgPtr, const uint8_t*& outData, uint32_t& outSize, uint64_t& outSenderId) {
        if (!msgPtr) return false;
        const auto* raw = reinterpret_cast<const uint8_t*>(msgPtr);
        const uint8_t* dataPtr = *reinterpret_cast<const uint8_t* const*>(raw + 0);
        const int32_t cbSize = *reinterpret_cast<const int32_t*>(raw + 8);
        if (!dataPtr || cbSize < 0) return false;

        uint64_t sid16 = api_.Identity_GetSteamID64(raw + 16);
        if (sid16 == 0) {
            sid16 = api_.Identity_GetSteamID64(raw + 12);
        }
        outData = dataPtr;
        outSize = static_cast<uint32_t>(cbSize);
        outSenderId = sid16;
        return sid16 != 0;
    }

    void HandleSteamCallback(int32_t cbId, const uint8_t* param, int32_t paramSize,
                             uint64_t now_ms, std::vector<uint32_t>& out_disconnected_peers) {
        if (cbId == kCallbackLobbyCreated && paramSize >= static_cast<int32_t>(sizeof(LobbyCreated_t))) {
            // Note: arrives twice on real Steam (once via 703 call result, once via 513 broadcast). Handled idempotently!
            const auto* lc = reinterpret_cast<const LobbyCreated_t*>(param);
            if (lc->result == 1 && lc->lobby != 0 && lobby_id_ != lc->lobby) {
                lobby_id_ = lc->lobby;
                connect_info_ = "steam_lobby:" + std::to_string(lobby_id_);
                api_.ISteamMatchmaking_SetLobbyData(matchmaking_, lobby_id_, "aw2_coop", "1");
                api_.ISteamMatchmaking_SetLobbyData(matchmaking_, lobby_id_, "build", "2026.2.3.0");
                api_.ISteamMatchmaking_SetLobbyJoinable(matchmaking_, lobby_id_, true);
                if (friends_ && api_.ISteamFriends_SetRichPresence) {
                    const std::string connectCmd = "+connect_lobby " + std::to_string(lobby_id_);
                    api_.ISteamFriends_SetRichPresence(friends_, "connect", connectCmd.c_str());
                }
            }
            return;
        }

        if (cbId == kCallbackLobbyEnter && paramSize >= static_cast<int32_t>(sizeof(LobbyEnter_t))) {
            const auto* le = reinterpret_cast<const LobbyEnter_t*>(param);
            if (le->response != 1 || le->lobby == 0) {
                join_error_ = "LobbyEnter failed with response=" + std::to_string(le->response);
                return;
            }
            if (role_ == TransportRole::Client) {
                const char* marker = api_.ISteamMatchmaking_GetLobbyData(matchmaking_, le->lobby, "aw2_coop");
                if (!marker || std::strcmp(marker, "1") != 0) {
                    join_error_ = "that lobby is not an Alan Wake 2 co-op game (missing aw2_coop=1)";
                    return;
                }
                lobby_id_ = le->lobby;
                const uint64_t ownerId = api_.ISteamMatchmaking_GetLobbyOwner(matchmaking_, lobby_id_);
                if (ownerId != 0 && ownerId != local_steam_id_) {
                    SteamPeer hostPeer{};
                    hostPeer.peer_id = kHostPeerId;
                    hostPeer.steam_id = ownerId;
                    hostPeer.last_recv_ms = now_ms;
                    hostPeer.connected = true;
                    peers_[kHostPeerId] = hostPeer;

                    SteamNetworkingIdentityOpaque id{};
                    if (api_.Identity_Clear) api_.Identity_Clear(&id);
                    api_.Identity_SetSteamID64(&id, ownerId);
                    api_.ISteamNetworkingMessages_AcceptSessionWithUser(net_msgs_, &id);
                    SendControlByte(ownerId, kCtrlKeepAlive);
                }
            }
            return;
        }

        if (cbId == kCallbackSessionRequest && paramSize >= 136) {
            const uint64_t remoteSteamId = api_.Identity_GetSteamID64(param);
            if (remoteSteamId != 0 && remoteSteamId != local_steam_id_ && IsAllowedPeer(remoteSteamId)) {
                api_.ISteamNetworkingMessages_AcceptSessionWithUser(net_msgs_, param);
                ++stats_.session_requests_accepted;
                ResolveOrAssignPeer(remoteSteamId, now_ms);
            }
            return;
        }

        if (cbId == kCallbackLobbyChatUpdate && paramSize >= static_cast<int32_t>(sizeof(LobbyChatUpdate_t))) {
            const auto* lcu = reinterpret_cast<const LobbyChatUpdate_t*>(param);
            if ((lcu->state_change & 0x1Eu) != 0) {  // left/disconnected/kicked/banned
                for (auto& kv : peers_) {
                    if (kv.second.steam_id == lcu->user_changed && kv.second.connected) {
                        kv.second.connected = false;
                        out_disconnected_peers.push_back(kv.first);
                    }
                }
            }
            return;
        }
    }

    bool IsAllowedPeer(uint64_t remoteSteamId) const {
        if (role_ == TransportRole::Client) {
            auto it = peers_.find(kHostPeerId);
            if (it != peers_.end() && it->second.steam_id == remoteSteamId) return true;
        }
        if (lobby_id_ == 0) return true;
        const int count = api_.ISteamMatchmaking_GetNumLobbyMembers(matchmaking_, lobby_id_);
        if (count <= 0) return true;
        for (int i = 0; i < count; ++i) {
            if (api_.ISteamMatchmaking_GetLobbyMemberByIndex(matchmaking_, lobby_id_, i) == remoteSteamId) {
                return true;
            }
        }
        return false;
    }

    uint32_t ResolveOrAssignPeer(uint64_t steamId, uint64_t now_ms) {
        if (steamId == 0 || steamId == local_steam_id_) return kInvalidPeerId;
        if (role_ == TransportRole::Client) {
            auto it = peers_.find(kHostPeerId);
            if (it == peers_.end()) {
                SteamPeer hp{};
                hp.peer_id = kHostPeerId;
                hp.steam_id = steamId;
                hp.last_recv_ms = now_ms;
                hp.connected = true;
                peers_[kHostPeerId] = hp;
                return kHostPeerId;
            }
            if (it->second.steam_id == steamId) {
                it->second.last_recv_ms = now_ms;
                it->second.connected = true;
                return kHostPeerId;
            }
            return kInvalidPeerId;
        }

        for (auto& kv : peers_) {
            if (kv.second.steam_id == steamId) {
                kv.second.last_recv_ms = now_ms;
                kv.second.connected = true;
                return kv.first;
            }
        }

        uint32_t chosenSlot = kInvalidPeerId;
        for (uint32_t s = 1; s <= 3; ++s) {
            auto it = peers_.find(s);
            if (it == peers_.end() || !it->second.connected) {
                chosenSlot = s;
                break;
            }
        }
        if (chosenSlot == kInvalidPeerId) {
            uint64_t oldestMs = UINT64_MAX;
            for (uint32_t s = 1; s <= 3; ++s) {
                auto it = peers_.find(s);
                if (it != peers_.end() && now_ms > it->second.last_recv_ms + 3000 && it->second.last_recv_ms < oldestMs) {
                    oldestMs = it->second.last_recv_ms;
                    chosenSlot = s;
                }
            }
        }
        if (chosenSlot == kInvalidPeerId) return kInvalidPeerId;

        SteamPeer sp{};
        sp.peer_id = chosenSlot;
        sp.steam_id = steamId;
        sp.last_recv_ms = now_ms;
        sp.connected = true;
        peers_[chosenSlot] = sp;
        return chosenSlot;
    }

    void SendControlByte(uint64_t remoteSteamId, uint8_t ctrlByte) {
        SteamNetworkingIdentityOpaque id{};
        if (api_.Identity_Clear) api_.Identity_Clear(&id);
        api_.Identity_SetSteamID64(&id, remoteSteamId);
        const int rc = api_.ISteamNetworkingMessages_SendMessageToUser(
            net_msgs_, &id, &ctrlByte, 1,
            kSteamSendReliable | kSteamSendNoNagle | kSteamSendAutoRestartBrokenSession, kSteamChannelControl);
        if (rc == 1 && ctrlByte == kCtrlKeepAlive) {
            ++stats_.keepalives_sent;
        }
    }

    void DrainControlChannel(uint64_t now_ms, std::vector<uint32_t>& out_disconnected_peers) {
        void* msgs[32]{};
        while (true) {
            const int n = api_.ISteamNetworkingMessages_ReceiveMessagesOnChannel(net_msgs_, kSteamChannelControl, msgs, 32);
            if (n <= 0) break;
            for (int i = 0; i < n; ++i) {
                const uint8_t* data = nullptr;
                uint32_t size = 0;
                uint64_t senderId = 0;
                if (ReadSteamMessage(msgs[i], data, size, senderId) && size >= 1 && IsAllowedPeer(senderId)) {
                    const uint32_t peerId = ResolveOrAssignPeer(senderId, now_ms);
                    if (peerId != kInvalidPeerId) {
                        if (data[0] == kCtrlKeepAlive) {
                            ++stats_.keepalives_received;
                            if (role_ == TransportRole::Host &&
                                (now_ms - last_keepalive_sent_ms_ >= cfg_.keepalive_interval_ms / 2)) {
                                SendControlByte(senderId, kCtrlKeepAlive);
                                last_keepalive_sent_ms_ = now_ms;
                            }
                        } else if (data[0] == kCtrlGoodbye) {
                            auto it = peers_.find(peerId);
                            if (it != peers_.end() && it->second.connected) {
                                it->second.connected = false;
                                out_disconnected_peers.push_back(peerId);
                            }
                        }
                    }
                }
                api_.Message_Release(msgs[i]);
            }
        }
    }

    void DrainGameChannel(uint64_t now_ms, std::vector<IncomingPacket>& out_packets) {
        void* msgs[64]{};
        while (true) {
            const int n = api_.ISteamNetworkingMessages_ReceiveMessagesOnChannel(net_msgs_, kSteamChannelGame, msgs, 64);
            if (n <= 0) break;
            for (int i = 0; i < n; ++i) {
                const uint8_t* data = nullptr;
                uint32_t size = 0;
                uint64_t senderId = 0;
                if (ReadSteamMessage(msgs[i], data, size, senderId) && size >= 2 && IsAllowedPeer(senderId)) {
                    const uint32_t peerId = ResolveOrAssignPeer(senderId, now_ms);
                    if (peerId != kInvalidPeerId) {
                        const uint8_t fragFlag = data[0];
                        const uint8_t logicChan = data[1];
                        const uint8_t* payload = data + 2;
                        const size_t payloadLen = size - 2;

                        if (fragFlag == kFragWhole) {
                            ++stats_.packets_received;
                            stats_.bytes_received += payloadLen;
                            IncomingPacket pkt;
                            pkt.from_peer = peerId;
                            pkt.channel = logicChan;
                            pkt.data.assign(payload, payload + payloadLen);
                            out_packets.push_back(std::move(pkt));
                        } else if (fragFlag == kFragPart) {
                            auto& buf = reassembly_[peerId];
                            buf.insert(buf.end(), payload, payload + payloadLen);
                        } else if (fragFlag == kFragLast) {
                            auto& buf = reassembly_[peerId];
                            buf.insert(buf.end(), payload, payload + payloadLen);
                            ++stats_.packets_received;
                            ++stats_.fragments_reassembled;
                            stats_.bytes_received += buf.size();
                            IncomingPacket pkt;
                            pkt.from_peer = peerId;
                            pkt.channel = logicChan;
                            pkt.data = std::move(buf);
                            reassembly_.erase(peerId);
                            out_packets.push_back(std::move(pkt));
                        }
                    }
                }
                api_.Message_Release(msgs[i]);
            }
        }
    }

    TransportConfig cfg_;
    FlatSteamApi api_{};
    bool using_cached_valve_steam_ = false;
    bool initialized_ = false;
    HSteamPipe pipe_ = 0;
    void* user_ = nullptr;
    void* matchmaking_ = nullptr;
    void* friends_ = nullptr;
    void* net_msgs_ = nullptr;
    void* net_utils_ = nullptr;

    TransportRole role_ = TransportRole::None;
    uint64_t local_steam_id_ = 0;
    uint64_t lobby_id_ = 0;
    uint64_t target_lobby_id_ = 0;
    std::string connect_info_;
    std::string join_error_;
    uint64_t last_keepalive_sent_ms_ = 0;
    uint64_t last_proactive_accept_ms_ = 0;
    uint64_t last_poll_ms_ = 0;
    std::map<uint32_t, SteamPeer> peers_;
    std::map<uint32_t, std::vector<uint8_t>> reassembly_;
    TransportStats stats_{};
};

}  // namespace

std::unique_ptr<ITransport> CreateSteamSpacewarTransport(const TransportConfig& cfg) {
    return std::make_unique<SteamSpacewarTransport>(cfg);
}

}  // namespace aw2::net
