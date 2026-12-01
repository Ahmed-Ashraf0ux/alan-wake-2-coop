#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include "core/network_session.hpp"
#include "core/northlight_lua.hpp"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <nlohmann/json.hpp>

namespace aw2::core {

namespace {

NetworkSession* g_net_session = nullptr;

struct ScopedAtomicDepth {
    std::atomic<uint32_t>& counter;
    explicit ScopedAtomicDepth(std::atomic<uint32_t>& c) : counter(c) {
        counter.fetch_add(1, std::memory_order_acq_rel);
    }
    ~ScopedAtomicDepth() {
        counter.fetch_sub(1, std::memory_order_acq_rel);
    }
    ScopedAtomicDepth(const ScopedAtomicDepth&) = delete;
    ScopedAtomicDepth& operator=(const ScopedAtomicDepth&) = delete;
};

uint64_t MakeDefaultNodeToken(uint32_t slotIndex) {
    const uint64_t pid = static_cast<uint64_t>(::GetCurrentProcessId());
    const uint64_t tick = static_cast<uint64_t>(::GetTickCount64());
    return (pid << 32) ^ (static_cast<uint64_t>(slotIndex + 1) * 0x9E3779B97F4A7C15ULL) ^ tick;
}

uint16_t AvatarStringToArchetypeId(const std::string& avatar) {
    if (avatar == "saga") return 1;
    if (avatar == "wake" || avatar == "non_persistent_wake") return 2;
    if (avatar == "nightingale") return 3;
    if (avatar == "casey") return 4;
    return 1;
}

uint64_t ParseEntityHandleHex(const std::string& ptrStr) {
    const char* p = std::strstr(ptrStr.c_str(), "0x");
    if (!p) return 0;
    return std::strtoull(p, nullptr, 16);
}

std::string EscapeLuauStr(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 4);
    for (unsigned char c : s) {
        if (c == '\\') out += "\\\\";
        else if (c == '"') out += "\\\"";
        else if (c == '\n') out += "\\n";
        else if (c == '\r') out += "\\r";
        else if (c >= 0x20) out.push_back(static_cast<char>(c));
    }
    return out;
}

bool ShouldHookCaptureFactKey(const char* key, uint8_t fromLua) {
    if (!key || key[0] == '\0') return false;
    if (std::strncmp(key, "hash:0x", 7) == 0) return false;
    if (std::strcmp(key, "spawning_system/enabled") == 0) return false;
    if (std::strncmp(key, "missions/debug/", 15) == 0) return false;
    if (std::strncmp(key, "Ambiance/", 9) == 0) return false;
    if (std::strncmp(key, "PostProcess", 11) == 0) return false;
    if (std::strncmp(key, "Exposure", 8) == 0) return false;
    if (std::strncmp(key, "Camera:", 7) == 0) return false;
    if (std::strncmp(key, "images/", 7) == 0) return false;
    if (std::strncmp(key, "override_skin/", 14) == 0) return false;
    if (std::strcmp(key, "cine_active") == 0) return false;

    const char* const kCapturePrefixes[] = {
        "story/",
        "quest/",
        "coop/",
        "coop_",
        "clue/",
        "caseboard/",
        "missions/",
        "re_",
        "re0",
        "re10/",
        "in_",
        "in0",
        "car_transition/",
        "investigations/",
        "evidence_board/",
        "plot_board/",
        "angel_lamp/",
        "lamp/",
        "light_shift/",
        "lightshift/",
        "key_item/",
        "key_items/",
        "pickup/",
        "stash/",
        "cult_stash/",
        "lunchbox/",
        "door/",
        "lock/",
        "puzzle/",
        "elevator/",
        "overlap/",
        "poi/",
        "nursery_rhymes/",
        "tutorials/",
        "manuscript_page/",
        "darkplace/",
        "cauldronlake/",
        "brightfalls/",
        "watery/",
        "echo_scene/",
        "goal_system/",
        // Local-only namespaces still pass into NorthlightFactFilter so LocalOnlyDrops tracks Mind Place isolation
        "character_space/",
        "mind_place/",
        "writers_room/",
        "ui/",
        "hud/",
        "debug/",
        "camera/",
        "input/",
    };
    for (const char* pfx : kCapturePrefixes) {
        if (std::strncmp(key, pfx, std::strlen(pfx)) == 0) {
            return true;
        }
    }
    return fromLua != 0;
}

std::string TrimAscii(const std::string& s) {
    size_t a = 0;
    while (a < s.size() && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n')) ++a;
    size_t b = s.size();
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r' || s[b - 1] == '\n')) --b;
    return s.substr(a, b - a);
}

std::string ToLowerAscii(std::string s) {
    for (char& c : s) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return s;
}

std::string GetExeDirAscii() {
    char buf[MAX_PATH]{};
    DWORD n = ::GetModuleFileNameA(nullptr, buf, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return {};
    std::string p(buf, n);
    size_t slash = p.find_last_of("\\/");
    return (slash == std::string::npos) ? std::string{} : p.substr(0, slash);
}

bool IsCurrentProcessForeground() {
    HWND fg = ::GetForegroundWindow();
    if (!fg) return false;
    DWORD pid = 0;
    ::GetWindowThreadProcessId(fg, &pid);
    return pid == ::GetCurrentProcessId();
}

bool ShouldSyncEntityFactKey(const char* optKey, uint8_t fromLua) {
    if (!optKey || !optKey[0]) {
        return fromLua != 0;
    }
    if (std::strncmp(optKey, "cws/", 4) == 0) return false;
    if (std::strncmp(optKey, "audio_", 6) == 0) return false;
    if (std::strncmp(optKey, "rtpc_", 5) == 0) return false;
    if (std::strncmp(optKey, "droplet_to_", 11) == 0) return false;
    static const char* const kDenyKeys[] = {
        "distance_to_player",
        "distance_check",
        "deg_angle_minute_hand",
        "ambient_busy",
        "last_function_called",
        "flicker_state_is_stable",
        "bucket_is_catching_water",
    };
    for (const char* d : kDenyKeys) {
        if (std::strcmp(optKey, d) == 0) return false;
    }
    static const char* const kAllowKeys[] = {
        "is_charged",
        "exists_in_world",
        "is_concealed",
        "is_interactable",
        "container_unlocked",
        "force_lid_opened",
        "collected",
        "entity_collected",
        "charm_collected",
        "flashlight_collected",
        "door_state",
        "doors_open",
        "closed",
        "is_door_lock_disabled",
        "completed",
        "active",
        "destroyed",
        "enable_generator",
        "enable_power_core",
        "called",
        "elevator_moving",
        "entered",
        "first_wave_triggered",
        "switch_enabled",
    };
    for (const char* a : kAllowKeys) {
        if (std::strcmp(optKey, a) == 0) return true;
    }
    return fromLua != 0;
}

}  // namespace

NetworkSession& GetNetworkSession() {
    if (!g_net_session) {
        g_net_session = new NetworkSession();
    }
    return *g_net_session;
}

NetworkSession::NetworkSession() {
    node_token_ = MakeDefaultNodeToken(0);
    InitSyncNodeLocked(0, 2);
}

NetworkSession::~NetworkSession() {
    Stop();
}

void NetworkSession::ConfigureInstance(uint32_t slotIndex, const std::string& instanceDir) {
    std::lock_guard<std::mutex> lock(mu_);
    slot_index_ = slotIndex;
    instance_dir_ = instanceDir;
    host_save_path_ = instance_dir_.empty() ? "coop_host_save.json" : (instance_dir_ + "\\coop_host_save.json");
    if (node_token_ == 0) {
        node_token_ = MakeDefaultNodeToken(slotIndex);
    }
    GetNorthlightLua().SetFactCaptureCallback(&NetworkSession::OnEngineFactHook);
    GetNorthlightLua().SetEntityFactCaptureCallback(&NetworkSession::OnEngineEntityFactHook);
}

bool NetworkSession::ApplyAutoConfigFromIni() {
    std::string iniPath;
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (transport_ && transport_->IsActive()) return false;
        const std::string exeDir = GetExeDirAscii();
        if (!exeDir.empty()) {
            const std::string cand = exeDir + "\\aw2_coop.ini";
            if (::GetFileAttributesA(cand.c_str()) != INVALID_FILE_ATTRIBUTES) {
                iniPath = cand;
            }
        }
        if (iniPath.empty() && !instance_dir_.empty()) {
            const std::string cand = instance_dir_ + "\\aw2_coop.ini";
            if (::GetFileAttributesA(cand.c_str()) != INVALID_FILE_ATTRIBUTES) {
                iniPath = cand;
            }
        }
    }
    std::string role = "none";
    std::string transportStr = "udp";
    uint16_t port = net::kDefaultUdpPort;
    std::string target;
    bool autoDismiss = true;
    bool hudOverlay = true;
    bool debugMenu = false;
    bool autoReconnect = true;
    std::string sessionPassword;
    std::string partnerModel = "match";
    int sagaOutfit = -1;
    int alanOutfit = -1;

    // Parse Steam Friends "+connect_lobby <lobby_id>" command-line invite override
    std::string cliLobbyOverride;
    if (const char* cmdLine = ::GetCommandLineA()) {
        const std::string cl(cmdLine);
        const std::string clLower = ToLowerAscii(cl);
        const size_t pos = clLower.find("+connect_lobby");
        if (pos != std::string::npos) {
            size_t p = pos + 14;
            while (p < cl.size() && (cl[p] == ' ' || cl[p] == '\t' || cl[p] == '"' || cl[p] == '=')) ++p;
            size_t e = p;
            while (e < cl.size() && (cl[e] >= '0' && cl[e] <= '9')) ++e;
            if (e > p) {
                cliLobbyOverride = cl.substr(p, e - p);
            }
        }
    }

    if (iniPath.empty() && cliLobbyOverride.empty()) return false;

    if (!iniPath.empty()) {
        FILE* f = nullptr;
        if (fopen_s(&f, iniPath.c_str(), "rb") == 0 && f) {
            char lineBuf[512]{};
            while (std::fgets(lineBuf, sizeof(lineBuf), f)) {
                std::string line = TrimAscii(lineBuf);
                if (line.empty() || line[0] == '#' || line[0] == ';' || line[0] == '[') continue;
                size_t eq = line.find('=');
                if (eq == std::string::npos) continue;
                const std::string key = ToLowerAscii(TrimAscii(line.substr(0, eq)));
                const std::string val = TrimAscii(line.substr(eq + 1));
                if (key == "role") role = ToLowerAscii(val);
                else if (key == "transport") transportStr = ToLowerAscii(val);
                else if (key == "port") port = static_cast<uint16_t>(std::strtoul(val.c_str(), nullptr, 10));
                else if (key == "target") target = val;
                else if (key == "auto_dismiss_loading") autoDismiss = (val != "0" && ToLowerAscii(val) != "false");
                else if (key == "hud_overlay") hudOverlay = (val != "0" && ToLowerAscii(val) != "false");
                else if (key == "debug_menu") debugMenu = (val != "0" && ToLowerAscii(val) != "false");
                else if (key == "auto_reconnect") autoReconnect = (val != "0" && ToLowerAscii(val) != "false");
                else if (key == "session_password" || key == "cooppassword" || key == "password") sessionPassword = val;
                else if (key == "partner_model") partnerModel = ToLowerAscii(val);
                else if (key == "saga_outfit") sagaOutfit = std::atoi(val.c_str());
                else if (key == "alan_outfit") alanOutfit = std::atoi(val.c_str());
            }
            std::fclose(f);
        }
    }

    if (!cliLobbyOverride.empty()) {
        role = "client";
        transportStr = "steam";
        target = cliLobbyOverride;
        if (iniPath.empty()) iniPath = "+connect_lobby";
    }

    {
        std::lock_guard<std::mutex> lock(mu_);
        auto_dismiss_loading_ = autoDismiss;
        hud_overlay_enabled_ = hudOverlay;
        debug_menu_enabled_ = debugMenu;
        auto_reconnect_ = autoReconnect;
        session_password_hash_ = sync::HashSessionPassword(sessionPassword);
        partner_match_protagonist_ = (partnerModel != "crossover");
        local_saga_outfit_ = sagaOutfit;
        local_alan_outfit_ = alanOutfit;
        last_applied_local_outfit_ = -99;
        last_applied_remote_outfit_ = -99;
    }

    net::TransportKind kind = net::TransportKind::DirectUdp;
    if (transportStr == "steam" || transportStr == "spacewar") {
        kind = net::TransportKind::SteamSpacewar;
    }

    if (role == "host") {
        std::string connInfo, err;
        if (StartHost(kind, port, connInfo, err)) {
            std::lock_guard<std::mutex> lock(mu_);
            auto_config_applied_ = true;
            auto_config_source_ = iniPath;
            return true;
        }
    } else if (role == "client" && !target.empty()) {
        std::string err;
        if (StartClient(kind, target, err)) {
            std::lock_guard<std::mutex> lock(mu_);
            auto_config_applied_ = true;
            auto_config_source_ = iniPath;
            return true;
        }
    }
    return false;
}

void NetworkSession::InitSyncNodeLocked(int machineId, int numPlayers) {
    cofr::Config rcfg{};
    rcfg.slot = static_cast<uint8_t>(machineId);
    rcfg.role = (machineId == 0) ? cofr::kRoleHost : cofr::kRoleClient;
    rcfg.protoVersion = sync::kProtocolVersion;
    rcfg.label = (machineId == 0) ? "aw2-host" : ("aw2-client-" + std::to_string(machineId));
    rcfg.dir = instance_dir_.empty() ? "flight" : (instance_dir_ + "\\flight");
    rcfg.ringBytes = 4u << 20;  // 4 MB ring buffer per instance
    rcfg.schemaJson = sync::Aw2FlightSchemaJson();
    rcfg.decoder = &sync::DecodeAw2NetPacket;
    recorder_ = std::make_unique<cofr::Recorder>(rcfg);

    sync::SyncBugs noBugs{};
    sync_node_ = std::make_unique<sync::SyncNode>(
        machineId,
        numPlayers,
        0xA2C0055AA5500C2AULL + static_cast<uint64_t>(machineId),
        noBugs,
        [this](int from, int to, const sync::Bytes& pkt) {
            SendWirePacketLocked(from, to, pkt);
        });
    sync_node_->SetSessionPasswordHash(session_password_hash_);
    sync_node_->AttachFlightRecorder(recorder_.get());
    if (machineId == 0) {
        for (int c = 1; c < numPlayers; ++c) {
            sync_node_->SetPeerConnected(c, false);
        }
    }
    enemy_bindings_.clear();
    applied_engine_facts_.clear();
    synced_entity_facts_.clear();
    applied_entity_facts_.clear();
    host_world_enemies_.clear();
    recv_host_enemies_.clear();
    client_host_to_local_enemy_.clear();
    client_last_enemy_hp_.clear();
    client_last_enemy_shield_.clear();
    pending_client_enemy_hits_.clear();
    peer_hit_ledgers_.clear();
    world_enemies_seq_ = 0;
    last_recv_enemies_seq_ = 0;
    world_enemies_active_count_ = 0;
    world_enemies_matched_count_ = 0;
    local_was_dead_ = false;
    local_was_loading_checkpoint_ = false;
    pending_remote_fire_cue_ = false;
    puppet_state_.local_in_character_space = false;
    puppet_state_.remote_in_character_space = false;
    puppet_state_.has_last_physical_pose = false;
    last_seen_world_epoch_ = sync_node_->WorldEpoch();
}

void NetworkSession::SendWirePacketLocked(int /*fromMachine*/, int toMachine, const sync::Bytes& packet) {
    if (!transport_ || !transport_->IsActive() || packet.empty()) return;
    uint8_t pktType = 0;
    uint32_t worldEpoch = 0;
    sync::WireReader body(nullptr, 0);
    net::SendMode mode = net::SendMode::Reliable;
    uint8_t chan = net::kChannelControlAndStory;
    if (sync::UnframePacket(packet.data(), packet.size(), pktType, worldEpoch, body)) {
        if (pktType == sync::kPktActorUpdate || pktType == sync::kPktPuppetPose) {
            mode = net::SendMode::Unreliable;
            chan = net::kChannelUnreliableState;
        }
    }
    const uint32_t peerId = (active_role_ == net::TransportRole::Client)
                                ? net::kHostPeerId
                                : static_cast<uint32_t>(toMachine);
    transport_->Send(peerId, chan, mode, packet.data(), packet.size());
}

void NetworkSession::SendHelloLocked() {
    if (!sync_node_ || active_role_ != net::TransportRole::Client) return;
    sync::WireWriter w;
    w.u32(sync::kBuildHash);
    w.u64(node_token_);
    w.u64(session_password_hash_);
    const sync::Bytes pkt = sync::FramePacket(sync::kPktHello, sync_node_->WorldEpoch(), w.b);
    if (recorder_) {
        recorder_->netOut(0, pkt.data(), pkt.size(), net::kChannelControlAndStory);
    }
    if (transport_ && transport_->IsActive()) {
        transport_->Send(net::kHostPeerId, net::kChannelControlAndStory, net::SendMode::Reliable,
                         pkt.data(), pkt.size());
    }
    last_hello_sent_ms_ = ::GetTickCount64();
}

uint32_t NetworkSession::NextClientHitIdLocked() {
    ++next_client_hit_id_;
    if (next_client_hit_id_ == 0) ++next_client_hit_id_;  // never 0 (wraps past 2^32-1)
    return next_client_hit_id_;
}

void NetworkSession::BumpClientHitEpochLocked() {
    ++client_hit_epoch_;
    if (client_hit_epoch_ == 0) ++client_hit_epoch_;  // never 0
    next_client_hit_id_ = 0;
}

void NetworkSession::ClearPeerHitsLocked(uint32_t peer) {
    for (auto it = pending_client_enemy_hits_.begin(); it != pending_client_enemy_hits_.end();) {
        if (it->from_peer == peer) {
            it = pending_client_enemy_hits_.erase(it);
        } else {
            ++it;
        }
    }
    auto lit = peer_hit_ledgers_.find(peer);
    if (lit != peer_hit_ledgers_.end()) {
        lit->second.Clear();
    }
}

void NetworkSession::UpsertHitDetailLocked(const ClientEnemyHitEvent& e, bool found, double dmg_done, uint64_t nowMs) {
    nlohmann::json det = {
        {"hit_id", e.hit_id},
        {"hit_epoch", e.hit_epoch},
        {"peer", e.from_peer},
        {"found", found},
        {"applied", e.applied},
        {"verified", e.verified},
        {"bhp", e.bhp},
        {"ahp", e.ahp},
        {"dmg_done", dmg_done},
        {"age_ms", (nowMs >= e.first_seen_ms) ? (nowMs - e.first_seen_ms) : 0},
    };
    for (auto& h : hit_detail_history_) {
        if (h.value("hit_id", 0u) == e.hit_id && h.value("hit_epoch", 0u) == e.hit_epoch &&
            h.value("peer", 0u) == e.from_peer) {
            h = det;
            return;
        }
    }
    hit_detail_history_.push_back(det);
    while (hit_detail_history_.size() > 64) {
        hit_detail_history_.erase(hit_detail_history_.begin());
    }
}

void NetworkSession::SetSessionPassword(const std::string& password) {
    std::lock_guard<std::mutex> lock(mu_);
    session_password_hash_ = sync::HashSessionPassword(password);
    if (sync_node_) {
        sync_node_->SetSessionPasswordHash(session_password_hash_);
        sync_node_->ClearRejectState();
    }
    UpdateDebugOverlayLocked();
}

void NetworkSession::SetCosmeticConfig(const std::string& partnerModel, int sagaOutfit, int alanOutfit) {
    std::lock_guard<std::mutex> lock(mu_);
    if (!partnerModel.empty()) {
        const std::string m = ToLowerAscii(partnerModel);
        const bool newMatch = (m != "crossover");
        if (newMatch != partner_match_protagonist_) {
            partner_match_protagonist_ = newMatch;
            ForceUnbindPuppetInEngineLocked(true);
        }
    }
    if (sagaOutfit >= -1) {
        local_saga_outfit_ = sagaOutfit;
        last_applied_local_outfit_ = -99;
    }
    if (alanOutfit >= -1) {
        local_alan_outfit_ = alanOutfit;
        last_applied_local_outfit_ = -99;
    }
    last_applied_remote_outfit_ = -99;
}

void NetworkSession::SetAutoReconnect(bool enabled) {
    std::lock_guard<std::mutex> lock(mu_);
    auto_reconnect_ = enabled;
}

bool NetworkSession::RejoinSession(std::string& outErr) {
    std::lock_guard<std::mutex> lock(mu_);
    return RejoinSessionLocked(outErr);
}

bool NetworkSession::RejoinSessionLocked(std::string& outErr) {
    if (last_client_kind_ == net::TransportKind::None || last_client_target_.empty()) {
        outErr = "no previous client session target to rejoin";
        return false;
    }
    if (transport_) {
        transport_->Stop();
        transport_.reset();
    }
    net::TransportConfig tcfg{};
    tcfg.keepalive_interval_ms = 400;
    tcfg.peer_timeout_ms = 120000;
    // Rotate node_token_ nonce on rejoin so Host recognizes a fresh reconnect and pushes full state snapshot!
    node_token_ ^= (static_cast<uint64_t>(::GetTickCount64()) * 0x9E3779B97F4A7C15ULL);
    if (node_token_ == 0) node_token_ = 1;
    tcfg.node_token = node_token_;
    tcfg.local_slot_hint = 1;
    tcfg.instance_dir = instance_dir_;
    tcfg.steam_dll_path = steam_dll_path_;

    if (last_client_kind_ == net::TransportKind::DirectUdp) {
        transport_ = net::CreateDirectUdpTransport(tcfg);
    } else if (last_client_kind_ == net::TransportKind::SteamSpacewar) {
        transport_ = net::CreateSteamSpacewarTransport(tcfg);
    } else {
        outErr = "unsupported transport kind for rejoin";
        return false;
    }
    if (!transport_->StartClient(last_client_target_, outErr)) {
        transport_.reset();
        return false;
    }
    active_kind_ = last_client_kind_;
    active_role_ = net::TransportRole::Client;
    client_target_ = last_client_target_;
    welcome_received_ = false;
    ++reconnect_attempts_;
    last_reconnect_attempt_ms_ = ::GetTickCount64();
    const int clientSlot = (slot_index_ >= 1 && slot_index_ <= 3) ? static_cast<int>(slot_index_) : 1;
    InitSyncNodeLocked(clientSlot, 4);
    BumpClientHitEpochLocked();
    ForceUnbindPuppetInEngineLocked(true);
    pending_snap_to_host_ = true;
    applied_engine_facts_.clear();
    applied_entity_facts_.clear();
    last_client_applied_episode_.clear();
    last_applied_remote_outfit_ = -99;
    pending_hud_banner_ = "Rejoining Co-op Session...";
    overlay_.Start();
    UpdateDebugOverlayLocked();
    SendHelloLocked();
    return true;
}

bool NetworkSession::StartHost(net::TransportKind kind, uint16_t port, std::string& outConnectInfo, std::string& outErr) {
    std::lock_guard<std::mutex> lock(mu_);
    if (transport_) {
        transport_->Stop();
        transport_.reset();
    }

    net::TransportConfig tcfg{};
    tcfg.keepalive_interval_ms = 400;
    tcfg.peer_timeout_ms = 120000;
    tcfg.node_token = node_token_;
    tcfg.local_slot_hint = 0;
    tcfg.instance_dir = instance_dir_;
    tcfg.steam_dll_path = steam_dll_path_;

    if (kind == net::TransportKind::DirectUdp) {
        transport_ = net::CreateDirectUdpTransport(tcfg);
    } else if (kind == net::TransportKind::SteamSpacewar) {
        transport_ = net::CreateSteamSpacewarTransport(tcfg);
    } else {
        outErr = "unsupported transport kind";
        return false;
    }

    const uint16_t usePort = (port == 0 && kind == net::TransportKind::DirectUdp) ? net::kDefaultUdpPort : port;
    if (!transport_->StartHost(usePort, outConnectInfo, outErr)) {
        transport_.reset();
        active_kind_ = net::TransportKind::None;
        active_role_ = net::TransportRole::None;
        return false;
    }

    active_kind_ = kind;
    active_role_ = net::TransportRole::Host;
    host_port_ = transport_->LocalPort();
    client_target_.clear();
    welcome_received_ = true;

    InitSyncNodeLocked(0, 4);
    host_was_in_world_at_start_ = GetNorthlightLua().InGameControllerActive();
    in_world_ready_load_epoch_.store(UINT64_MAX, std::memory_order_release);
    host_last_synced_world_.clear();
    host_last_synced_episode_.clear();
    host_last_synced_jp_.clear();
    has_received_remote_pose_ever_ = false;
    pending_snap_to_host_ = false;
    announced_partner_connected_ = false;
    last_force_show_ms_ = 0;
    loading_ready_since_ms_ = 0;
    const uint64_t nowMs = ::GetTickCount64();
    last_tick_ms_ = nowMs;
    last_reconnect_attempt_ms_ = nowMs;
    next_40ms_ingame_ = nowMs;
    next_50ms_ = nowMs + 50;
    next_200ms_ = nowMs + 200;
    next_2000ms_ = nowMs + 1000;
    next_250ms_ping_ = nowMs + 250;
    ping_seq_ = 0;
    rtt_last_ms_ = rtt_avg_ms_ = rtt_min_ms_ = rtt_max_ms_ = -1.0;
    rtt_jitter_ms_ = 0.0;
    rtt_samples_ = 0;
    rtt_history_count_ = 0;
    rtt_history_.fill(0.0f);
    overlay_.Start();
    UpdateDebugOverlayLocked();
    return true;
}

bool NetworkSession::StartClient(net::TransportKind kind, const std::string& target, std::string& outErr) {
    std::lock_guard<std::mutex> lock(mu_);
    if (transport_) {
        transport_->Stop();
        transport_.reset();
    }

    net::TransportConfig tcfg{};
    tcfg.keepalive_interval_ms = 400;
    tcfg.peer_timeout_ms = 120000;
    tcfg.node_token = node_token_;
    tcfg.local_slot_hint = 1;
    tcfg.instance_dir = instance_dir_;
    tcfg.steam_dll_path = steam_dll_path_;

    if (kind == net::TransportKind::DirectUdp) {
        transport_ = net::CreateDirectUdpTransport(tcfg);
    } else if (kind == net::TransportKind::SteamSpacewar) {
        transport_ = net::CreateSteamSpacewarTransport(tcfg);
    } else {
        outErr = "unsupported transport kind";
        return false;
    }

    if (!transport_->StartClient(target, outErr)) {
        transport_.reset();
        active_kind_ = net::TransportKind::None;
        active_role_ = net::TransportRole::None;
        return false;
    }

    active_kind_ = kind;
    active_role_ = net::TransportRole::Client;
    client_target_ = target;
    last_client_kind_ = kind;
    last_client_target_ = target;
    welcome_received_ = false;

    const int clientSlot = (slot_index_ >= 1 && slot_index_ <= 3) ? static_cast<int>(slot_index_) : 1;
    InitSyncNodeLocked(clientSlot, 4);
    BumpClientHitEpochLocked();
    host_was_in_world_at_start_ = false;
    in_world_ready_load_epoch_.store(UINT64_MAX, std::memory_order_release);
    host_last_synced_world_.clear();
    host_last_synced_episode_.clear();
    host_last_synced_jp_.clear();
    has_received_remote_pose_ever_ = false;
    pending_snap_to_host_ = !GetNorthlightLua().InGameControllerActive();
    was_loading_level_ = false;
    last_client_applied_episode_.clear();
    client_pending_follow_ep_.clear();
    client_pending_follow_since_ms_ = 0;
    announced_partner_connected_ = false;
    last_force_show_ms_ = 0;
    loading_ready_since_ms_ = 0;
    const uint64_t nowMs = ::GetTickCount64();
    last_tick_ms_ = nowMs;
    last_reconnect_attempt_ms_ = nowMs;
    next_40ms_ingame_ = nowMs;
    next_50ms_ = nowMs + 50;
    next_200ms_ = nowMs + 200;
    next_2000ms_ = nowMs + 1000;
    next_250ms_ping_ = nowMs + 250;
    ping_seq_ = 0;
    rtt_last_ms_ = rtt_avg_ms_ = rtt_min_ms_ = rtt_max_ms_ = -1.0;
    rtt_jitter_ms_ = 0.0;
    rtt_samples_ = 0;
    rtt_history_count_ = 0;
    rtt_history_.fill(0.0f);
    overlay_.Start();
    UpdateDebugOverlayLocked();
    SendHelloLocked();
    return true;
}

void NetworkSession::ForceUnbindPuppetInEngineLocked(bool hideInEngine) {
    auto& nl = GetNorthlightLua();
    if (nl.IsOnMainThread() && nl.InGameControllerActive() && nl.HasLiveVm() && !nl.IsLoadingLevel()) {
        if (!puppet_state_.puppet_ptr.empty()) {
            const uint64_t prevGuid = ParseEntityHandleHex(puppet_state_.puppet_ptr);
            if (prevGuid != 0) {
                nl.DrivePuppetMovement(prevGuid, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f, false, false, false, false, false);
            }
        }
        NorthlightLua::CharacterSpaceHomeTransform hSaga{}, hWake{};
        // Only restore Mind Place / Writer's Room home on disconnect/stop (hideInEngine=true), NOT mid-level-transition teardown!
        const bool restSaga = hideInEngine && nl.GetCharacterSpaceHome(false, hSaga) && hSaga.valid && hSaga.moved_out;
        const bool restWake = hideInEngine && nl.GetCharacterSpaceHome(true, hWake) && hWake.valid && hWake.moved_out;
        std::string outJson, outErr;
        std::string cleanupLua =
            "local bf = require('bigfish'); "
            "local p = nl_player(); "
            "for _, c in ipairs({bf.player_avatar('saga'), bf.player_avatar('wake'), bf.player_avatar('non_persistent_wake'), bf.character_space_player('saga'), bf.character_space_player('wake')}) do "
            "  if c ~= nil and c ~= p then "
            "    pcall(nl_game_remove_streaming_position, c); ";
        if (hideInEngine) {
            cleanupLua += "    pcall(nl_hide, c); ";
        }
        cleanupLua += "  end; end; ";
        if (restSaga) {
            char rbuf[360]{};
            std::snprintf(rbuf, sizeof(rbuf),
                          "pcall(function() local cs=bf.character_space_player('saga'); if cs and cs~=p then "
                          "pcall(bf.player_outfit, cs, 2); pcall(nl_mesh_material_set, cs, 'default'); "
                          "pcall(nl_world_position, cs, vector(%.3f,%.3f,%.3f)); "
                          "pcall(nl_world_rotation, cs, vector(%.5f,%.5f,%.5f,%.5f)); "
                          "pcall(nl_teleport, cs); end end); ",
                          hSaga.x, hSaga.y, hSaga.z, hSaga.qx, hSaga.qy, hSaga.qz, hSaga.qw);
            cleanupLua += rbuf;
        }
        if (restWake) {
            char rbuf[360]{};
            std::snprintf(rbuf, sizeof(rbuf),
                          "pcall(function() local cw=bf.character_space_player('wake'); if cw and cw~=p then "
                          "pcall(bf.player_outfit, cw, 3); pcall(nl_mesh_material_set, cw, 'default'); "
                          "pcall(nl_world_position, cw, vector(%.3f,%.3f,%.3f)); "
                          "pcall(nl_world_rotation, cw, vector(%.5f,%.5f,%.5f,%.5f)); "
                          "pcall(nl_teleport, cw); end end); ",
                          hWake.x, hWake.y, hWake.z, hWake.qx, hWake.qy, hWake.qz, hWake.qw);
            cleanupLua += rbuf;
        }
        cleanupLua += "return true";
        nl.EvalLuau(cleanupLua, outJson, outErr);
        if (restSaga) {
            nl.SyncCharacterControllerTransform(hSaga.guid, hSaga.x, hSaga.y, hSaga.z, hSaga.qx, hSaga.qy, hSaga.qz, hSaga.qw);
            nl.MarkCharacterSpaceMovedOut(false, false);
        }
        if (restWake) {
            nl.SyncCharacterControllerTransform(hWake.guid, hWake.x, hWake.y, hWake.z, hWake.qx, hWake.qy, hWake.qz, hWake.qw);
            nl.MarkCharacterSpaceMovedOut(true, false);
        }
    }
    if (puppet_state_.puppet_bound) {
        ++puppet_state_.disconnect_cleanups;
    }
    puppet_state_.puppet_bound = false;
    puppet_state_.puppet_ptr.clear();
    puppet_state_.puppet_label.clear();
    puppet_state_.puppet_hidden = true;
    puppet_state_.streaming_registered = false;
    puppet_ecs_driving_ = false;
    force_unstuck_tp_ = false;
    puppet_stuck_since_ms_ = 0;
}

void NetworkSession::Stop() {
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (transport_) {
            transport_->Stop();
            transport_.reset();
        }
        if (sync_node_) {
            for (uint8_t s = 0; s < 4; ++s) {
                sync_node_->ClearRemotePuppetPose(s);
            }
        }
        ForceUnbindPuppetInEngineLocked();
        synced_entity_facts_.clear();
        applied_entity_facts_.clear();
        pending_client_enemy_hits_.clear();
        peer_hit_ledgers_.clear();
        last_client_applied_episode_.clear();
        was_loading_level_ = false;
        in_world_ready_load_epoch_.store(UINT64_MAX, std::memory_order_release);
        local_was_dead_ = false;
        local_was_loading_checkpoint_ = false;
        pending_remote_fire_cue_ = false;
        puppet_state_.local_in_character_space = false;
        puppet_state_.remote_in_character_space = false;
        puppet_state_.has_last_physical_pose = false;
        active_kind_ = net::TransportKind::None;
        active_role_ = net::TransportRole::None;
        welcome_received_ = false;
        rtt_last_ms_ = rtt_avg_ms_ = rtt_min_ms_ = rtt_max_ms_ = -1.0;
        rtt_jitter_ms_ = 0.0;
        rtt_samples_ = 0;
        rtt_history_count_ = 0;
        rtt_history_.fill(0.0f);
    }
    overlay_.Stop();
}

void NetworkSession::OnEngineFactHook(
    const char* key,
    uint64_t /*keyHash*/,
    uint8_t valueKind,
    const char* valueText,
    uint8_t fromLua
) {
    if (!g_net_session) return;
    g_net_session->EnqueueCapturedFact(key, valueKind, valueText, fromLua);
}

void NetworkSession::OnEngineEntityFactHook(
    uint64_t entityGuid,
    const char* optKey,
    uint64_t keyHash,
    uint8_t valueKind,
    const char* valueText,
    uint8_t fromLua
) {
    if (!g_net_session) return;
    g_net_session->EnqueueCapturedEntityFact(entityGuid, optKey, keyHash, valueKind, valueText, fromLua);
}

bool NetworkSession::IsActivelyStreamingLevel() const {
    const auto& nl = GetNorthlightLua();
    if (!nl.IsLoadingLevel()) return false;
    return in_world_ready_load_epoch_.load(std::memory_order_acquire) != nl.LevelEventsTotal();
}

void NetworkSession::EnqueueCapturedEntityFact(
    uint64_t entityGuid,
    const char* optKey,
    uint64_t keyHash,
    uint8_t valueKind,
    const char* valueText,
    uint8_t fromLua
) {
    if (entityGuid == 0 || keyHash == 0) return;
    if (!GetNorthlightLua().InGameControllerActive() || IsActivelyStreamingLevel()) {
        return;
    }
    if (applying_remote_fact_depth_.load(std::memory_order_acquire) > 0) {
        reentrant_hook_drops_.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    if (mut_skip_fact_capture_.load(std::memory_order_relaxed)) {
        return;
    }
    if (!ShouldSyncEntityFactKey(optKey, fromLua)) {
        return;
    }
    SyncedEntityFact f{};
    f.entity_guid = entityGuid;
    f.key_hash = keyHash;
    f.kind = valueKind;
    if (optKey && optKey[0]) f.key_name = optKey;
    if (valueKind == 1) {
        f.bool_val = (valueText && (std::strcmp(valueText, "true") == 0 || std::strcmp(valueText, "1") == 0)) ? 1u : 0u;
    } else if (valueKind == 2) {
        f.double_val = valueText ? std::strtod(valueText, nullptr) : 0.0;
    } else if (valueKind == 3) {
        f.str_val = valueText ? valueText : "";
    } else {
        return;
    }
    std::lock_guard<std::mutex> qlock(captured_entity_fact_mu_);
    if (captured_entity_fact_queue_.size() < 256) {
        captured_entity_fact_queue_.push_back(CapturedEntityFactItem{std::move(f)});
    }
}

void NetworkSession::SendEntityFactPacketLocked(const SyncedEntityFact& f, uint32_t excludePeer) {
    if (!transport_ || !transport_->IsActive() || !sync_node_) return;
    sync::WireWriter w;
    w.u64(f.entity_guid);
    w.u64(f.key_hash);
    w.u8(f.kind);
    if (f.kind == 1) {
        w.u8(f.bool_val);
    } else if (f.kind == 2) {
        w.f64(f.double_val);
    } else if (f.kind == 3) {
        w.str(f.str_val);
    }
    w.str(f.key_name);
    const sync::Bytes pkt = sync::FramePacket(sync::kPktEntityFact, sync_node_->WorldEpoch(), w.b);
    if (active_role_ == net::TransportRole::Client) {
        if (welcome_received_) {
            transport_->Send(net::kHostPeerId, net::kChannelControlAndStory, net::SendMode::Reliable, pkt.data(), pkt.size());
        }
    } else if (active_role_ == net::TransportRole::Host) {
        for (uint32_t pid : transport_->ConnectedPeers()) {
            if (pid != excludePeer) {
                transport_->Send(pid, net::kChannelControlAndStory, net::SendMode::Reliable, pkt.data(), pkt.size());
            }
        }
    }
}

void NetworkSession::SendEntityFactSnapshotLocked(uint32_t toPeer) {
    if (!transport_ || !transport_->IsActive() || !sync_node_ || synced_entity_facts_.empty()) return;
    // Chunk snapshots to 64 facts per reliable packet so large late-campaign worlds stay well within MTU/limits
    std::vector<const SyncedEntityFact*> all;
    all.reserve(std::min<size_t>(synced_entity_facts_.size(), 2048));
    for (const auto& kv : synced_entity_facts_) {
        if (all.size() >= 2048) break;
        all.push_back(&kv.second);
    }
    constexpr size_t kChunk = 64;
    for (size_t off = 0; off < all.size(); off += kChunk) {
        const size_t n = std::min(kChunk, all.size() - off);
        sync::WireWriter w;
        w.u32(static_cast<uint32_t>(n));
        for (size_t i = 0; i < n; ++i) {
            const auto& f = *all[off + i];
            w.u64(f.entity_guid);
            w.u64(f.key_hash);
            w.u8(f.kind);
            if (f.kind == 1) {
                w.u8(f.bool_val);
            } else if (f.kind == 2) {
                w.f64(f.double_val);
            } else if (f.kind == 3) {
                w.str(f.str_val);
            }
            w.str(f.key_name);
        }
        const sync::Bytes pkt = sync::FramePacket(sync::kPktEntityFactSnap, sync_node_->WorldEpoch(), w.b);
        transport_->Send(toPeer, net::kChannelControlAndStory, net::SendMode::Reliable, pkt.data(), pkt.size());
    }
}

void NetworkSession::HarvestExistingWorldFactsLocked(size_t& outGlobalAdded, size_t& outEntityAdded) {
    outGlobalAdded = 0;
    outEntityAdded = 0;
    if (!sync_node_) return;
    auto& nl = GetNorthlightLua();
    std::vector<HarvestedFact> raw;
    if (nl.HarvestContainerFacts(raw, 8192) == 0) return;

    for (const auto& hf : raw) {
        if (hf.entity_guid == 0) {
            if (hf.key_name.empty()) continue;
            if (!ShouldHookCaptureFactKey(hf.key_name.c_str(), 0)) continue;
            const uint64_t kh = sync::HashString64(hf.key_name);
            if (sync_node_->FactFilter().IsLocalOnlyFact(hf.key_name, kh)) continue;
            sync::FactValue fv{};
            if (hf.kind == 1) {
                fv.kind = sync::FactKind::Bool;
                fv.int_val = hf.bool_val ? 1 : 0;
            } else if (hf.kind == 2) {
                const double r = std::round(hf.double_val);
                if (std::fabs(hf.double_val - r) < 1e-6 && hf.double_val >= -9007199254740992.0 && hf.double_val <= 9007199254740992.0) {
                    fv.kind = sync::FactKind::Int;
                    fv.int_val = static_cast<int64_t>(r);
                    fv.float_val = hf.double_val;
                } else {
                    fv.kind = sync::FactKind::Float;
                    fv.float_val = hf.double_val;
                    fv.int_val = static_cast<int64_t>(r);
                }
            } else if (hf.kind == 3) {
                fv.kind = sync::FactKind::String;
                fv.str_val = hf.str_val;
            } else {
                continue;
            }
            if (sync_node_->ActionSetGlobalFact(hf.key_name, kh, fv)) {
                applied_engine_facts_[kh] = fv;
                ++outGlobalAdded;
                ++harvested_global_facts_;
            }
        } else {
            if (!ShouldSyncEntityFactKey(hf.key_name.empty() ? nullptr : hf.key_name.c_str(), 0)) continue;
            SyncedEntityFact ef{};
            ef.entity_guid = hf.entity_guid;
            ef.key_hash = hf.key_hash;
            ef.kind = hf.kind;
            ef.bool_val = hf.bool_val;
            ef.double_val = hf.double_val;
            ef.str_val = hf.str_val;
            ef.key_name = hf.key_name;
            const auto key = std::make_pair(ef.entity_guid, ef.key_hash);
            auto it = synced_entity_facts_.find(key);
            if (it == synced_entity_facts_.end() || !it->second.SameValue(ef)) {
                synced_entity_facts_[key] = std::move(ef);
                ++outEntityAdded;
                ++harvested_entity_facts_;
            }
        }
    }
}

bool NetworkSession::SetEntityFactDirect(
    uint64_t entityGuid,
    const std::string& keyName,
    uint8_t valueKind,
    uint8_t boolVal,
    double doubleVal,
    const std::string& strVal,
    std::string& outErr
) {
    std::lock_guard<std::mutex> lock(mu_);
    auto& nl = GetNorthlightLua();
    if (entityGuid == 0 || keyName.empty()) {
        outErr = "invalid entity guid or key";
        return false;
    }
    const uint64_t kh = nl.ComputeEngineStringHash(keyName.c_str(), keyName.size());
    if (kh == 0) {
        outErr = "hash computation failed";
        return false;
    }
    ScopedAtomicDepth guard(applying_remote_fact_depth_);
    if (!nl.ApplyEntityFactDirect(entityGuid, kh, valueKind, boolVal, doubleVal, strVal)) {
        outErr = "ApplyEntityFactDirect failed";
        return false;
    }
    SyncedEntityFact ef{};
    ef.entity_guid = entityGuid;
    ef.key_hash = kh;
    ef.kind = valueKind;
    ef.bool_val = boolVal;
    ef.double_val = doubleVal;
    ef.str_val = strVal;
    ef.key_name = keyName;
    synced_entity_facts_[{entityGuid, kh}] = ef;
    ++entity_facts_captured_;
    last_entity_fact_key_ = keyName;
    SendEntityFactPacketLocked(ef);
    return true;
}

std::string NetworkSession::HarvestWorldFactsJson() {
    std::lock_guard<std::mutex> lock(mu_);
    size_t gAdded = 0, eAdded = 0;
    HarvestExistingWorldFactsLocked(gAdded, eAdded);
    const uint64_t nowMs = ::GetTickCount64();
    if (sync_node_) {
        sync_node_->PumpStreams(nowMs);
    }
    if (transport_ && transport_->IsActive() && active_role_ == net::TransportRole::Host) {
        for (uint32_t pid : transport_->ConnectedPeers()) {
            SendEntityFactSnapshotLocked(pid);
        }
    }
    nlohmann::json j = {
        {"cmd", "coop.harvest_facts"},
        {"ok", true},
        {"global_added", gAdded},
        {"entity_added", eAdded},
        {"total_global_facts", sync_node_ ? sync_node_->GlobalFacts().size() : 0},
        {"total_entity_facts", synced_entity_facts_.size()},
        {"harvested_global_facts", harvested_global_facts_},
        {"harvested_entity_facts", harvested_entity_facts_},
    };
    return j.dump();
}

void NetworkSession::EnqueueCapturedFact(
    const char* key,
    uint8_t valueKind,
    const char* valueText,
    uint8_t fromLua
) {
    if (IsActivelyStreamingLevel()) {
        return;
    }
    if (applying_remote_fact_depth_.load(std::memory_order_acquire) > 0) {
        reentrant_hook_drops_.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    if (mut_skip_fact_capture_.load(std::memory_order_relaxed)) {
        return;
    }
    if (!ShouldHookCaptureFactKey(key, fromLua)) {
        return;
    }

    sync::FactValue fv{};
    if (valueKind == 1) {
        fv.kind = sync::FactKind::Bool;
        fv.int_val = (valueText && (std::strcmp(valueText, "true") == 0 || std::strcmp(valueText, "1") == 0)) ? 1 : 0;
    } else if (valueKind == 2) {
        const double d = valueText ? std::strtod(valueText, nullptr) : 0.0;
        const double rounded = std::round(d);
        if (std::fabs(d - rounded) < 1e-6 && d >= -9007199254740992.0 && d <= 9007199254740992.0) {
            fv.kind = sync::FactKind::Int;
            fv.int_val = static_cast<int64_t>(rounded);
            fv.float_val = d;
        } else {
            fv.kind = sync::FactKind::Float;
            fv.float_val = d;
            fv.int_val = static_cast<int64_t>(rounded);
        }
    } else if (valueKind == 3) {
        fv.kind = sync::FactKind::String;
        fv.str_val = valueText ? valueText : "";
    } else {
        return;
    }

    std::lock_guard<std::mutex> qlock(captured_fact_mu_);
    if (captured_fact_queue_.size() < 256) {
        captured_fact_queue_.push_back(CapturedFactItem{key, std::move(fv)});
    }
}

void NetworkSession::DrainCapturedFactsLocked() {
    std::vector<CapturedFactItem> items;
    {
        std::lock_guard<std::mutex> qlock(captured_fact_mu_);
        items.swap(captured_fact_queue_);
    }
    if (sync_node_ && !items.empty()) {
        bool anyCommitted = false;
        for (const auto& item : items) {
            const uint64_t keyHash = sync::HashString64(item.key);
            if (sync_node_->FactFilter().IsLocalOnlyFact(item.key, keyHash)) {
                sync_node_->ActionSetGlobalFact(item.key, keyHash, item.val);
                continue;
            }
            if (sync_node_->ActionSetGlobalFact(item.key, keyHash, item.val)) {
                applied_engine_facts_[keyHash] = item.val;
                ++engine_facts_captured_;
                last_captured_fact_ = item.key;
                anyCommitted = true;
            }
        }
        if (anyCommitted) {
            sync_node_->PumpStreams(::GetTickCount64());
        }
    }

    std::vector<CapturedEntityFactItem> entItems;
    {
        std::lock_guard<std::mutex> elock(captured_entity_fact_mu_);
        entItems.swap(captured_entity_fact_queue_);
    }
    if (!entItems.empty() && transport_ && transport_->IsActive() && sync_node_) {
        for (auto& ei : entItems) {
            const auto key = std::make_pair(ei.fact.entity_guid, ei.fact.key_hash);
            auto it = synced_entity_facts_.find(key);
            if (it != synced_entity_facts_.end() && it->second.SameValue(ei.fact)) {
                continue;
            }
            synced_entity_facts_[key] = ei.fact;
            ++entity_facts_captured_;
            if (!ei.fact.key_name.empty()) {
                last_entity_fact_key_ = ei.fact.key_name;
            }
            SendEntityFactPacketLocked(ei.fact);
        }
    }
}

void NetworkSession::TickInGameWorldLocked(uint64_t nowMs) {
    auto& nl = GetNorthlightLua();
    if (!nl.IsOnMainThread() || !nl.InGameControllerActive() || !nl.HasLiveVm()) {
        if (!nl.InGameControllerActive()) {
            nl.ClearCharacterSpaceHomes();
        }
        puppet_state_.in_world = false;
        client_in_world_since_ms_ = 0;
        in_world_ready_load_epoch_.store(UINT64_MAX, std::memory_order_release);
        return;
    }

    // While the engine is actively streaming level assets (nl_game_loading() == true), skip the
    // heavy 25Hz puppet/enemy/HUD Luau eval so loading stays at full native speed!
    if (puppet_state_.loading && nowMs < next_loading_poll_ms_) {
        return;
    }
    if (puppet_state_.loading) {
        next_loading_poll_ms_ = nowMs + 500;
    }

    // Check if world_epoch advanced on Client (level transition / host load)
    if (sync_node_ && sync_node_->WorldEpoch() != last_seen_world_epoch_) {
        const uint32_t prevEp = last_seen_world_epoch_;
        last_seen_world_epoch_ = sync_node_->WorldEpoch();
        applied_engine_facts_.clear();
        applied_entity_facts_.clear();
        if (prevEp != 0) {
            synced_entity_facts_.clear();
        }
        enemy_bindings_.clear();
        host_world_enemies_.clear();
        recv_host_enemies_.clear();
        client_host_to_local_enemy_.clear();
        client_last_enemy_hp_.clear();
        client_last_enemy_shield_.clear();
        pending_client_enemy_hits_.clear();
        ForceUnbindPuppetInEngineLocked(false);
    }

    // Apply any newly replicated GlobalFacts & EntityFacts into Northlight's FactContainer once the
    // matching episode has finished loading (chunked to 64 facts per Luau eval for fast, hitch-free sync).
    const bool clientOnTargetEpisode =
        (active_role_ != net::TransportRole::Client) ||
        (puppet_state_.in_world &&
         (last_follow_trigger_ms_ == 0 || nowMs >= last_follow_trigger_ms_ + 4500) &&
         (sync_node_ == nullptr || sync_node_->EpisodeName().empty() ||
          puppet_state_.current_episode == sync_node_->EpisodeName()));

    if (sync_node_ && !IsActivelyStreamingLevel() && !puppet_state_.loading && clientOnTargetEpisode) {
        std::vector<std::pair<uint64_t, sync::FactValue>> pendingFacts;
        pendingFacts.reserve(256);
        for (const auto& kv : sync_node_->GlobalFacts()) {
            auto it = applied_engine_facts_.find(kv.first);
            if (it != applied_engine_facts_.end() && it->second == kv.second) {
                continue;
            }
            const std::string fname = sync_node_->FactFilter().LookupName(kv.first);
            if (fname.empty() || fname.rfind("fact_0x", 0) == 0) continue;
            if (sync_node_->FactFilter().IsLocalOnlyFact(fname, kv.first)) continue;
            pendingFacts.push_back(kv);
            if (pendingFacts.size() >= 512) break;
        }
        if (!pendingFacts.empty()) {
            ScopedAtomicDepth hookGuard(applying_remote_fact_depth_);
            sync::ScopedFactApplyGuard filterGuard(sync_node_->FactFilter());
            constexpr size_t kFactBatch = 64;
            for (size_t off = 0; off < pendingFacts.size(); off += kFactBatch) {
                const size_t end = std::min(off + kFactBatch, pendingFacts.size());
                std::string applyFactsLua;
                std::string lastKeyApplied;
                for (size_t i = off; i < end; ++i) {
                    const auto& kv = pendingFacts[i];
                    const std::string fname = sync_node_->FactFilter().LookupName(kv.first);
                    std::string valLiteral;
                    if (kv.second.kind == sync::FactKind::Bool) {
                        valLiteral = (kv.second.int_val != 0) ? "true" : "false";
                    } else if (kv.second.kind == sync::FactKind::Int) {
                        valLiteral = std::to_string(kv.second.int_val);
                    } else if (kv.second.kind == sync::FactKind::Float) {
                        char fbuf[64]{};
                        std::snprintf(fbuf, sizeof(fbuf), "%.6f", kv.second.float_val);
                        valLiteral = fbuf;
                    } else if (kv.second.kind == sync::FactKind::String) {
                        valLiteral = "\"" + EscapeLuauStr(kv.second.str_val) + "\"";
                    }
                    applyFactsLua += "pcall(nl_global_fact, \"" + EscapeLuauStr(fname) + "\", " + valLiteral + "); ";
                    lastKeyApplied = fname;
                }
                applyFactsLua += "return true";
                std::string outJson, outErr;
                if (nl.EvalLuau(applyFactsLua, outJson, outErr)) {
                    if (pendingFacts.size() >= 10) {
                        last_engine_fact_apply_ms_ = nowMs;
                    }
                    for (size_t i = off; i < end; ++i) {
                        const auto& kv = pendingFacts[i];
                        applied_engine_facts_[kv.first] = kv.second;
                        ++engine_facts_applied_;
                    }
                    if (!lastKeyApplied.empty()) {
                        last_applied_fact_ = lastKeyApplied;
                    }
                }
            }
            // Clear any queued hook items that slipped in during eval
            std::lock_guard<std::mutex> qlock(captured_fact_mu_);
            captured_fact_queue_.clear();
        }

        // Apply any pending replicated EntityFacts into Northlight's active in-world FactContainer
        if (!synced_entity_facts_.empty() && !IsActivelyStreamingLevel()) {
            ScopedAtomicDepth hookGuard(applying_remote_fact_depth_);
            for (const auto& kv : synced_entity_facts_) {
                auto ait = applied_entity_facts_.find(kv.first);
                if (ait != applied_entity_facts_.end() && ait->second.SameValue(kv.second)) {
                    continue;
                }
                if (nl.ApplyEntityFactDirect(kv.second.entity_guid, kv.second.key_hash, kv.second.kind,
                                             kv.second.bool_val, kv.second.double_val, kv.second.str_val)) {
                    applied_entity_facts_[kv.first] = kv.second;
                    ++entity_facts_applied_;
                    if (!kv.second.key_name.empty()) {
                        last_entity_fact_key_ = kv.second.key_name;
                    }
                }
            }
        }
    }

    const bool sessionActive = (transport_ && transport_->IsActive() && sync_node_);
    uint8_t remoteSlot = (active_role_ == net::TransportRole::Host) ? 1 : 0;
    bool remoteConnected = false;
    uint32_t activeRemoteSlots = 0;
    sync::PuppetPose remotePose{};
    bool hasRemotePose = false;
    if (sessionActive) {
        if (active_role_ == net::TransportRole::Host) {
            uint64_t bestRecvMs = 0;
            for (int s = 1; s < 4; ++s) {
                if (sync_node_->IsPeerConnected(s)) {
                    remoteConnected = true;
                    sync::PuppetPose cand{};
                    if (!sync_node_->BarrierActive() && sync_node_->SampleRemotePuppetPose(static_cast<uint8_t>(s), nowMs, cand)) {
                        ++activeRemoteSlots;
                        const auto* interp = sync_node_->GetInterpolator(static_cast<uint8_t>(s));
                        const uint64_t rMs = interp ? interp->LatestRecvTimeMs() : 0;
                        if (!hasRemotePose || rMs >= bestRecvMs) {
                            hasRemotePose = true;
                            bestRecvMs = rMs;
                            remoteSlot = static_cast<uint8_t>(s);
                            remotePose = cand;
                        }
                    }
                }
            }
        } else if (active_role_ == net::TransportRole::Client) {
            remoteConnected = welcome_received_ && !transport_->ConnectedPeers().empty();
            if (remoteConnected && !sync_node_->BarrierActive()) {
                if (sync_node_->SampleRemotePuppetPose(0, nowMs, remotePose)) {
                    hasRemotePose = true;
                    remoteSlot = 0;
                    ++activeRemoteSlots;
                }
                for (int s = 1; s < 4; ++s) {
                    if (s == sync_node_->Id()) continue;
                    sync::PuppetPose extra{};
                    if (sync_node_->SampleRemotePuppetPose(static_cast<uint8_t>(s), nowMs, extra)) {
                        ++activeRemoteSlots;
                    }
                }
            }
        }
    }
    puppet_state_.active_remote_slots = activeRemoteSlots;

    const bool isClient = (active_role_ == net::TransportRole::Client);
    const bool skipPuppetTransform = mut_skip_puppet_transform_.load(std::memory_order_relaxed);
    const bool skipCombatApply = mut_skip_combat_apply_.load(std::memory_order_relaxed);

    // Build combat actors table literal for Luau (only 3D in-game combat actors tagged with ident >= 0xC000)
    std::string actorsLuaTable = "{";
    uint32_t nextPoolSlot = 1;
    for (const auto& kv : enemy_bindings_) {
        if (kv.second.pool_slot >= nextPoolSlot) {
            nextPoolSlot = kv.second.pool_slot + 1;
        }
    }
    if (sync_node_) {
        for (const auto& kv : sync_node_->Entities()) {
            const auto& ent = kv.second;
            if (ent.type != sync::kEntActor || ent.ident < 0xC000u) continue;
            auto& b = enemy_bindings_[ent.net_id];
            if (b.pool_slot == 0) {
                b.net_id = ent.net_id;
                b.pool_slot = ((nextPoolSlot - 1) % 3) + 1;
                ++nextPoolSlot;
            }
            if (!ent.dead) {
                b.death_applied = false;
            }
            if (!skipCombatApply && b.engine_bound && !b.engine_ptr.empty()) {
                const uint64_t eh = ParseEntityHandleHex(b.engine_ptr);
                const float normHp = ent.dead ? 0.0f : (static_cast<float>(ent.hp) / 1000.0f);
                nl.SetEntityHealthNormalized(eh, normHp);
            }
            const bool applyDeathNow = ent.dead && !b.death_applied;
            char abuf[256]{};
            std::snprintf(
                abuf, sizeof(abuf),
                "{id=%u,slot=%u,wx=%.2f,wy=%.2f,wz=%.2f,hp=%d,shield=%d,dead=%s,apply_death=%s},",
                ent.net_id,
                b.pool_slot,
                static_cast<double>(ent.x) * 0.1,
                static_cast<double>(puppet_state_.local_y),
                static_cast<double>(ent.y) * 0.1,
                ent.hp,
                ent.darkness_shield,
                ent.dead ? "true" : "false",
                applyDeathNow ? "true" : "false");
            actorsLuaTable += abuf;
        }
    }
    actorsLuaTable += "}";

    const bool doBindPuppet = hasRemotePose && !puppet_state_.puppet_bound;
    const bool doUnbindPuppet = !hasRemotePose && puppet_state_.puppet_bound;
    // In real aw2_coop.ini campaign co-op (auto_config_applied_ == true), keep spawning_system/enabled = true
    // on Client so Northlight spawns the exact same deterministic Taken/Shadow/Boss encounters on both peers
    // (matched 1:1 by GlobalID with Host authority over HP/shield/position/death). Keep suppression only for
    // manual synthetic-actor test sessions (!auto_config_applied_).
    const bool doDisableGuestSpawner = isClient && !auto_config_applied_ && !puppet_state_.guest_spawner_disabled;

    if (hasRemotePose) {
        has_received_remote_pose_ever_ = true;
    }
    if (doBindPuppet && !announced_partner_connected_) {
        announced_partner_connected_ = true;
        if (pending_hud_banner_.empty()) {
            pending_hud_banner_ = (active_role_ == net::TransportRole::Host)
                ? "Co-op Partner Joined Your World!"
                : "Connected to Co-op Host!";
        }
    } else if (doUnbindPuppet && announced_partner_connected_) {
        announced_partner_connected_ = false;
        if (pending_hud_banner_.empty()) {
            pending_hud_banner_ = "Co-op Partner Disconnected";
        }
    }

    // Compute exact horizontal forward vector from remote quaternion (Northlight Y-up left-handed)
    float rfx = 2.0f * (remotePose.qx * remotePose.qz + remotePose.qw * remotePose.qy);
    float rfz = 1.0f - 2.0f * (remotePose.qx * remotePose.qx + remotePose.qy * remotePose.qy);
    const float rflen = std::sqrt(rfx * rfx + rfz * rfz);
    if (rflen < 1e-4f) {
        rfx = 0.0f;
        rfz = 1.0f;
    } else {
        rfx /= rflen;
        rfz /= rflen;
    }

    float partnerDist = 0.0f;
    if (hasRemotePose) {
        const float ddx = remotePose.x - puppet_state_.local_x;
        const float ddy = remotePose.y - puppet_state_.local_y;
        const float ddz = remotePose.z - puppet_state_.local_z;
        partnerDist = std::sqrt(ddx * ddx + ddy * ddy + ddz * ddz);
    }

    std::string hudBanner = pending_hud_banner_;
    if (!hudBanner.empty()) {
        overlay_banner_text_ = hudBanner;
        overlay_banner_until_ms_ = ::GetTickCount64() + 4500ULL;
    }
    pending_hud_banner_.clear();

    const bool remoteInCharSpace = hasRemotePose && ((remotePose.archetype_id & 0x8000u) != 0);
    const uint16_t remoteArchBase = static_cast<uint16_t>(remotePose.archetype_id & 0x00FFu);
    const uint32_t remoteOutfitCode = hasRemotePose ? ((static_cast<uint32_t>(remotePose.archetype_id) >> 8) & 0x7Fu) : 0u;
    const int remoteOutfitExplicit = (remoteOutfitCode > 0u) ? static_cast<int>(remoteOutfitCode - 1u) : -1;
    remote_outfit_received_ = remoteOutfitExplicit;

    const bool localIsWake = (puppet_state_.local_avatar == "wake" || puppet_state_.local_avatar == "non_persistent_wake");
    const int desiredLocalOutfit = localIsWake ? local_alan_outfit_ : local_saga_outfit_;
    const bool applyLocalOutfitNow = (desiredLocalOutfit >= 0) && (desiredLocalOutfit != last_applied_local_outfit_);

    // Effective partner outfit: if partner selected an explicit outfit preset, always use it!
    // If partner left outfit at Story Default (-1) in Same-Protagonist mode, default to a contrasting DLC preset
    // (Saga #1 = Crimson Windbreaker, Alan #1 = Celebrity Suit) so both players are immediately visually distinct!
    int desiredRemoteOutfit = remoteOutfitExplicit;
    if (desiredRemoteOutfit < 0) {
        if (partner_match_protagonist_) {
            desiredRemoteOutfit = 1;
        } else {
            desiredRemoteOutfit = 0;
        }
    }
    const bool applyRemoteOutfitNow = hasRemotePose && (doBindPuppet || (desiredRemoteOutfit != last_applied_remote_outfit_));

    auto resolveOutfitPreset = [](bool isWake, int preset, int& outIdx, const char*& outMat) {
        outMat = "default";
        if (isWake) {
            switch (preset) {
                case 0: outIdx = 0; outMat = "default"; break;               // Dark Place Tweed Suit
                case 1: outIdx = 0; outMat = "digitaldeluxe_default"; break; // Celebrity Suit (Deluxe)
                case 2: outIdx = 7; outMat = "default"; break;               // AW1 Classic Jacket & Hoodie
                case 3: outIdx = 3; outMat = "default"; break;               // Clean Suit (No Satchel)
                case 4: outIdx = 3; outMat = "digitaldeluxe_default"; break; // Celebrity Suit (No Satchel)
                case 5: outIdx = 8; outMat = "default"; break;               // AW1 Classic Jacket (No Satchel)
                default: outIdx = (preset >= 0 && preset <= 10) ? preset : 0; break;
            }
        } else {
            switch (preset) {
                case 0: outIdx = 0; outMat = "default"; break;               // FBI Jacket (Default)
                case 1: outIdx = 3; outMat = "default"; break;               // Crimson Windbreaker (Deluxe)
                case 2: outIdx = 1; outMat = "default"; break;               // Rain Parka (Olive Coat)
                case 3: outIdx = 0; outMat = "ohdeerdiner_default"; break;   // FBI Jacket + Oh Deer Diner Sweater
                case 4: outIdx = 3; outMat = "ohdeerdiner_default"; break;   // Crimson Windbreaker + Diner Sweater
                case 5: outIdx = 1; outMat = "ohdeerdiner_default"; break;   // Rain Parka + Oh Deer Diner Sweater
                case 6: outIdx = 2; outMat = "default"; break;               // Mind Place Knit Sweater
                case 7: outIdx = 2; outMat = "ohdeerdiner_default"; break;   // Oh Deer Diner Sweater (No Jacket)
                default: outIdx = (preset >= 0 && preset <= 4) ? preset : 0; break;
            }
        }
    };

    int locOutfitEngineIdx = -1;
    const char* locOutfitMat = "default";
    if (desiredLocalOutfit >= 0) {
        resolveOutfitPreset(localIsWake, desiredLocalOutfit, locOutfitEngineIdx, locOutfitMat);
    }
    const bool remotePuppetIsWake = partner_match_protagonist_ ? localIsWake : !localIsWake;
    int remOutfitEngineIdx = 0;
    const char* remOutfitMat = "default";
    resolveOutfitPreset(remotePuppetIsWake, desiredRemoteOutfit, remOutfitEngineIdx, remOutfitMat);

    const bool remoteWep = hasRemotePose && ((remotePose.weapon_id & 0x0FFFu) > 0);
    const bool remoteAimFlag = hasRemotePose && ((remotePose.weapon_id & 0x1000u) != 0);
    const bool remoteCrouchFlag = hasRemotePose && ((remotePose.weapon_id & 0x2000u) != 0);
    const bool remoteSprintFlag = hasRemotePose && ((remotePose.weapon_id & 0x4000u) != 0);
    const bool remoteFlashBoost = hasRemotePose && (((remotePose.weapon_id & 0x8000u) != 0) || remotePose.flashlight_boost);
    const float remoteAim = hasRemotePose ? std::max(remotePose.aim_weight, remoteAimFlag ? 1.0f : 0.0f) : 0.0f;
    const bool fireCue = pending_remote_fire_cue_;
    pending_remote_fire_cue_ = false;

    NorthlightLua::CharacterSpaceHomeTransform hSaga{}, hWake{};
    nl.GetCharacterSpaceHome(false, hSaga);
    nl.GetCharacterSpaceHome(true, hWake);

    bool useEcsLoco = false;
    if (!doBindPuppet && !skipPuppetTransform && hasRemotePose &&
        !puppet_state_.local_in_character_space && !puppet_state_.puppet_ptr.empty()) {
        const uint64_t prevPupGuid = ParseEntityHandleHex(puppet_state_.puppet_ptr);
        NorthlightLua::MovementComponentsSnapshot psnap{};
        if (prevPupGuid != 0 && nl.InspectMovementComponents(prevPupGuid, psnap) &&
            psnap.valid && psnap.has_player_input && psnap.has_loco_outputs && psnap.has_char_ctrl) {
            useEcsLoco = true;
        }
    }
    const bool forceUnstuckNow = force_unstuck_tp_;
    force_unstuck_tp_ = false;
    puppet_ecs_driving_ = useEcsLoco;

    char hudLine[240]{};
    const char* roleTag = (active_role_ == net::TransportRole::Host) ? "HOST" : "CLIENT";
    const char* partnerRole = (active_role_ == net::TransportRole::Host) ? "P2" : "P1";
    const char* partnerHero = partner_match_protagonist_
        ? (localIsWake ? "ALAN" : "SAGA")
        : (localIsWake ? "SAGA" : "ALAN");
    const char* csTag = remoteInCharSpace
        ? ((remoteArchBase == 1) ? " [Writer's Room]" : " [Mind Place]")
        : "";
    if (hasRemotePose) {
        std::snprintf(hudLine, sizeof(hudLine),
                      "AW2 CO-OP [%s] %s | %s: %s%s (%.1fm) | [F7] Warp [F9] Debug",
                      roleTag, puppet_state_.current_episode.c_str(), partnerRole, partnerHero, csTag, partnerDist);
    } else if (sessionActive) {
        std::snprintf(hudLine, sizeof(hudLine),
                      "AW2 CO-OP [%s] %s | %s | [F9] Debug",
                      roleTag, puppet_state_.current_episode.c_str(),
                      remoteConnected ? "Partner Syncing..." : "Waiting for Partner...");
    }

    char nameplate[112]{};
    std::snprintf(nameplate, sizeof(nameplate), "%s: %s%s (%.1fm)", partnerRole, partnerHero, csTag, partnerDist);

    const bool doSnapClientToHost =
        isClient && pending_snap_to_host_ && hasRemotePose &&
        !remoteInCharSpace && !puppet_state_.local_in_character_space &&
        !nl.IsLoadingLevel() &&
        (last_follow_trigger_ms_ == 0 || nowMs >= last_follow_trigger_ms_ + 5000) &&
        (sync_node_->EpisodeName().empty() || puppet_state_.current_episode == sync_node_->EpisodeName());

    char poseArgs[2048]{};
    std::snprintf(
        poseArgs, sizeof(poseArgs),
        "local has_remote = %s; local do_bind = %s; local do_unbind = %s; "
        "local use_ecs_loco = %s; local force_unstuck_tp = %s; "
        "local rx, ry, rz = %.3f, %.3f, %.3f; local rfx, rfz = %.4f, %.4f; local rspeed = %.2f; "
        "local rarch = %u; local rwep = %.1f; local rflash = %.1f; local rflash_b = %s; "
        "local raim = %.2f; local fire_cue = %s; "
        "local skip_pup = %s; local skip_combat = %s; local disable_spawner = %s; "
        "local draw_hud = %s; local hud_line = \"%s\"; local nameplate = \"%s\"; "
        "local hud_banner = \"%s\"; local snap_to_host = %s; "
        "local match_protag = %s; local apply_loc_outfit = %s; local loc_outfit = %d; local loc_mat = \"%s\"; "
        "local apply_rem_outfit = %s; local rem_outfit = %d; local rem_mat = \"%s\"; "
        "local need_cs_saga_home = %s; local need_cs_wake_home = %s; "
        "local restore_cs_saga = %s; local csh_sx, csh_sy, csh_sz = %.3f, %.3f, %.3f; "
        "local csh_sqx, csh_sqy, csh_sqz, csh_sqw = %.5f, %.5f, %.5f, %.5f; "
        "local restore_cs_wake = %s; local csh_wx, csh_wy, csh_wz = %.3f, %.3f, %.3f; "
        "local csh_wqx, csh_wqy, csh_wqz, csh_wqw = %.5f, %.5f, %.5f, %.5f; ",
        hasRemotePose ? "true" : "false",
        doBindPuppet ? "true" : "false",
        doUnbindPuppet ? "true" : "false",
        useEcsLoco ? "true" : "false",
        forceUnstuckNow ? "true" : "false",
        remotePose.x, remotePose.y, remotePose.z,
        rfx, rfz, remoteInCharSpace ? 0.0f : remotePose.speed,
        static_cast<unsigned>(remoteArchBase),
        remoteWep ? 1.0 : 0.0,
        remoteFlashBoost ? 1.0 : 0.0,
        remoteFlashBoost ? "true" : "false",
        remoteAim,
        fireCue ? "true" : "false",
        skipPuppetTransform ? "true" : "false",
        skipCombatApply ? "true" : "false",
        doDisableGuestSpawner ? "true" : "false",
        (hud_overlay_enabled_ && sessionActive) ? "true" : "false",
        EscapeLuauStr(hudLine).c_str(),
        EscapeLuauStr(nameplate).c_str(),
        EscapeLuauStr(hudBanner).c_str(),
        doSnapClientToHost ? "true" : "false",
        partner_match_protagonist_ ? "true" : "false",
        applyLocalOutfitNow ? "true" : "false",
        locOutfitEngineIdx,
        locOutfitMat,
        applyRemoteOutfitNow ? "true" : "false",
        remOutfitEngineIdx,
        remOutfitMat,
        (!hSaga.valid) ? "true" : "false",
        (!hWake.valid) ? "true" : "false",
        (hSaga.valid && hSaga.moved_out) ? "true" : "false",
        hSaga.x, hSaga.y, hSaga.z, hSaga.qx, hSaga.qy, hSaga.qz, hSaga.qw,
        (hWake.valid && hWake.moved_out) ? "true" : "false",
        hWake.x, hWake.y, hWake.z, hWake.qx, hWake.qy, hWake.qz, hWake.qw);

    std::string script = poseArgs;
    script += "local sync_actors = " + actorsLuaTable + "; ";
    script +=
        "local bf = require('bigfish'); "
        "local ld = nl_game_loading(); "
        "local p = nl_player(); "
        "if ld or p == nil then "
        "  return {in_world = false, loading = ld}; "
        "end; "
        "if disable_spawner then "
        "  pcall(nl_global_fact, 'spawning_system/enabled', false); "
        "end; "
        "if #hud_banner > 0 then "
        "  pcall(bf.hud_show_text, hud_banner, 4.0, 'top_center'); "
        "end; "
        "local av = bf.avatar_id() or bf.hero_id() or 'saga'; "
        "local cs_pos = ''; local ok_csp, cspv = pcall(nl_global_fact, 'character_space/player_position'); if ok_csp and type(cspv) == 'string' then cs_pos = cspv end; "
        "local cs_in = false; local ok_csi, csiv = pcall(nl_global_fact, 'character_space/in_character_space'); if ok_csi and csiv == true then cs_in = true end; "
        "local cs_tr = ''; local ok_cst, cstv = pcall(nl_global_fact, 'character_space/transition_status'); if ok_cst and type(cstv) == 'string' then cs_tr = cstv end; "
        "local in_cs = cs_in or (cs_pos == 'inside') or (string.find(av, '_character_space', 1, true) ~= nil); "
        "local entering_cs = in_cs or (cs_tr == 'transition_in') or (cs_tr == 'transition_out'); "
        "local cs_saga_ent = bf.character_space_player('saga'); "
        "local cs_wake_ent = bf.character_space_player('wake'); "
        "local cs_saga_init = (need_cs_saga_home and cs_saga_ent ~= nil) and {ptr=tostring(cs_saga_ent), pos=nl_world_position(cs_saga_ent), rot=nl_world_rotation(cs_saga_ent)} or nil; "
        "local cs_wake_init = (need_cs_wake_home and cs_wake_ent ~= nil) and {ptr=tostring(cs_wake_ent), pos=nl_world_position(cs_wake_ent), rot=nl_world_rotation(cs_wake_ent)} or nil; "
        "local restored_cs_saga = false; local restored_cs_wake = false; "
        "if entering_cs and restore_cs_saga and cs_saga_ent ~= nil then "
        "  pcall(function() "
        "    pcall(bf.player_outfit, cs_saga_ent, 2); "
        "    pcall(nl_mesh_material_set, cs_saga_ent, 'default'); "
        "    pcall(nl_world_position, cs_saga_ent, vector(csh_sx, csh_sy, csh_sz)); "
        "    pcall(nl_world_rotation, cs_saga_ent, vector(csh_sqx, csh_sqy, csh_sqz, csh_sqw)); "
        "    pcall(nl_teleport, cs_saga_ent); "
        "    pcall(nl_render_reset_temporal_filters); "
        "  end); "
        "  restored_cs_saga = true; "
        "end; "
        "if entering_cs and restore_cs_wake and cs_wake_ent ~= nil then "
        "  pcall(function() "
        "    pcall(bf.player_outfit, cs_wake_ent, 3); "
        "    pcall(nl_mesh_material_set, cs_wake_ent, 'default'); "
        "    pcall(nl_world_position, cs_wake_ent, vector(csh_wx, csh_wy, csh_wz)); "
        "    pcall(nl_world_rotation, cs_wake_ent, vector(csh_wqx, csh_wqy, csh_wqz, csh_wqw)); "
        "    pcall(nl_teleport, cs_wake_ent); "
        "    pcall(nl_render_reset_temporal_filters); "
        "  end); "
        "  restored_cs_wake = true; "
        "end; "
        "if (not entering_cs) and nl_is_hidden(p) then "
        "  pcall(nl_show, p); pcall(nl_mesh_show, p); pcall(bf.hide_player_meshes, p, false); "
        "end; "
        "local ppos = nl_world_position(p); "
        "local prot = nl_world_rotation(p); "
        "local wep = bf.weapon_equipped(p) and 1 or 0; "
        "local flash = bf.flashlight_enabled(p) and true or false; "
        "local wname = nl_game_world() or ''; "
        "local ename = nl_game_episode() or ''; "
        "local last_jp = ''; local ok_jp, jpv = pcall(nl_game_last_jump_point); if ok_jp and type(jpv) == 'string' then last_jp = jpv end; "
        "local m_thread = ''; local ok_mt, mtv = pcall(nl_global_fact, 'missions/active_thread'); if ok_mt and type(mtv) == 'string' then m_thread = mtv end; "
        "local m_ret = -1; local ok_mr, mrv = pcall(nl_global_fact, 'missions/return'); if ok_mr and type(mrv) == 'number' then m_ret = mrv end; "
        "local m_ini = -1; local ok_mi, miv = pcall(nl_global_fact, 'missions/initiation'); if ok_mi and type(miv) == 'number' then m_ini = miv end; "
        "local snapped_now = false; "
        "if snap_to_host and (not entering_cs) then "
        "  local sdx, sdz = rx - ppos.x, rz - ppos.z; "
        "  local sd2 = sdx*sdx + sdz*sdz; "
        "  if sd2 > 16.0 and sd2 < 22500.0 then "
        "    local dst = vector(rx, ry + 0.65, rz); "
        "    local ok_tm = pcall(bf.teleport_with_motion, p, ppos, prot, dst, prot, 'dont_reset_temporal_filters'); "
        "    if not ok_tm then pcall(nl_world_position, p, dst); end; "
        "    pcall(nl_teleport, p); "
        "    ppos = nl_world_position(p); prot = nl_world_rotation(p); "
        "    snapped_now = true; "
        "  end; "
        "end; "
        "if (not entering_cs) and apply_loc_outfit and loc_outfit >= 0 then "
        "  pcall(bf.player_outfit, p, loc_outfit); "
        "  pcall(nl_mesh_material_set, p, loc_mat); "
        "  if av == 'wake' or av == 'non_persistent_wake' then "
        "    pcall(nl_global_fact, 'override_skin/alan/outfit', loc_outfit, 'persistent'); "
        "    pcall(nl_global_fact, 'override_skin/alan/outfit_material_set', loc_mat, 'persistent'); "
        "  else "
        "    pcall(nl_global_fact, 'override_skin/saga/outfit', loc_outfit, 'persistent'); "
        "    pcall(nl_global_fact, 'override_skin/saga/outfit_material_set', loc_mat, 'persistent'); "
        "  end; "
        "end; "
        "local order; "
        "if match_protag then "
        "  if av == 'non_persistent_wake' then "
        "    order = {{'player_avatar_wake', bf.player_avatar('wake')}, {'cs_wake', cs_wake_ent}, {'player_avatar_saga', bf.player_avatar('saga')}}; "
        "  elseif av == 'wake' then "
        "    order = {{'player_avatar_np_wake', bf.player_avatar('non_persistent_wake')}, {'cs_wake', cs_wake_ent}, {'player_avatar_saga', bf.player_avatar('saga')}}; "
        "  else "
        "    order = {{'cs_saga', cs_saga_ent}, {'player_avatar_np_wake', bf.player_avatar('non_persistent_wake')}, {'player_avatar_wake', bf.player_avatar('wake')}}; "
        "  end; "
        "else "
        "  if av == 'non_persistent_wake' or av == 'wake' then "
        "    order = {{'player_avatar_saga', bf.player_avatar('saga')}, {'player_avatar_wake', bf.player_avatar('wake')}, {'player_avatar_np_wake', bf.player_avatar('non_persistent_wake')}}; "
        "  else "
        "    order = {{'player_avatar_np_wake', bf.player_avatar('non_persistent_wake')}, {'player_avatar_wake', bf.player_avatar('wake')}, {'cs_saga', cs_saga_ent}}; "
        "  end; "
        "end; "
        "local pup = nil; local pup_label = ''; "
        "for _, c in ipairs(order) do "
        "  if c[2] ~= nil and c[2] ~= p then pup = c[2]; pup_label = c[1]; break; end; "
        "end; "
        "local npw = bf.player_avatar('non_persistent_wake'); "
        "if (not entering_cs) and npw ~= nil and npw ~= p and npw ~= pup and #sync_actors == 0 then "
        "  pcall(nl_hide, npw); "
        "  pcall(nl_world_position, npw, vector(ppos.x, ppos.y - 50.0, ppos.z)); "
        "  pcall(nl_teleport, npw); "
        "end; "
        "local pup_info = {bound = false}; local did_tp = false; local did_smooth = false; "
        "if has_remote and pup ~= nil and (not entering_cs) then "
        "  if do_bind then "
        "    pcall(nl_game_add_streaming_position_with_meta, pup, 50, 10, 'texture_mesh_lods'); "
        "    pcall(bf.player_status_minimum_player_mode, pup, 'exploration'); "
        "    pcall(bf.player_status_player_mode, pup, 'exploration'); "
        "    pcall(bf.player_outfit, pup, rem_outfit); "
        "    pcall(nl_mesh_material_set, pup, rem_mat); "
        "    pcall(nl_show, pup); "
        "    pcall(nl_mesh_show, pup); "
        "    pcall(nl_mesh_flag, pup, 'dont_render_from_camera', false); "
        "    pcall(bf.hide_player_meshes, pup, false); "
        "    pcall(nl_character_look_at_enable, pup, true); "
        "  elseif apply_rem_outfit then "
        "    pcall(bf.player_outfit, pup, rem_outfit); "
        "    pcall(nl_mesh_material_set, pup, rem_mat); "
        "  end; "
        "  if not skip_pup then "
        "    pcall(nl_show, pup); "
        "    pcall(nl_mesh_show, pup); "
        "    local curp = nl_world_position(pup); "
        "    local render_x, render_y, render_z = rx, ry, rz; "
        "    local pdx, pdz = rx - ppos.x, rz - ppos.z; "
        "    local min_sep_sq = use_ecs_loco and 0.30 or 0.64; "
        "    if (not use_ecs_loco or rspeed < 0.15) and (pdx*pdx + pdz*pdz) < min_sep_sq then "
        "      local pfwd = nl_world_axis_z(p); "
        "      local prt = nl_world_axis_x(p); "
        "      render_x = rx - pfwd.x * 0.55 + prt.x * 0.85; "
        "      render_z = rz - pfwd.z * 0.55 + prt.z * 0.85; "
        "    end; "
        "    local dx, dy, dz = render_x - curp.x, render_y - curp.y, render_z - curp.z; "
        "    local dsq_xz = dx*dx + dz*dz; "
        "    local tp_thresh = use_ecs_loco and 10.24 or 9.0; "
        "    if do_bind or force_unstuck_tp or dsq_xz > tp_thresh or math.abs(dy) > 1.8 or curp.y < (render_y - 1.5) then "
        "      pcall(nl_world_position, pup, vector(render_x, render_y + 0.35, render_z)); "
        "      pcall(nl_look_at_point, pup, vector(render_x + rfx * 5.0, render_y + 1.5, render_z + rfz * 5.0)); "
        "      pcall(nl_teleport, pup); "
        "      did_tp = true; "
        "    elseif not use_ecs_loco then "
        "      if (dsq_xz + dy*dy) > 0.0004 then "
        "        local step_x = curp.x + dx * 0.65; "
        "        local step_y = math.max(render_y + 0.02, curp.y + dy * 0.65); "
        "        local step_z = curp.z + dz * 0.65; "
        "        pcall(nl_world_position, pup, vector(step_x, step_y, step_z)); "
        "        pcall(nl_look_at_point, pup, vector(step_x + rfx * 5.0, step_y + 1.5, step_z + rfz * 5.0)); "
        "        pcall(nl_teleport, pup); "
        "        did_smooth = true; "
        "      else "
        "        pcall(nl_look_at_point, pup, vector(render_x + rfx * 5.0, render_y + 1.5, render_z + rfz * 5.0)); "
        "      end; "
        "    end; "
        "    pcall(bf.flashlight_set_on, pup, rflash_b); "
        "    pcall(nl_anim_param_float, pup, 'inWeaponEquipped', rwep); "
        "    pcall(nl_anim_param_float, pup, 'inFlashlightEquipped', rflash); "
        "    pcall(nl_anim_param_float, pup, 'inFlashlightLeftEquipped', rflash); "
        "    pcall(nl_anim_param_float, pup, 'inAiming', raim); "
        "    if not use_ecs_loco then "
        "      pcall(nl_anim_param_float, pup, 'Speed', rspeed); "
        "      pcall(nl_anim_param_float, pup, 'MoveSpeed', rspeed); "
        "      pcall(nl_anim_param_float, pup, 'twSpeed', rspeed); "
        "      pcall(nl_anim_param_bool, pup, 'inMoving', rspeed > 0.15); "
        "    end; "
        "    if fire_cue then "
        "      pcall(nl_anim_event, pup, 'weapon_fire'); "
        "    end; "
        "    if draw_hud then "
        "      local pnow = nl_world_position(pup); "
        "      pcall(nl_debug_draw_text3, nameplate, vector(pnow.x, pnow.y + 2.15, pnow.z), 4284940134, 0.12, 'center'); "
        "    end; "
        "  end; "
        "  pup_info = { "
        "    bound = true, ptr = tostring(pup), label = pup_label, "
        "    pos = nl_world_position(pup), rot = nl_world_rotation(pup), "
        "    hidden = nl_is_hidden(pup), streaming = true, "
        "    did_tp = did_tp, did_smooth = did_smooth "
        "  }; "
        "elseif do_unbind and pup ~= nil and (not entering_cs) then "
        "  pcall(nl_game_remove_streaming_position, pup); "
        "  pcall(nl_hide, pup); "
        "end; "
        "if draw_hud and #hud_line > 0 then "
        "  pcall(nl_debug_draw_text2, hud_line, vector(0.02, 0.03), 4284940134, 0.12, 'left'); "
        "end; "
        "local enemy_out = {}; "
        "local raw_epool = { "
        "  {'cs_wake', cs_wake_ent}, "
        "  {'cs_saga', cs_saga_ent}, "
        "  {'player_avatar_np_wake', bf.player_avatar('non_persistent_wake')}, "
        "  {'player_avatar_wake', bf.player_avatar('wake')} "
        "}; "
        "local epool = {}; "
        "for _, item in ipairs(raw_epool) do "
        "  if item[2] ~= nil and item[2] ~= p and item[2] ~= pup then table.insert(epool, item); end; "
        "end; "
        "for _, a in ipairs(sync_actors) do "
        "  local item = (#epool > 0) and epool[((a.slot - 1) % #epool) + 1] or nil; "
        "  local eent = item and item[2] or nil; "
        "  local elabel = item and item[1] or ''; "
        "  if eent ~= nil and eent ~= p and eent ~= pup then "
        "    if not skip_combat then "
        "      if not a.dead then "
        "        pcall(nl_show, eent); "
        "        pcall(nl_world_position, eent, vector(a.wx, a.wy, a.wz)); "
        "        pcall(nl_teleport, eent); "
        "        pcall(bf.darkness_shield_enabled, eent, a.shield > 0); "
        "        local chp = bf.health(eent) or 0; "
        "        if a.hp > chp + 0.1 then pcall(bf.health_add, eent, a.hp - chp); "
        "        elseif chp > a.hp + 0.1 then pcall(bf.health_remove, eent, chp - a.hp); end; "
        "      elseif a.apply_death then "
        "        local chp = bf.health(eent) or 0; "
        "        if chp > 0 then pcall(bf.health_remove, eent, chp); end; "
        "        pcall(nl_hide, eent); "
        "      end; "
        "    end; "
        "    table.insert(enemy_out, { "
        "      id = a.id, ptr = tostring(eent), label = elabel, "
        "      pos = nl_world_position(eent), hp = bf.health(eent) or 0, "
        "      hidden = nl_is_hidden(eent), applied_death = a.apply_death and (not skip_combat) "
        "    }); "
        "  end; "
        "end; "
        "return { "
        "  in_world = true, loading = false, world = wname, episode = ename, last_jp = last_jp, "
        "  m_thread = m_thread, m_ret = m_ret, m_ini = m_ini, snapped_now = snapped_now, "
        "  player_ptr = tostring(p), avatar = av, in_cs = in_cs, entering_cs = entering_cs, "
        "  cs_transition = cs_tr, "
        "  restored_cs_saga = restored_cs_saga, restored_cs_wake = restored_cs_wake, "
        "  cs_saga_init = cs_saga_init, cs_wake_init = cs_wake_init, "
        "  pos = ppos, rot = prot, "
        "  wep = wep, flash = flash, spawner_disabled = disable_spawner, "
        "  puppet = pup_info, enemies = enemy_out "
        "}";

    const uint64_t loadEpochBeforeEval = nl.LevelEventsTotal();
    std::string outJson, outErr;
    ScopedAtomicDepth hookGuard(applying_remote_fact_depth_);
    if (!nl.EvalLuau(script, outJson, outErr)) {
        puppet_state_.last_eval_error = outErr;
        return;
    }
    puppet_state_.last_eval_error.clear();

    const auto res = nlohmann::json::parse(outJson, nullptr, false);
    if (!res.is_object()) return;

    puppet_state_.in_world = res.value("in_world", false);
    puppet_state_.loading = res.value("loading", false);
    if (puppet_state_.in_world && !puppet_state_.loading && nl.LevelEventsTotal() == loadEpochBeforeEval) {
        in_world_ready_load_epoch_.store(loadEpochBeforeEval, std::memory_order_release);
        if (client_in_world_since_ms_ == 0) {
            client_in_world_since_ms_ = nowMs;
        }
    } else {
        in_world_ready_load_epoch_.store(UINT64_MAX, std::memory_order_release);
        client_in_world_since_ms_ = 0;
    }
    if (doUnbindPuppet) {
        ++puppet_state_.disconnect_cleanups;
    }
    if (doDisableGuestSpawner && puppet_state_.in_world) {
        puppet_state_.guest_spawner_disabled = true;
    }

    if (!puppet_state_.in_world) {
        puppet_state_.puppet_bound = false;
        puppet_state_.puppet_ptr.clear();
        puppet_state_.puppet_label.clear();
        puppet_state_.puppet_hidden = true;
        puppet_state_.streaming_registered = false;
        return;
    }

    const std::string prevLocalPtr = puppet_state_.local_player_ptr;
    puppet_state_.current_world = res.value("world", "");
    puppet_state_.current_episode = res.value("episode", "");
    if (active_role_ == net::TransportRole::Client && !puppet_state_.current_episode.empty() &&
        puppet_state_.current_episode != last_client_applied_episode_) {
        last_client_applied_episode_ = puppet_state_.current_episode;
        applied_engine_facts_.clear();
        applied_entity_facts_.clear();
    }
    puppet_state_.local_player_ptr = res.value("player_ptr", "");
    puppet_state_.local_avatar = res.value("avatar", "saga");
    const bool localInCharSpace = res.value("in_cs", false);
    const std::string csTransition = res.value("cs_transition", "");
    bool enteringCharSpace = res.value("entering_cs", localInCharSpace);
    // A stuck transition_out must never freeze co-op forever. After 8s, treat it as
    // outside so the local-pose recovery below can still run.
    if (!localInCharSpace && csTransition == "transition_out") {
        if (cs_transition_out_since_ms_ == 0) {
            cs_transition_out_since_ms_ = nowMs;
        } else if (nowMs - cs_transition_out_since_ms_ > 8000) {
            enteringCharSpace = false;
        }
    } else {
        cs_transition_out_since_ms_ = 0;
    }
    puppet_state_.cs_transition = csTransition;
    if (enteringCharSpace) {
        cs_exit_pending_ = false;
        cs_exit_since_ms_ = 0;
    }
    if (enteringCharSpace && !puppet_state_.puppet_ptr.empty()) {
        const uint64_t prevPupGuid = ParseEntityHandleHex(puppet_state_.puppet_ptr);
        if (prevPupGuid != 0) {
            nl.DrivePuppetMovement(prevPupGuid, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f, false, false, false, false, false);
        }
    }
    if (prev_local_in_cs_ && !enteringCharSpace) {
        cs_exit_pending_ = true;
        cs_exit_since_ms_ = nowMs;
        puppet_state_.puppet_bound = false;
        last_applied_remote_outfit_ = -99;
        last_force_show_ms_ = 0;
        puppet_stuck_since_ms_ = 0;
    }
    // Task 14: arm the one-shot engine clean-exit on each fresh entry into
    // character space. The hook itself only fires via mindplace.clean_exit so
    // normal TAB/INVENTORY gameplay is never disturbed.
    if (enteringCharSpace && !prev_local_in_cs_) {
        cs_clean_exit_sent_ = false;
        cs_exit_method_.clear();
        cs_exit_result_.clear();
        cs_exit_attempt_ms_ = 0;
        cs_exit_done_ms_ = 0;
    }
    prev_local_in_cs_ = enteringCharSpace;

    // Record virgin Mind Place / Writer's Room cabin home transforms BEFORE co-op ever moves cs_saga / cs_wake
    auto recordCsInit = [&](bool isWake, const char* field) {
        if (res.contains(field) && res[field].is_object()) {
            const auto& ci = res[field];
            const uint64_t g = ParseEntityHandleHex(ci.value("ptr", ""));
            if (g != 0 && ci.contains("pos") && ci["pos"].is_object() && ci.contains("rot") && ci["rot"].is_object()) {
                nl.RecordCharacterSpaceHome(
                    isWake, g,
                    ci["pos"].value("x", 0.0f), ci["pos"].value("y", 0.0f), ci["pos"].value("z", 0.0f),
                    ci["rot"].value("x", 0.0f), ci["rot"].value("y", 0.0f), ci["rot"].value("z", 0.0f), ci["rot"].value("w", 1.0f));
            }
        }
    };
    recordCsInit(false, "cs_saga_init");
    recordCsInit(true, "cs_wake_init");

    if (res.value("restored_cs_saga", false)) {
        NorthlightLua::CharacterSpaceHomeTransform hs{};
        if (nl.GetCharacterSpaceHome(false, hs) && hs.valid && hs.guid != 0) {
            nl.DrivePuppetMovement(hs.guid, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f, false, false, false, false, true);
            nl.SyncCharacterControllerTransform(hs.guid, hs.x, hs.y, hs.z, hs.qx, hs.qy, hs.qz, hs.qw);
            nl.MarkCharacterSpaceMovedOut(false, false);
        }
        puppet_state_.puppet_bound = false;
        puppet_ecs_driving_ = false;
    }
    if (res.value("restored_cs_wake", false)) {
        NorthlightLua::CharacterSpaceHomeTransform hw{};
        if (nl.GetCharacterSpaceHome(true, hw) && hw.valid && hw.guid != 0) {
            nl.DrivePuppetMovement(hw.guid, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f, false, false, false, false, true);
            nl.SyncCharacterControllerTransform(hw.guid, hw.x, hw.y, hw.z, hw.qx, hw.qy, hw.qz, hw.qw);
            nl.MarkCharacterSpaceMovedOut(true, false);
        }
        puppet_state_.puppet_bound = false;
        puppet_ecs_driving_ = false;
    }

    puppet_state_.local_in_character_space = localInCharSpace;
    puppet_state_.remote_in_character_space = remoteInCharSpace;
    puppet_state_.remote_speed = hasRemotePose ? (remoteInCharSpace ? 0.0f : remotePose.speed) : 0.0f;
    puppet_state_.remote_aim_weight = hasRemotePose ? remoteAim : 0.0f;
    puppet_state_.remote_flashlight_boost = remoteFlashBoost;
    const uint64_t localGuid = ParseEntityHandleHex(puppet_state_.local_player_ptr);
    bool localEcsReady = false;
    if (!enteringCharSpace && localGuid != 0) {
        NorthlightLua::MovementComponentsSnapshot localMove{};
        if (nl.InspectMovementComponents(localGuid, localMove) && localMove.valid &&
            localMove.has_player_input && localMove.has_loco_outputs && localMove.has_char_ctrl) {
            localEcsReady = true;
        }
    }
    puppet_state_.local_ecs_ready = localEcsReady;
    if (!enteringCharSpace && localGuid != 0 && (puppet_state_.local_player_ptr != prevLocalPtr || last_force_show_ms_ == 0)) {
        nl.ForceShowCharacter(localGuid);
    }
    const std::string curLastJp = res.value("last_jp", "");
    const std::string curMThread = res.value("m_thread", "");
    const int64_t curMRet = static_cast<int64_t>(res.value("m_ret", -1.0));
    const int64_t curMIni = static_cast<int64_t>(res.value("m_ini", -1.0));
    if (res.value("snapped_now", false)) {
        if (localGuid != 0 && hasRemotePose) {
            nl.SyncCharacterControllerTeleport(localGuid, remotePose.x, remotePose.y + 0.65f, remotePose.z);
        }
        pending_snap_to_host_ = false;
        pending_hud_banner_ = "Synced to Co-op Host!";
    } else if (doSnapClientToHost) {
        // Already close enough to Host (<4m)
        pending_snap_to_host_ = false;
    }

    // Host automatic campaign chapter broadcast (Main Menu -> Chapter, and Chapter A -> Chapter B)
    if (sessionActive && active_role_ == net::TransportRole::Host && !nl.IsLoadingLevel() &&
        !puppet_state_.current_world.empty() && !puppet_state_.current_episode.empty()) {
        const bool firstInWorld = host_last_synced_episode_.empty();
        const bool changedChapter =
            !firstInWorld &&
            (puppet_state_.current_world != host_last_synced_world_ ||
             puppet_state_.current_episode != host_last_synced_episode_);
        const bool needInitialBroadcast = firstInWorld && !host_was_in_world_at_start_;
        if (firstInWorld || changedChapter) {
            host_last_synced_world_ = puppet_state_.current_world;
            host_last_synced_episode_ = puppet_state_.current_episode;
            host_last_synced_jp_ = (nl.LastRequestedEpisode() == puppet_state_.current_episode)
                ? nl.LastRequestedJumpPoint()
                : std::string();
            if (firstInWorld && host_was_in_world_at_start_) {
                sync_node_->HostSetInitialWorldMetadata(
                    host_last_synced_world_, host_last_synced_episode_, host_last_synced_jp_);
            }
        }
        if (needInitialBroadcast || changedChapter) {
            if (!curMThread.empty()) {
                sync::FactValue fv{};
                fv.kind = sync::FactKind::String;
                fv.str_val = curMThread;
                const uint64_t h = sync::HashString64("missions/active_thread");
                sync_node_->ActionSetGlobalFact("missions/active_thread", h, fv);
                applied_engine_facts_[h] = fv;
            }
            if (curMRet >= 0) {
                sync::FactValue fv{};
                fv.kind = sync::FactKind::Int;
                fv.int_val = curMRet;
                const uint64_t h = sync::HashString64("missions/return");
                sync_node_->ActionSetGlobalFact("missions/return", h, fv);
                applied_engine_facts_[h] = fv;
            }
            if (curMIni >= 0) {
                sync::FactValue fv{};
                fv.kind = sync::FactKind::Int;
                fv.int_val = curMIni;
                const uint64_t h = sync::HashString64("missions/initiation");
                sync_node_->ActionSetGlobalFact("missions/initiation", h, fv);
                applied_engine_facts_[h] = fv;
            }
            ForceUnbindPuppetInEngineLocked(false);
            enemy_bindings_.clear();
            sync_node_->HostBeginLevelTransition(puppet_state_.current_world, puppet_state_.current_episode, host_last_synced_jp_);
            last_seen_world_epoch_ = sync_node_->WorldEpoch();
            sync_node_->PumpStreams(nowMs);
            if (changedChapter) {
                pending_hud_banner_ = "Syncing Partner to " + puppet_state_.current_episode + "...";
            }
        }
    }

    const float prevX = puppet_state_.local_x;
    const float prevZ = puppet_state_.local_z;
    if (res.contains("pos") && res["pos"].is_object()) {
        const auto& p = res["pos"];
        puppet_state_.local_x = p.value("x", 0.0f);
        puppet_state_.local_y = p.value("y", 0.0f);
        puppet_state_.local_z = p.value("z", 0.0f);
    }
    if (res.contains("rot") && res["rot"].is_object()) {
        const auto& r = res["rot"];
        puppet_state_.local_qx = r.value("x", 0.0f);
        puppet_state_.local_qy = r.value("y", 0.0f);
        puppet_state_.local_qz = r.value("z", 0.0f);
        puppet_state_.local_qw = r.value("w", 1.0f);
    }
    const float exitDx = puppet_state_.local_x - puppet_state_.last_physical_x;
    const float exitDy = puppet_state_.local_y - puppet_state_.last_physical_y;
    const float exitDz = puppet_state_.local_z - puppet_state_.last_physical_z;
    const float exitDist2 = exitDx * exitDx + exitDz * exitDz;
    const bool exitPoseFar = puppet_state_.has_last_physical_pose &&
        (exitDist2 > 400.0f || std::abs(exitDy) > 2.2f); // >20m horizontally OR >2.2m vertically
    // Never overwrite the last confirmed street pose while a Mind Place exit is still
    // being resolved. The first failed exit landed 21.6m below the street and the old
    // horizontal-only check then saved the void Y as the next "street" pose.
    if (!enteringCharSpace && !cs_exit_pending_) {
        if (applyLocalOutfitNow && desiredLocalOutfit >= 0) {
            last_applied_local_outfit_ = desiredLocalOutfit;
        }
        if (applyRemoteOutfitNow && puppet_state_.puppet_bound) {
            last_applied_remote_outfit_ = desiredRemoteOutfit;
        }
        puppet_state_.last_physical_x = puppet_state_.local_x;
        puppet_state_.last_physical_y = puppet_state_.local_y;
        puppet_state_.last_physical_z = puppet_state_.local_z;
        puppet_state_.last_physical_qx = puppet_state_.local_qx;
        puppet_state_.last_physical_qy = puppet_state_.local_qy;
        puppet_state_.last_physical_qz = puppet_state_.local_qz;
        puppet_state_.last_physical_qw = puppet_state_.local_qw;
        puppet_state_.has_last_physical_pose = true;
    }

    // Mind Place / Writer's Room exit recovery: if the game lands the local avatar at
    // the remote character-space coordinates (176m away, cabin unloaded), drops it
    // >2.2m vertically into the void, or fails to recreate PlayerInput/LocomotionOutputs/
    // CharacterController, put the player back on the last authoritative street pose
    // instead of leaving them in the white void.
    if (!enteringCharSpace && cs_exit_pending_) {
        const uint64_t exitMs = (cs_exit_since_ms_ != 0 && nowMs > cs_exit_since_ms_)
                                    ? (nowMs - cs_exit_since_ms_)
                                    : 0;
        const bool needRestore = exitPoseFar || (!localEcsReady && exitMs >= 1500);
        if (needRestore && exitMs >= 500 && puppet_state_.has_last_physical_pose) {
            std::string restoreErr;
            const float restoreY = puppet_state_.last_physical_y + 0.65f;
            if (TeleportLocalPlayerLocked(
                    puppet_state_.last_physical_x,
                    restoreY,
                    puppet_state_.last_physical_z,
                    restoreErr)) {
                puppet_state_.local_x = puppet_state_.last_physical_x;
                puppet_state_.local_y = restoreY;
                puppet_state_.local_z = puppet_state_.last_physical_z;
                puppet_state_.local_qx = puppet_state_.last_physical_qx;
                puppet_state_.local_qy = puppet_state_.last_physical_qy;
                puppet_state_.local_qz = puppet_state_.last_physical_qz;
                puppet_state_.local_qw = puppet_state_.last_physical_qw;
                if (localGuid != 0) {
                    nl.ForceShowCharacter(localGuid);
                    nl.SyncCharacterControllerTeleport(
                        localGuid,
                        puppet_state_.last_physical_x,
                        restoreY,
                        puppet_state_.last_physical_z);
                }
                cs_exit_pending_ = false;
                pending_hud_banner_ = "Co-op: Mind Place exit restored";
            }
        } else if (exitMs > 3000 && localEcsReady) {
            cs_exit_pending_ = false;
        }
    }

    // Publish local 3D player pose to remote peers (freezing at last physical-world coordinate if in Mind Place / Writer's Room)
    if (sessionActive && !sync_node_->BarrierActive()) {
        sync::PuppetPose localPose{};
        const uint16_t baseArch = static_cast<uint16_t>(AvatarStringToArchetypeId(puppet_state_.local_avatar) & 0x00FFu);
        const bool isWakeNow = (puppet_state_.local_avatar == "wake" || puppet_state_.local_avatar == "non_persistent_wake");
        const int activeLocalOutfit = isWakeNow ? local_alan_outfit_ : local_saga_outfit_;
        const uint16_t outfitBits = (activeLocalOutfit >= 0 && activeLocalOutfit < 126)
            ? static_cast<uint16_t>((static_cast<uint16_t>(activeLocalOutfit + 1) & 0x7Fu) << 8)
            : 0u;
        const uint16_t packedArch = static_cast<uint16_t>(baseArch | outfitBits);
        const uint16_t localWep = static_cast<uint16_t>(res.value("wep", 0));
        const bool localFlash = res.value("flash", false);
        if (enteringCharSpace && puppet_state_.has_last_physical_pose) {
            localPose.x = puppet_state_.last_physical_x;
            localPose.y = puppet_state_.last_physical_y;
            localPose.z = puppet_state_.last_physical_z;
            localPose.qx = puppet_state_.last_physical_qx;
            localPose.qy = puppet_state_.last_physical_qy;
            localPose.qz = puppet_state_.last_physical_qz;
            localPose.qw = puppet_state_.last_physical_qw;
            localPose.speed = 0.0f;
            localPose.aim_weight = 0.0f;
            localPose.archetype_id = static_cast<uint16_t>(packedArch | 0x8000u);
            localPose.weapon_id = localWep;
            localPose.flashlight_boost = localFlash;
            prev_lmb_down_ = false;
        } else {
            localPose.x = puppet_state_.local_x;
            localPose.y = puppet_state_.local_y;
            localPose.z = puppet_state_.local_z;
            localPose.qx = puppet_state_.local_qx;
            localPose.qy = puppet_state_.local_qy;
            localPose.qz = puppet_state_.local_qz;
            localPose.qw = puppet_state_.local_qw;
            const float dtSec = (last_local_pose_ms_ > 0 && nowMs > last_local_pose_ms_)
                                    ? (static_cast<float>(nowMs - last_local_pose_ms_) * 0.001f)
                                    : 0.04f;
            const float fdVx = (dtSec > 0.001f) ? ((localPose.x - prevX) / dtSec) : 0.0f;
            const float fdVz = (dtSec > 0.001f) ? ((localPose.z - prevZ) / dtSec) : 0.0f;
            float lvx = fdVx;
            float lvz = fdVz;
            bool localSprint = false;
            bool localCrouch = false;
            bool localAimEcs = false;
            if (localGuid != 0) {
                NorthlightLua::MovementComponentsSnapshot lmove{};
                if (nl.InspectMovementComponents(localGuid, lmove) && lmove.valid) {
                    if (lmove.has_wanted_movement) {
                        const float wmSpd = std::hypot(lmove.wm_vel[0], lmove.wm_vel[2]);
                        if (wmSpd > 0.05f || (lmove.has_player_input && lmove.pi_mag < 0.05f)) {
                            lvx = lmove.wm_vel[0];
                            lvz = lmove.wm_vel[2];
                        }
                    } else if (lmove.has_player_input) {
                        const float sp = (lmove.mm_max_speed > 0.5f) ? lmove.mm_max_speed : 1.80f;
                        lvx = lmove.pi_dir[0] * lmove.pi_mag * sp;
                        lvz = lmove.pi_dir[2] * lmove.pi_mag * sp;
                    }
                    localSprint = lmove.has_sprint_state && (lmove.sprint != 0);
                    localCrouch = lmove.has_ability_crouch && (lmove.crouch != 0);
                    localAimEcs = lmove.has_player_input && (lmove.pi_aim != 0);
                }
            }
            if (!std::isfinite(lvx) || lvx < -8.0f || lvx > 8.0f) lvx = 0.0f;
            if (!std::isfinite(lvz) || lvz < -8.0f || lvz > 8.0f) lvz = 0.0f;
            const float lspd = std::hypot(lvx, lvz);
            localPose.look_pitch = lvx;
            localPose.look_yaw = lvz;
            localPose.speed = lspd;
            localPose.move_angle = (lspd > 0.05f) ? std::atan2(lvx, lvz) : 0.0f;
            const bool fg = IsCurrentProcessForeground();
            const bool rmbDown = fg && ((::GetAsyncKeyState(VK_RBUTTON) & 0x8000) != 0);
            const bool lmbDown = fg && ((::GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0);
            const bool mmbDown = fg && ((::GetAsyncKeyState(VK_MBUTTON) & 0x8000) != 0);
            const bool isAiming = localAimEcs || rmbDown;
            localPose.aim_weight = isAiming ? 1.0f : 0.0f;
            localPose.archetype_id = packedArch;
            localPose.weapon_id = static_cast<uint16_t>(
                (localWep & 0x0FFFu) |
                (isAiming ? 0x1000u : 0u) |
                (localCrouch ? 0x2000u : 0u) |
                (localSprint ? 0x4000u : 0u) |
                (mmbDown ? 0x8000u : 0u));
            localPose.flashlight_boost = localFlash || mmbDown;
            if (lmbDown && !prev_lmb_down_ && localWep > 0 && nowMs >= last_weapon_fire_sent_ms_ + 150) {
                last_weapon_fire_sent_ms_ = nowMs;
                sync::WireWriter aw;
                aw.u8(1u); // WeaponFire
                const sync::Bytes pkt = sync::FramePacket(sync::kPktPlayerAction, sync_node_->WorldEpoch(), aw.b);
                if (active_role_ == net::TransportRole::Client) {
                    if (welcome_received_) {
                        transport_->Send(net::kHostPeerId, net::kChannelUnreliableState, net::SendMode::Unreliable, pkt.data(), pkt.size());
                    }
                } else {
                    for (uint32_t pid : transport_->ConnectedPeers()) {
                        transport_->Send(pid, net::kChannelUnreliableState, net::SendMode::Unreliable, pkt.data(), pkt.size());
                    }
                }
            }
            prev_lmb_down_ = lmbDown;
        }

        sync_node_->PublishLocalPuppetPose(nowMs, localPose);
        last_local_pose_ms_ = nowMs;
        ++puppet_state_.poses_published;
    }

    // Read back remote puppet state from engine
    if (res.contains("puppet") && res["puppet"].is_object()) {
        const auto& pup = res["puppet"];
        puppet_state_.puppet_bound = pup.value("bound", false);
        if (puppet_state_.puppet_bound) {
            puppet_state_.puppet_ptr = pup.value("ptr", "");
            puppet_state_.puppet_label = pup.value("label", "");
            puppet_state_.puppet_hidden = pup.value("hidden", false);
            puppet_state_.streaming_registered = pup.value("streaming", false);
            if (pup.contains("pos") && pup["pos"].is_object()) {
                puppet_state_.puppet_x = pup["pos"].value("x", 0.0f);
                puppet_state_.puppet_y = pup["pos"].value("y", 0.0f);
                puppet_state_.puppet_z = pup["pos"].value("z", 0.0f);
            }
            if (pup.contains("rot") && pup["rot"].is_object()) {
                puppet_state_.puppet_qx = pup["rot"].value("x", 0.0f);
                puppet_state_.puppet_qy = pup["rot"].value("y", 0.0f);
                puppet_state_.puppet_qz = pup["rot"].value("z", 0.0f);
                puppet_state_.puppet_qw = pup["rot"].value("w", 1.0f);
            }
            if (!skipPuppetTransform && !enteringCharSpace) {
                ++puppet_state_.poses_applied;
                const bool didTp = pup.value("did_tp", false);
                const bool didSmooth = pup.value("did_smooth", false);
                if (didTp) {
                    ++puppet_state_.teleport_snaps_applied;
                } else if (didSmooth) {
                    ++puppet_state_.smooth_moves_applied;
                }
                if (puppet_state_.puppet_label == "cs_saga") {
                    nl.MarkCharacterSpaceMovedOut(false, true);
                } else if (puppet_state_.puppet_label == "cs_wake") {
                    nl.MarkCharacterSpaceMovedOut(true, true);
                }
                const uint64_t pupGuid = ParseEntityHandleHex(puppet_state_.puppet_ptr);
                if (pupGuid != 0) {
                    if (didTp || (!useEcsLoco && didSmooth) || doBindPuppet) {
                        // Sync the remote avatar's Havok CharacterController proxy ONLY on teleport/bind/fallback
                        // (NEVER during active ECS Motion-Matching walking!)
                        nl.SyncCharacterControllerTeleport(
                            pupGuid, puppet_state_.puppet_x, puppet_state_.puppet_y, puppet_state_.puppet_z);
                    }
                    NorthlightLua::MovementComponentsSnapshot pupMove{};
                    const bool hasMoveSnap = nl.InspectMovementComponents(pupGuid, pupMove) && pupMove.valid;
                    const bool needForceShow =
                        doBindPuppet || last_force_show_ms_ == 0 || nowMs >= last_force_show_ms_ + 1500 ||
                        (hasMoveSnap && (!pupMove.has_char_ctrl || !pupMove.has_loco_outputs));
                    if (needForceShow) {
                        if (localGuid != 0) {
                            nl.ForceShowCharacter(localGuid);
                        }
                        uint32_t cleared = 0, rootBefore = 0;
                        nl.ForceShowCharacter(pupGuid, &cleared, &rootBefore);
                        last_force_show_ms_ = nowMs;
                    }

                    // Real Northlight Motion-Matching ECS locomotion driver (zero sliding!)
                    if (hasMoveSnap && pupMove.has_player_input && pupMove.has_loco_outputs && pupMove.has_char_ctrl) {
                        puppet_ecs_driving_ = true;
                        if (didTp) {
                            nl.DrivePuppetMovement(pupGuid, 0.0f, 0.0f, 0.0f, rfx, rfz, false, remoteAim > 0.3f, remoteCrouchFlag, remoteAim > 0.3f, false);
                            puppet_stuck_since_ms_ = 0;
                        } else {
                            float targetX = remotePose.x;
                            float targetZ = remotePose.z;
                            const float rvx = remoteInCharSpace ? 0.0f : std::max(-6.0f, std::min(6.0f, remotePose.look_pitch));
                            const float rvz = remoteInCharSpace ? 0.0f : std::max(-6.0f, std::min(6.0f, remotePose.look_yaw));
                            const float remoteVelSpd = std::hypot(rvx, rvz);
                            const float remoteSpd = remoteInCharSpace ? 0.0f : std::max(remoteVelSpd, remotePose.speed);

                            const float pdx = targetX - puppet_state_.local_x;
                            const float pdz = targetZ - puppet_state_.local_z;
                            if (remoteSpd < 0.15f && (pdx * pdx + pdz * pdz) < 0.30f) {
                                // Gentle anti-overlap offset only when both players stand dead-still on the exact same spot
                                const float lfx = 2.0f * (puppet_state_.local_qx * puppet_state_.local_qz + puppet_state_.local_qw * puppet_state_.local_qy);
                                const float lfz = 1.0f - 2.0f * (puppet_state_.local_qx * puppet_state_.local_qx + puppet_state_.local_qy * puppet_state_.local_qy);
                                const float lrx = lfz;
                                const float lrz = -lfx;
                                targetX = remotePose.x - lfx * 0.55f + lrx * 0.85f;
                                targetZ = remotePose.z - lfz * 0.55f + lrz * 0.85f;
                            }

                            const float errX = targetX - puppet_state_.puppet_x;
                            const float errZ = targetZ - puppet_state_.puppet_z;
                            const float errXZ = std::hypot(errX, errZ);

                            // PD velocity steering: remote feed-forward velocity + proportional position-error correction
                            const float desVx = rvx + errX * 2.5f;
                            const float desVz = rvz + errZ * 2.5f;
                            const float desSpd = std::hypot(desVx, desVz);

                            if (remoteInCharSpace || (remoteSpd < 0.12f && errXZ < 0.22f)) {
                                // Clean stop-to-idle: plant feet natively with zero micro-jitter!
                                nl.DrivePuppetMovement(
                                    pupGuid, 0.0f, 0.0f, 0.0f, rfx, rfz,
                                    false, remoteAim > 0.3f, remoteCrouchFlag, remoteAim > 0.3f, false);
                                puppet_stuck_since_ms_ = 0;
                            } else if (desSpd > 0.05f) {
                                const float dirX = desVx / desSpd;
                                const float dirZ = desVz / desSpd;
                                const bool wantSprint = remoteSprintFlag || (desSpd > 3.1f && errXZ > 0.90f);
                                const bool wantAim = (remoteAim > 0.3f);
                                const float refSpd = wantSprint ? 4.2f : (wantAim ? 1.35f : 1.80f);
                                const float mag = std::min(1.0f, std::max(0.38f, desSpd / refSpd));
                                const float faceX = wantAim ? rfx : dirX;
                                const float faceZ = wantAim ? rfz : dirZ;
                                nl.DrivePuppetMovement(
                                    pupGuid, dirX, dirZ, mag, faceX, faceZ,
                                    wantSprint, wantAim, remoteCrouchFlag, wantAim, false);
                                ++puppet_state_.smooth_moves_applied;

                                // Stuck-on-obstacle failsafe: if >1.25m behind and made <0.25m progress over 1.5s, warp cleanly
                                if (errXZ > 1.25f) {
                                    if (puppet_stuck_since_ms_ == 0) {
                                        puppet_stuck_since_ms_ = nowMs;
                                        puppet_stuck_ref_x_ = puppet_state_.puppet_x;
                                        puppet_stuck_ref_z_ = puppet_state_.puppet_z;
                                    } else if (std::hypot(puppet_state_.puppet_x - puppet_stuck_ref_x_,
                                                          puppet_state_.puppet_z - puppet_stuck_ref_z_) > 0.25f) {
                                        puppet_stuck_since_ms_ = nowMs;
                                        puppet_stuck_ref_x_ = puppet_state_.puppet_x;
                                        puppet_stuck_ref_z_ = puppet_state_.puppet_z;
                                    } else if (nowMs >= puppet_stuck_since_ms_ + 1500) {
                                        force_unstuck_tp_ = true;
                                        puppet_stuck_since_ms_ = 0;
                                    }
                                } else {
                                    puppet_stuck_since_ms_ = 0;
                                }
                            }
                        }
                    } else {
                        puppet_ecs_driving_ = false;
                    }
                }
            }
        } else {
            puppet_state_.puppet_ptr.clear();
            puppet_state_.puppet_label.clear();
            puppet_state_.puppet_hidden = true;
            puppet_state_.streaming_registered = false;
            puppet_ecs_driving_ = false;
        }
    }

    // Read back combat enemy bindings from engine
    if (res.contains("enemies") && res["enemies"].is_array()) {
        for (const auto& item : res["enemies"]) {
            if (!item.is_object()) continue;
            const uint32_t id = item.value("id", 0u);
            if (id == 0) continue;
            auto& b = enemy_bindings_[id];
            const bool wasBound = b.engine_bound;
            b.net_id = id;
            b.engine_bound = true;
            b.engine_ptr = item.value("ptr", "");
            b.engine_label = item.value("label", "");
            b.engine_hp = item.value("hp", 0.0f);
            b.engine_hidden = item.value("hidden", false);
            if (item.value("applied_death", false)) {
                b.death_applied = true;
                ++b.death_apply_count;
            }
            if (!wasBound && !skipCombatApply && sync_node_) {
                auto eit = sync_node_->Entities().find(id);
                if (eit != sync_node_->Entities().end()) {
                    const uint64_t eh = ParseEntityHandleHex(b.engine_ptr);
                    const float normHp = eit->second.dead ? 0.0f : (static_cast<float>(eit->second.hp) / 1000.0f);
                    if (nl.SetEntityHealthNormalized(eh, normHp)) {
                        b.engine_hp = eit->second.dead ? 0.0f : static_cast<float>(eit->second.hp);
                    }
                }
            }
            if (item.contains("pos") && item["pos"].is_object()) {
                b.world_x = item["pos"].value("x", 0.0f);
                b.world_y = item["pos"].value("y", 0.0f);
                b.world_z = item["pos"].value("z", 0.0f);
            }
        }
    }

    // Phase 5B Stage 5: Automatic Load Barrier Release when in-world, not streaming, AND on matching episode
    if (sync_node_ && sync_node_->BarrierActive() &&
        !mut_skip_barrier_ready_.load(std::memory_order_relaxed)) {
        const bool episodeMatches =
            sync_node_->EpisodeName().empty() ||
            puppet_state_.current_episode == sync_node_->EpisodeName();
        if (episodeMatches) {
            sync_node_->NotifyLocalLevelReady();
            sync_node_->PumpStreams(nowMs);
        }
    }
}

void NetworkSession::ApplySyncMissionFactsToEngineLocked(const std::string& targetEp) {
    auto& nl = GetNorthlightLua();
    if (!sync_node_ || !nl.IsOnMainThread() || !nl.HasLiveVm()) return;

    auto formatFactStmt = [&](const std::string& key, const sync::FactValue& fv) -> std::string {
        std::string lit;
        if (fv.kind == sync::FactKind::String) {
            lit = "\"" + EscapeLuauStr(fv.str_val) + "\"";
        } else if (fv.kind == sync::FactKind::Int) {
            lit = std::to_string(fv.int_val);
        } else if (fv.kind == sync::FactKind::Bool) {
            lit = fv.int_val ? "true" : "false";
        } else if (fv.kind == sync::FactKind::Float) {
            char fbuf[64]{};
            std::snprintf(fbuf, sizeof(fbuf), "%.6f", fv.float_val);
            lit = fbuf;
        } else {
            return {};
        }
        return "pcall(nl_global_fact, \"" + EscapeLuauStr(key) + "\", " + lit + ", 'persistent'); ";
    };

    std::vector<std::string> stmts;
    stmts.reserve(128);

    // Priority 1: Core mission thread & mission index facts
    static const char* const kMissionKeys[] = {
        "missions/active_thread",
        "missions/return",
        "missions/initiation",
    };
    for (const char* k : kMissionKeys) {
        const uint64_t h = sync::HashString64(k);
        auto it = sync_node_->GlobalFacts().find(h);
        if (it == sync_node_->GlobalFacts().end()) continue;
        std::string s = formatFactStmt(k, it->second);
        if (!s.empty()) stmts.push_back(std::move(s));
    }

    // Priority 2: Streaming & progression facts belonging to the TARGET episode first (never cut off!)
    std::vector<std::string> targetPrefixes;
    if (!targetEp.empty()) {
        targetPrefixes.push_back(targetEp + "/");
        if (targetEp == "cauldronlake") {
            targetPrefixes.push_back("re02a/");
            targetPrefixes.push_back("re_02");
            targetPrefixes.push_back("re01");
            targetPrefixes.push_back("re_01");
        } else if (targetEp == "darkplace" || targetEp == "darkplace_musical") {
            targetPrefixes.push_back("darkplace/");
            targetPrefixes.push_back("in0");
            targetPrefixes.push_back("in_0");
        } else if (targetEp == "watery") {
            targetPrefixes.push_back("re03");
            targetPrefixes.push_back("re_03");
        } else if (targetEp == "brightfalls") {
            targetPrefixes.push_back("re05");
            targetPrefixes.push_back("re_05");
            targetPrefixes.push_back("re06");
        }
    }

    for (const auto& kv : sync_node_->GlobalFacts()) {
        if (stmts.size() >= 180) break;
        const std::string fname = sync_node_->FactFilter().LookupName(kv.first);
        if (fname.empty() || fname.rfind("fact_0x", 0) == 0) continue;
        if (sync_node_->FactFilter().IsLocalOnlyFact(fname, kv.first)) continue;
        bool match = false;
        for (const auto& pfx : targetPrefixes) {
            if (fname.rfind(pfx, 0) == 0) {
                match = true;
                break;
            }
        }
        if (!match) continue;
        std::string s = formatFactStmt(fname, kv.second);
        if (!s.empty()) stmts.push_back(std::move(s));
    }

    if (stmts.empty()) return;
    ScopedAtomicDepth hookGuard(applying_remote_fact_depth_);
    sync::ScopedFactApplyGuard filterGuard(sync_node_->FactFilter());
    constexpr size_t kChunk = 48;
    for (size_t off = 0; off < stmts.size(); off += kChunk) {
        const size_t end = std::min(off + kChunk, stmts.size());
        std::string script;
        for (size_t i = off; i < end; ++i) script += stmts[i];
        script += "return true";
        std::string outJson, outErr;
        nl.EvalLuau(script, outJson, outErr);
    }
}

void NetworkSession::TickCampaignFollowAndLoadingLocked(uint64_t nowMs) {
    auto& nl = GetNorthlightLua();
    if (!nl.IsOnMainThread() || !nl.HasLiveVm() || !transport_ || !transport_->IsActive() || !sync_node_) {
        return;
    }

    // 0. Host early parallel chapter broadcast: as soon as Host enters a world/episode load,
    // immediately notify Client so BOTH instances stream assets in parallel!
    if (active_role_ == net::TransportRole::Host && nl.InGameControllerActive() &&
        nl.IsLoadingLevel() && nowMs >= next_host_early_poll_ms_) {
        next_host_early_poll_ms_ = nowMs + 500;
        std::string oj, oe;
        const std::string probeLua =
            "local w=nl_game_world() or ''; local e=nl_game_episode() or ''; "
            "local jp=''; local okj, jv=pcall(nl_game_last_jump_point); if okj and type(jv)=='string' then jp=jv end; "
            "local mt=''; local okmt, mtv=pcall(nl_global_fact, 'missions/active_thread'); if okmt and type(mtv)=='string' then mt=mtv end; "
            "local mr=-1; local okmr, mrv=pcall(nl_global_fact, 'missions/return'); if okmr and type(mrv)=='number' then mr=mrv end; "
            "local mi=-1; local okmi, miv=pcall(nl_global_fact, 'missions/initiation'); if okmi and type(miv)=='number' then mi=miv end; "
            "return {ld=nl_game_loading(), w=w, e=e, jp=jp, mt=mt, mr=mr, mi=mi}";
        if (nl.EvalLuau(probeLua, oj, oe)) {
            const auto j = nlohmann::json::parse(oj, nullptr, false);
            if (j.is_object()) {
                const bool ld = j.value("ld", true);
                puppet_state_.loading = ld;
                const std::string w = j.value("w", "");
                const std::string e = j.value("e", "");
                // Use ONLY the exact jump point explicitly passed to RequestStartWorld / nl_game_start_episode
                // for THIS episode. Never guess or reuse a stale jump point from the previous episode,
                // because Northlight asserts (int3 @ 0x185B8EE) on an invalid jump point name!
                std::string jp;
                if (nl.LastRequestedEpisode() == e) {
                    jp = nl.LastRequestedJumpPoint();
                }
                const std::string mt = j.value("mt", "");
                const int64_t mr = static_cast<int64_t>(j.value("mr", -1.0));
                const int64_t mi = static_cast<int64_t>(j.value("mi", -1.0));
                if (!w.empty() && !e.empty()) {
                    const bool firstInWorld = host_last_synced_episode_.empty();
                    const bool changedChapter = !firstInWorld && (w != host_last_synced_world_ || e != host_last_synced_episode_);
                    const bool needInit = firstInWorld && !host_was_in_world_at_start_;
                    if (needInit || changedChapter) {
                        host_last_synced_world_ = w;
                        host_last_synced_episode_ = e;
                        host_last_synced_jp_ = jp;
                        if (!mt.empty()) {
                            sync::FactValue fv{}; fv.kind = sync::FactKind::String; fv.str_val = mt;
                            const uint64_t h = sync::HashString64("missions/active_thread");
                            sync_node_->ActionSetGlobalFact("missions/active_thread", h, fv);
                            applied_engine_facts_[h] = fv;
                        }
                        if (mr >= 0) {
                            sync::FactValue fv{}; fv.kind = sync::FactKind::Int; fv.int_val = mr;
                            const uint64_t h = sync::HashString64("missions/return");
                            sync_node_->ActionSetGlobalFact("missions/return", h, fv);
                            applied_engine_facts_[h] = fv;
                        }
                        if (mi >= 0) {
                            sync::FactValue fv{}; fv.kind = sync::FactKind::Int; fv.int_val = mi;
                            const uint64_t h = sync::HashString64("missions/initiation");
                            sync_node_->ActionSetGlobalFact("missions/initiation", h, fv);
                            applied_engine_facts_[h] = fv;
                        }
                        ForceUnbindPuppetInEngineLocked(false);
                        enemy_bindings_.clear();
                        host_world_enemies_.clear();
                        DrainCapturedFactsLocked();
                        sync_node_->PumpStreams(nowMs);
                        sync_node_->HostBeginLevelTransition(w, e, jp);
                        last_seen_world_epoch_ = sync_node_->WorldEpoch();
                        sync_node_->PumpStreams(nowMs);
                    }
                }
            }
        }
    }

    // 1. Auto-dismiss CONTINUE [SPACE] overlay when loading finishes so co-op transitions never stall
    if (auto_dismiss_loading_) {
        if (space_key_held_ && nowMs >= last_space_pulse_ms_ + 220) {
            std::string oj, oe;
            nl.EvalLuau("pcall(nl_input_simulate_release, 'KEY_SPACEBAR'); return true", oj, oe);
            space_key_held_ = false;
        } else if (nl.IsLoadingLevel()) {
            if (nowMs >= next_loading_poll_ms_ || !puppet_state_.loading) {
                std::string oj, oe;
                if (nl.EvalLuau("return nl_game_loading()", oj, oe)) {
                    const bool ld = (oj != "false");
                    puppet_state_.loading = ld;
                    if (!ld) {
                        if (loading_ready_since_ms_ == 0) {
                            loading_ready_since_ms_ = nowMs;
                        } else if (nowMs >= loading_ready_since_ms_ + 700 && nowMs >= last_space_pulse_ms_ + 1500) {
                            nl.EvalLuau(
                                "pcall(nl_input_simulate_focus, true); pcall(nl_input_pc_mode, true); "
                                "pcall(nl_input_simulate_press, 'KEY_SPACEBAR'); return true",
                                oj, oe);
                            space_key_held_ = true;
                            last_space_pulse_ms_ = nowMs;
                        }
                    } else {
                        loading_ready_since_ms_ = 0;
                        next_loading_poll_ms_ = nowMs + 500;
                    }
                }
            }
        } else {
            loading_ready_since_ms_ = 0;
        }
    }

    // 2. Client automatic campaign follow (from Main Menu OR cross-episode when Host changes chapter)
    if (active_role_ == net::TransportRole::Client && welcome_received_ && !nl.IsLoadingLevel()) {
        // 2A. Mid-game rejoin / same-episode barrier release: if Client replayed Host's historical
        // E_LevelChange while ALREADY standing in Host's exact world & episode, release immediately!
        if (puppet_state_.in_world && !puppet_state_.loading && sync_node_->BarrierActive() &&
            !sync_node_->WorldName().empty() && !sync_node_->EpisodeName().empty() &&
            puppet_state_.current_world == sync_node_->WorldName() &&
            puppet_state_.current_episode == sync_node_->EpisodeName()) {
            sync_node_->NotifyLocalLevelReady();
            sync_node_->PumpStreams(nowMs);
        }
    }
    if (active_role_ == net::TransportRole::Client && welcome_received_ &&
        !nl.IsLoadingLevel() && nowMs >= last_follow_trigger_ms_ + 4500) {
        sync::PuppetPose probeHostPose{};
        if (sync_node_->SampleRemotePuppetPose(0, nowMs, probeHostPose)) {
            has_received_remote_pose_ever_ = true;
        }
        const bool hostInCampaign =
            (sync_node_->WorldEpoch() >= 1) ||
            sync_node_->BarrierActive() ||
            has_received_remote_pose_ever_;
        const std::string& targetW = sync_node_->WorldName();
        const std::string& targetEp = sync_node_->EpisodeName();
        const std::string& targetJp = sync_node_->JumpPoint();
        if (hostInCampaign && !targetW.empty() && !targetEp.empty()) {
            if (!nl.InGameControllerActive()) {
                // Client is sitting at Main Menu -> wait until menu finished loading, then start gameworld!
                // Boot via cauldronlake when Host is in a mid-campaign episode so Northlight's mission_loader_*
                // receives Host's synced missions/return & missions/initiation facts before nl_game_start_episode!
                std::string oj, oe;
                if (nl.EvalLuau("return nl_game_loading()", oj, oe) && oj == "false") {
                    // When Host has an explicit jump point (or is in cauldronlake), boot directly into
                    // targetW/targetEp/targetJp via MainMenuCommand so Mind Place / Writer's Room arm
                    // natively on the exact same boot path as Host (and avoid a redundant Cauldron Lake load).
                    // Only trampoline through cauldronlake when targetJp is empty (mid-campaign save join).
                    const bool directEntry = (targetW == "gameworld" && (targetEp == "cauldronlake" || !targetJp.empty()));
                    const std::string bootW = directEntry ? targetW : "gameworld";
                    const std::string bootEp = directEntry ? targetEp : "cauldronlake";
                    const std::string bootJp = directEntry ? targetJp : "jp_000_arrival_at_parking_area";
                    std::string method, err;
                    if (nl.RequestStartWorld(bootW, bootEp, bootJp, true, method, err)) {
                        last_follow_trigger_ms_ = nowMs;
                        pending_snap_to_host_ = true;
                        puppet_state_.guest_spawner_disabled = false;
                    }
                }
            } else if (puppet_state_.in_world && !puppet_state_.loading &&
                       client_in_world_since_ms_ != 0 && nowMs >= client_in_world_since_ms_ + 2500 &&
                       (puppet_state_.current_world != targetW || puppet_state_.current_episode != targetEp)) {
                // Wait 500ms after first seeing a new target episode so any in-flight EventStream
                // pre-transition facts (hub_progression, enemy stream flags, overlap_player_progress)
                // finish arriving before Client snapshots them into Northlight and starts loading!
                const std::string followKey = targetW + "/" + targetEp + "/" + targetJp;
                if (client_pending_follow_ep_ != followKey) {
                    client_pending_follow_ep_ = followKey;
                    client_pending_follow_since_ms_ = nowMs;
                    return;
                }
                if (nowMs < client_pending_follow_since_ms_ + 500) {
                    return;
                }
                client_pending_follow_ep_.clear();
                client_pending_follow_since_ms_ = 0;

                // Client is in-game in a different episode/world -> sync mission thread + target episode streaming facts & transition!
                ApplySyncMissionFactsToEngineLocked(targetEp);
                ForceUnbindPuppetInEngineLocked(false);
                applied_engine_facts_.clear();
                applied_entity_facts_.clear();
                enemy_bindings_.clear();
                std::string script;
                if (puppet_state_.current_world == targetW) {
                    if (!targetJp.empty()) {
                        script = "nl_game_start_episode(\"" + EscapeLuauStr(targetEp) + "\", \"" +
                                 EscapeLuauStr(targetJp) + "\"); return true";
                    } else {
                        script = "nl_game_start_episode(\"" + EscapeLuauStr(targetEp) + "\"); return true";
                    }
                } else {
                    if (!targetJp.empty()) {
                        script = "nl_game_start_world(\"" + EscapeLuauStr(targetW) + "\", \"" +
                                 EscapeLuauStr(targetEp) + "\", \"" + EscapeLuauStr(targetJp) + "\"); return true";
                    } else {
                        script = "nl_game_start_world(\"" + EscapeLuauStr(targetW) + "\", \"" +
                                 EscapeLuauStr(targetEp) + "\"); return true";
                    }
                }
                std::string oj, oe;
                if (nl.EvalLuau(script, oj, oe)) {
                    last_follow_trigger_ms_ = nowMs;
                    pending_snap_to_host_ = true;
                    puppet_state_.guest_spawner_disabled = false;
                    pending_hud_banner_ = "Following Host to " + targetEp + "...";
                }
            }
        }
    }
}

bool NetworkSession::HandleHotkeyLocked(int vk, uint64_t nowMs) {
    auto& nl = GetNorthlightLua();
    if (!nl.IsOnMainThread() || !nl.InGameControllerActive() || !nl.HasLiveVm() || !puppet_state_.in_world) {
        return false;
    }
    if (vk == VK_F6) {
        ++hotkey_f6_count_;
        last_force_show_ms_ = 0;
        if (puppet_state_.puppet_bound && !puppet_state_.puppet_ptr.empty()) {
            nl.ForceShowCharacter(ParseEntityHandleHex(puppet_state_.puppet_ptr));
        }
        if (active_role_ == net::TransportRole::Host && transport_ && transport_->IsActive()) {
            size_t gA = 0, eA = 0;
            HarvestExistingWorldFactsLocked(gA, eA);
            for (uint32_t pid : transport_->ConnectedPeers()) {
                SendEntityFactSnapshotLocked(pid);
            }
        }
        if (sync_node_) sync_node_->PumpStreams(nowMs);
        pending_hud_banner_ = "Co-op Partner & World Sync Refreshed";
        return true;
    }
    if (vk == VK_F7) {
        ++hotkey_f7_count_;
        if (sync_node_ && transport_ && transport_->IsActive()) {
            sync::PuppetPose rp{};
            bool gotPose = false;
            if (active_role_ == net::TransportRole::Client) {
                gotPose = sync_node_->SampleRemotePuppetPose(0, nowMs, rp);
            } else {
                uint64_t bestRecvMs = 0;
                for (int s = 1; s < 4; ++s) {
                    if (sync_node_->IsPeerConnected(s)) {
                        sync::PuppetPose cand{};
                        if (sync_node_->SampleRemotePuppetPose(static_cast<uint8_t>(s), nowMs, cand)) {
                            const auto* interp = sync_node_->GetInterpolator(static_cast<uint8_t>(s));
                            const uint64_t rMs = interp ? interp->LatestRecvTimeMs() : 0;
                            if (!gotPose || rMs >= bestRecvMs) {
                                gotPose = true;
                                bestRecvMs = rMs;
                                rp = cand;
                            }
                        }
                    }
                }
            }
            if (gotPose) {
                char tpBuf[512]{};
                std::snprintf(
                    tpBuf, sizeof(tpBuf),
                    "local bf=require('bigfish'); local p=nl_player(); if not p then return false end; "
                    "local cp = nl_world_position(p); local cr = nl_world_rotation(p); "
                    "local dst = vector(%.3f, %.3f, %.3f); "
                    "local ok_tm = pcall(bf.teleport_with_motion, p, cp, cr, dst, cr, 'dont_reset_temporal_filters'); "
                    "if not ok_tm then pcall(nl_world_position, p, dst); end; "
                    "pcall(nl_teleport, p); return true",
                    rp.x, rp.y + 0.65f, rp.z);
                std::string oj, oe;
                nl.EvalLuau(tpBuf, oj, oe);
                const uint64_t localGuid = ParseEntityHandleHex(puppet_state_.local_player_ptr);
                if (localGuid != 0) {
                    nl.SyncCharacterControllerTeleport(localGuid, rp.x, rp.y + 0.65f, rp.z);
                }
                pending_hud_banner_ = "Warped to Co-op Partner!";
            }
        }
        return true;
    }
    if (vk == VK_F8) {
        ++hotkey_f8_count_;
        hud_overlay_enabled_ = !hud_overlay_enabled_;
        pending_hud_banner_ = hud_overlay_enabled_ ? "Co-op HUD: ON" : "Co-op HUD: OFF";
        UpdateDebugOverlayLocked();
        return true;
    }
    if (vk == VK_F9) {
        ++hotkey_f9_count_;
        debug_menu_enabled_ = !debug_menu_enabled_;
        pending_hud_banner_ = debug_menu_enabled_ ? "Co-op Debug Menu: ON" : "Co-op Debug Menu: OFF";
        UpdateDebugOverlayLocked();
        return true;
    }
    if (vk == VK_F10) {
        ++hotkey_f10_count_;
        std::string err;
        if (!RejoinSessionLocked(err)) {
            pending_hud_banner_ = "Rejoin failed: " + err;
        }
        return true;
    }
    return false;
}

bool NetworkSession::TriggerHotkey(int vk) {
    std::lock_guard<std::mutex> lock(mu_);
    const uint64_t nowMs = ::GetTickCount64();
    const bool ok = HandleHotkeyLocked(vk, nowMs);
    if (ok) {
        TickInGameWorldLocked(nowMs);
        UpdateDebugOverlayLocked();
    }
    return ok;
}

void NetworkSession::TickHotkeysLocked(uint64_t nowMs) {
    auto& nl = GetNorthlightLua();
    if (!nl.IsOnMainThread() || !nl.InGameControllerActive() || !nl.HasLiveVm() || !puppet_state_.in_world) {
        return;
    }
    if (!IsCurrentProcessForeground() && !allow_bg_hotkeys_.load(std::memory_order_relaxed)) {
        prev_key_f6_ = prev_key_f7_ = prev_key_f8_ = prev_key_f9_ = prev_key_f10_ = false;
        return;
    }

    const bool f6 = (::GetAsyncKeyState(VK_F6) & 0x8000) != 0;
    const bool f7 = (::GetAsyncKeyState(VK_F7) & 0x8000) != 0;
    const bool f8 = (::GetAsyncKeyState(VK_F8) & 0x8000) != 0;
    const bool f9 = (::GetAsyncKeyState(VK_F9) & 0x8000) != 0;
    const bool f10 = (::GetAsyncKeyState(VK_F10) & 0x8000) != 0;

    if (f6 && !prev_key_f6_) HandleHotkeyLocked(VK_F6, nowMs);
    if (f7 && !prev_key_f7_) HandleHotkeyLocked(VK_F7, nowMs);
    if (f8 && !prev_key_f8_) HandleHotkeyLocked(VK_F8, nowMs);
    if (f9 && !prev_key_f9_) HandleHotkeyLocked(VK_F9, nowMs);
    if (f10 && !prev_key_f10_) HandleHotkeyLocked(VK_F10, nowMs);

    prev_key_f6_ = f6;
    prev_key_f7_ = f7;
    prev_key_f8_ = f8;
    prev_key_f9_ = f9;
    prev_key_f10_ = f10;
}

void NetworkSession::TickAutoReconnectLocked(uint64_t nowMs) {
    if (!auto_reconnect_) return;
    if (active_role_ != net::TransportRole::Client) return;
    if (last_client_kind_ == net::TransportKind::None || last_client_target_.empty()) return;
    if (sync_node_ && sync_node_->LastRejectCode() != 0) return;  // Never spam reconnect after explicit password/build rejection!
    const bool connected = welcome_received_ && transport_ && transport_->IsActive() && !transport_->ConnectedPeers().empty();
    if (connected) return;
    auto& nl = GetNorthlightLua();
    if (!nl.HasLiveVm() || nl.IsLoadingLevel() || IsActivelyStreamingLevel()) return;
    // Give initial cold boot & Valve Steam Spacewar relay handshake at least 20s before auto-retrying
    // (manual [F10] Rejoin always works instantaneously!)
    if (last_reconnect_attempt_ms_ == 0) {
        last_reconnect_attempt_ms_ = nowMs;
        return;
    }
    if (nowMs < last_reconnect_attempt_ms_ + 20000) return;
    std::string err;
    RejoinSessionLocked(err);
}

void NetworkSession::TickLatencyPingLocked(uint64_t nowMs) {
    if (!transport_ || !transport_->IsActive() || !sync_node_) return;
    if (nowMs < next_250ms_ping_) return;
    next_250ms_ping_ = nowMs + 250;

    const auto peers = transport_->ConnectedPeers();
    if (peers.empty()) return;

    LARGE_INTEGER qpc{}, freq{};
    ::QueryPerformanceCounter(&qpc);
    ::QueryPerformanceFrequency(&freq);
    const uint64_t nowUs = (freq.QuadPart > 0)
        ? static_cast<uint64_t>((static_cast<long double>(qpc.QuadPart) * 1000000.0L) / static_cast<long double>(freq.QuadPart))
        : (nowMs * 1000ULL);

    sync::WireWriter pw;
    pw.u32(++ping_seq_);
    pw.u64(nowUs);
    const sync::Bytes pkt = sync::FramePacket(sync::kPktPing, sync_node_->WorldEpoch(), pw.b);

    if (active_role_ == net::TransportRole::Client) {
        if (welcome_received_) {
            transport_->Send(net::kHostPeerId, net::kChannelUnreliableState, net::SendMode::Unreliable, pkt.data(), pkt.size());
        }
    } else if (active_role_ == net::TransportRole::Host) {
        // Ping the primary connected peer so Host also measures real device-to-device RTT live
        transport_->Send(peers[0], net::kChannelUnreliableState, net::SendMode::Unreliable, pkt.data(), pkt.size());
    }
}

void NetworkSession::UpdateDebugOverlayLocked() {
    CoopDebugOverlaySnapshot snap{};
    const bool active = transport_ && transport_->IsActive();
    snap.session_active = active;
    snap.hud_enabled = hud_overlay_enabled_;
    snap.debug_menu_open = debug_menu_enabled_;
    snap.password_protected = (session_password_hash_ != 0);
    snap.reject_reason = sync_node_ ? sync_node_->LastRejectReason() : "";
    snap.local_in_world = puppet_state_.in_world;
    snap.partner_in_mind_place = puppet_state_.remote_in_character_space;
    snap.transport = net::ToString(active_kind_);
    snap.role = net::ToString(active_role_);
    snap.episode = puppet_state_.current_episode;
    snap.local_avatar = puppet_state_.local_avatar;
    snap.partner_label = puppet_state_.puppet_label;

    if (transport_) {
        const auto peers = transport_->ConnectedPeers();
        const auto st = transport_->Stats();
        snap.peer_count = static_cast<uint32_t>(peers.size());
        snap.connected = (active_role_ == net::TransportRole::Host)
            ? (!peers.empty())
            : (welcome_received_ && !peers.empty());
        snap.packets_sent = st.packets_sent;
        snap.packets_received = st.packets_received;
        snap.peer_timeouts = st.peer_timeouts;
        if (active_kind_ == net::TransportKind::SteamSpacewar) {
            const uint64_t lid = transport_->LobbyId();
            snap.endpoint_label = (lid != 0) ? ("Lobby " + std::to_string(lid)) : transport_->ConnectInfo();
        } else {
            snap.endpoint_label = transport_->ConnectInfo();
        }
    }

    if (puppet_state_.in_world && puppet_state_.puppet_bound) {
        const float dx = puppet_state_.puppet_x - puppet_state_.local_x;
        const float dy = puppet_state_.puppet_y - puppet_state_.local_y;
        const float dz = puppet_state_.puppet_z - puppet_state_.local_z;
        snap.partner_dist_m = std::sqrt(dx * dx + dy * dy + dz * dz);
    }

    snap.rtt_last_ms = rtt_last_ms_;
    snap.rtt_avg_ms = rtt_avg_ms_;
    snap.rtt_min_ms = rtt_min_ms_;
    snap.rtt_max_ms = rtt_max_ms_;
    snap.rtt_jitter_ms = rtt_jitter_ms_;
    snap.rtt_samples = rtt_samples_;
    snap.rtt_history_count = rtt_history_count_;
    snap.rtt_history = rtt_history_;

    snap.smooth_moves = puppet_state_.smooth_moves_applied;
    snap.teleport_snaps = puppet_state_.teleport_snaps_applied;
    snap.seeded_fact_keys = GetNorthlightLua().SeededFactKeyCount();
    snap.synced_facts = sync_node_ ? sync_node_->GlobalFacts().size() : 0u;
    snap.enemies_active = world_enemies_active_count_;
    snap.enemies_matched = (active_role_ == net::TransportRole::Host)
        ? world_enemies_active_count_
        : world_enemies_matched_count_;
    snap.enemy_hits_synced = (active_role_ == net::TransportRole::Host)
        ? real_client_hits_applied_
        : real_client_hits_sent_;

    if (!overlay_banner_text_.empty() && ::GetTickCount64() < overlay_banner_until_ms_) {
        snap.status_banner = overlay_banner_text_;
    } else {
        overlay_banner_text_.clear();
    }

    overlay_.UpdateSnapshot(snap);
}

bool NetworkSession::HandleCoopAuxiliaryPacketLocked(uint32_t fromPeer, uint8_t pktType, sync::WireReader& body, uint64_t nowMs) {
    if (pktType == sync::kPktWorldEnemies) {
        if (active_role_ != net::TransportRole::Client) return true;
        const uint32_t seq = body.u32();
        const uint8_t count = body.u8();
        if (!body.ok || count > 32) return true;
        if (seq <= last_recv_enemies_seq_) return true;
        last_recv_enemies_seq_ = seq;

        std::map<uint64_t, WorldEnemySnapshot> fresh;
        for (uint8_t i = 0; i < count; ++i) {
            WorldEnemySnapshot snap{};
            snap.host_guid = body.u64();
            snap.x = body.f32();
            snap.y = body.f32();
            snap.z = body.f32();
            snap.yaw = body.f32();
            snap.hp = body.f32();
            snap.max_hp = body.f32();
            const uint8_t flags = body.u8();
            if (!body.ok) return true;
            snap.shield_alive = (flags & 1u) != 0;
            snap.dead = (flags & 2u) != 0;
            snap.last_seen_ms = nowMs;
            if (snap.host_guid != 0) {
                fresh[snap.host_guid] = snap;
            }
        }
        recv_host_enemies_.swap(fresh);
        return true;
    }

    if (pktType == sync::kPktClientEnemyHit) {
        if (active_role_ != net::TransportRole::Host) return true;
        ClientEnemyHitEvent ev{};
        ev.host_guid = body.u64();
        ev.damage = body.f32();
        ev.strip_shield = (body.u8() != 0);
        ev.hit_id = body.u32();
        ev.hit_epoch = body.u32();
        if (!body.ok || ev.host_guid == 0) return true;
        if (ev.damage < 0.0f) ev.damage = 0.0f;
        if (ev.damage > 50000.0f) ev.damage = 50000.0f;
        ev.from_peer = fromPeer;
        ev.first_seen_ms = nowMs;
        // Exactly-once: duplicate (peer, epoch, id) is a no-op, never re-queued.
        if (ev.hit_id != 0) {
            auto& ledger = peer_hit_ledgers_[fromPeer];
            if (ledger.IsApplied(ev.hit_epoch, ev.hit_id)) return true;
            for (const auto& q : pending_client_enemy_hits_) {
                if (q.from_peer == ev.from_peer && q.hit_epoch == ev.hit_epoch && q.hit_id == ev.hit_id) {
                    return true;
                }
            }
        }
        if (pending_client_enemy_hits_.size() >= 64) {
            // Reclaim one expired never-applied slot; otherwise drop the new packet
            // (never an applied one) and count it as dropped.
            bool reclaimed = false;
            for (auto it = pending_client_enemy_hits_.begin(); it != pending_client_enemy_hits_.end(); ++it) {
                if (!it->applied && it->first_seen_ms != 0 && nowMs >= it->first_seen_ms + 5000) {
                    UpsertHitDetailLocked(*it, false, 0.0, nowMs);
                    ++real_client_hits_expired_;
                    pending_client_enemy_hits_.erase(it);
                    reclaimed = true;
                    break;
                }
            }
            if (!reclaimed) {
                ++real_client_hits_dropped_;
                return true;
            }
        }
        pending_client_enemy_hits_.push_back(ev);
        return true;
    }

    if (pktType == sync::kPktPlayerRevive) {
        const uint8_t kind = body.u8();
        const float px = body.f32();
        const float py = body.f32();
        const float pz = body.f32();
        if (!body.ok) return true;
        if (kind == 1) {
            pending_hud_banner_ = "Co-op Partner Revived (Second Wind)!";
        }
        if (active_role_ == net::TransportRole::Host && transport_ && sync_node_) {
            sync::WireWriter rw;
            rw.u8(kind); rw.f32(px); rw.f32(py); rw.f32(pz);
            const sync::Bytes pkt = sync::FramePacket(sync::kPktPlayerRevive, sync_node_->WorldEpoch(), rw.b);
            for (uint32_t pid : transport_->ConnectedPeers()) {
                if (pid != fromPeer) {
                    transport_->Send(pid, net::kChannelControlAndStory, net::SendMode::Reliable, pkt.data(), pkt.size());
                }
            }
        }
        return true;
    }

    if (pktType == sync::kPktEntityFact) {
        SyncedEntityFact ef{};
        ef.entity_guid = body.u64();
        ef.key_hash = body.u64();
        ef.kind = body.u8();
        if (ef.kind == 1) {
            ef.bool_val = body.u8();
        } else if (ef.kind == 2) {
            ef.double_val = body.f64();
        } else if (ef.kind == 3) {
            ef.str_val = body.str(256);
        } else {
            return true;
        }
        ef.key_name = body.str(160);
        if (!body.ok || ef.entity_guid == 0 || ef.key_hash == 0) return true;
        const auto key = std::make_pair(ef.entity_guid, ef.key_hash);
        auto it = synced_entity_facts_.find(key);
        if (it != synced_entity_facts_.end() && it->second.SameValue(ef)) {
            return true;
        }
        synced_entity_facts_[key] = ef;
        auto& nl = GetNorthlightLua();
        const bool onTargetEp = (active_role_ != net::TransportRole::Client) ||
            (puppet_state_.in_world &&
             (sync_node_ == nullptr || sync_node_->EpisodeName().empty() ||
              puppet_state_.current_episode == sync_node_->EpisodeName()));
        if (onTargetEp && nl.IsOnMainThread() && nl.HasLiveVm() && nl.InGameControllerActive() && !IsActivelyStreamingLevel()) {
            ScopedAtomicDepth guard(applying_remote_fact_depth_);
            if (nl.ApplyEntityFactDirect(ef.entity_guid, ef.key_hash, ef.kind, ef.bool_val, ef.double_val, ef.str_val)) {
                applied_entity_facts_[key] = ef;
                ++entity_facts_applied_;
                if (!ef.key_name.empty()) {
                    last_entity_fact_key_ = ef.key_name;
                }
            }
        }
        if (active_role_ == net::TransportRole::Host) {
            SendEntityFactPacketLocked(ef, fromPeer);
        }
        return true;
    }

    if (pktType == sync::kPktEntityFactSnap) {
        const uint32_t cnt = body.u32();
        if (!body.ok || cnt > 4096) return true;
        auto& nl = GetNorthlightLua();
        const bool onTargetEp = (active_role_ != net::TransportRole::Client) ||
            (puppet_state_.in_world &&
             (sync_node_ == nullptr || sync_node_->EpisodeName().empty() ||
              puppet_state_.current_episode == sync_node_->EpisodeName()));
        const bool canApply = onTargetEp && nl.IsOnMainThread() && nl.HasLiveVm() && nl.InGameControllerActive() && !IsActivelyStreamingLevel();
        ScopedAtomicDepth guard(applying_remote_fact_depth_);
        for (uint32_t i = 0; i < cnt; ++i) {
            SyncedEntityFact ef{};
            ef.entity_guid = body.u64();
            ef.key_hash = body.u64();
            ef.kind = body.u8();
            if (ef.kind == 1) {
                ef.bool_val = body.u8();
            } else if (ef.kind == 2) {
                ef.double_val = body.f64();
            } else if (ef.kind == 3) {
                ef.str_val = body.str(256);
            } else {
                break;
            }
            ef.key_name = body.str(160);
            if (!body.ok) break;
            if (ef.entity_guid == 0 || ef.key_hash == 0) continue;
            const auto key = std::make_pair(ef.entity_guid, ef.key_hash);
            synced_entity_facts_[key] = ef;
            if (canApply && nl.ApplyEntityFactDirect(ef.entity_guid, ef.key_hash, ef.kind, ef.bool_val, ef.double_val, ef.str_val)) {
                applied_entity_facts_[key] = ef;
                ++entity_facts_applied_;
                if (!ef.key_name.empty()) {
                    last_entity_fact_key_ = ef.key_name;
                }
            }
        }
        return true;
    }

    if (pktType == sync::kPktPlayerAction) {
        const uint8_t kind = body.u8();
        if (!body.ok) return true;
        if (kind == 1) {
            pending_remote_fire_cue_ = true;
            ++remote_weapon_fires_recv_;
        } else if (kind == 2) {
            ++player_deaths_observed_;
            pending_hud_banner_ = "Co-op Partner Died — Reloading Checkpoint...";
        }
        if (active_role_ == net::TransportRole::Host && transport_ && sync_node_) {
            sync::WireWriter aw;
            aw.u8(kind);
            const sync::Bytes pkt = sync::FramePacket(sync::kPktPlayerAction, sync_node_->WorldEpoch(), aw.b);
            const net::SendMode sm = (kind == 2) ? net::SendMode::Reliable : net::SendMode::Unreliable;
            const uint8_t ch = (kind == 2) ? net::kChannelControlAndStory : net::kChannelUnreliableState;
            for (uint32_t pid : transport_->ConnectedPeers()) {
                if (pid != fromPeer) {
                    transport_->Send(pid, ch, sm, pkt.data(), pkt.size());
                }
            }
        }
        return true;
    }

    if (pktType == sync::kPktPing) {
        const uint32_t seq = body.u32();
        const uint64_t origUs = body.u64();
        if (!body.ok || !transport_ || !sync_node_) return true;
        sync::WireWriter rw;
        rw.u32(seq);
        rw.u64(origUs);
        const sync::Bytes reply = sync::FramePacket(sync::kPktPong, sync_node_->WorldEpoch(), rw.b);
        const uint32_t dstPeer = (active_role_ == net::TransportRole::Client) ? net::kHostPeerId : fromPeer;
        transport_->Send(dstPeer, net::kChannelUnreliableState, net::SendMode::Unreliable, reply.data(), reply.size());
        return true;
    }

    if (pktType == sync::kPktPong) {
        const uint32_t seq = body.u32();
        const uint64_t origUs = body.u64();
        (void)seq;
        if (!body.ok) return true;
        LARGE_INTEGER qpc{}, freq{};
        ::QueryPerformanceCounter(&qpc);
        ::QueryPerformanceFrequency(&freq);
        const uint64_t nowUs = (freq.QuadPart > 0)
            ? static_cast<uint64_t>((static_cast<long double>(qpc.QuadPart) * 1000000.0L) / static_cast<long double>(freq.QuadPart))
            : (nowMs * 1000ULL);
        if (nowUs >= origUs) {
            const double rawRtt = static_cast<double>(nowUs - origUs) / 1000.0;
            // Discard level-load / SMB-stream stall outliers (> 1500ms) so live RTT stats reflect true network latency
            if (rawRtt > 1500.0 || IsActivelyStreamingLevel()) {
                return true;
            }
            const double rtt = std::clamp(rawRtt, 0.1, 1500.0);
            if (rtt_samples_ == 0) {
                rtt_last_ms_ = rtt;
                rtt_avg_ms_ = rtt;
                rtt_min_ms_ = rtt;
                rtt_max_ms_ = rtt;
                rtt_jitter_ms_ = 0.0;
            } else {
                const double diff = std::abs(rtt - rtt_last_ms_);
                rtt_jitter_ms_ = rtt_jitter_ms_ * 0.75 + diff * 0.25;
                rtt_last_ms_ = rtt;
                rtt_avg_ms_ = rtt_avg_ms_ * 0.75 + rtt * 0.25;
                if (rtt < rtt_min_ms_) rtt_min_ms_ = rtt;
                if (rtt > rtt_max_ms_) rtt_max_ms_ = rtt;
            }
            ++rtt_samples_;
            if (rtt_history_count_ < 32u) {
                rtt_history_[rtt_history_count_++] = static_cast<float>(rtt);
            } else {
                for (uint32_t i = 1; i < 32u; ++i) {
                    rtt_history_[i - 1] = rtt_history_[i];
                }
                rtt_history_[31] = static_cast<float>(rtt);
            }
        }
        return true;
    }

    return false;
}

void NetworkSession::TickRealWorldEnemiesAndReviveLocked(uint64_t nowMs) {
    auto& nl = GetNorthlightLua();
    if (!transport_ || !transport_->IsActive() || !sync_node_ ||
        !nl.IsOnMainThread() || !nl.InGameControllerActive() || !nl.HasLiveVm() ||
        nl.IsLoadingLevel() || !puppet_state_.in_world || puppet_state_.loading ||
        sync_node_->BarrierActive()) {
        return;
    }

    const bool remoteConnected = (active_role_ == net::TransportRole::Host)
        ? (!transport_->ConnectedPeers().empty())
        : (welcome_received_ && !transport_->ConnectedPeers().empty());
    if (!remoteConnected) {
        return;
    }

    // ---- 1. Co-op Player Downed / Second-Wind Revive Recovery + Real Active Enemy Snapshot ----
    const bool clearReviveInvuln = (revive_invuln_until_ms_ != 0 && nowMs >= revive_invuln_until_ms_);
    if (clearReviveInvuln) {
        revive_invuln_until_ms_ = 0;
    }

    std::string hostHitsLua = "{";
    if (active_role_ == net::TransportRole::Host && !pending_client_enemy_hits_.empty()) {
        for (const auto& h : pending_client_enemy_hits_) {
            char hbuf[192]{};
            std::snprintf(hbuf, sizeof(hbuf), "{g=\"%llx\",d=%.2f,s=%s,id=%u,ep=%u,ap=%s,q=%u},",
                          static_cast<unsigned long long>(h.host_guid),
                          h.damage,
                          h.strip_shield ? "true" : "false",
                          h.hit_id,
                          h.hit_epoch,
                          h.applied ? "false" : "true",
                          h.from_peer);
            hostHitsLua += hbuf;
        }
        // NOTE: entries are NOT cleared here anymore. Each hit is applied once
        // (bf.inflict_damage runs only when ap==true) and erased once verified
        // or expired (see merge below), so a streaming-flicker tick or a retry
        // can neither eat nor double-apply a client's damage packet.
    }
    hostHitsLua += "}";

    std::string script = "local clear_inv = ";
    script += clearReviveInvuln ? "true; " : "false; ";
    script += "local can_revive = ";
    script += (nowMs >= last_revive_ms_ + 15000) ? "true; " : "false; ";
    script += "local host_hits = " + hostHitsLua + "; ";
    script +=
        "local bf = require('bigfish'); "
        "local p = nl_player(); "
        "if not p then return {ok=false} end; "
        "if clear_inv then pcall(bf.health_invulnerable, p, false); end; "
        "local php = bf.health(p) or 100; "
        "local pmax = bf.max_health(p) or 100; "
        "local revived_now = false; "
        "if can_revive and pmax > 1 and php > 0 and (php / pmax) <= 0.12 then "
        "  pcall(bf.health_invulnerable, p, true); "
        "  pcall(bf.health_add, p, pmax * 0.65); "
        "  pcall(bf.hud_show_text, 'Co-op Second Wind! Partner Kept You In The Fight!', 4.0, 'top_center'); "
        "  revived_now = true; "
        "end; "
        "local okE, elist = pcall(bf.get_active_enemies); "
        "local eout = {}; local hits_applied = 0; local hits_detail = {}; "
        "if okE and type(elist) == 'table' then "
        "  for _, e in ipairs(elist) do "
        "    if e ~= nil and #eout < 24 then "
        "      local estr = tostring(e); "
        "      local ehex = string.lower(string.match(estr, '0x0*(%x+)') or ''); "
        "      for hi, h in ipairs(host_hits) do "
        "        if ehex == h.g then "
        "          local det = nil; "
        "          for _, d in ipairs(hits_detail) do if d.hit_id == (h.id or 0) and d.hit_epoch == (h.ep or 0) then det = d; break; end; end; "
        "          if det == nil then det = {hit_id=(h.id or 0), hit_epoch=(h.ep or 0), g=h.g, found=false, applied=false, stripped=false, dmg_want=(h.d or 0), bhp=0, ahp=0, verified=false, dmg_done=0}; hits_detail[#hits_detail+1] = det; end; "
        "          det.found = true; "
        "          local cur_hp = bf.health(e) or 0; "
        "          det.ahp = cur_hp; "
        "          if h.ap then "
        "          local hit_applied = false; "
        "          if h.s then "
        "            local okSh, shBefore = pcall(bf.darkness_shield_alive, e); "
        "            pcall(bf.darkness_shield_enabled, e, false); "
        "            local okSh2, shAfter = pcall(bf.darkness_shield_alive, e); "
        "            if okSh and shBefore == true and (not okSh2 or shAfter == false) then hit_applied = true; det.stripped = true; end; "
        "          end; "
        "          if h.d > 0.1 then "
        "            local bhp = bf.health(e) or 0; "
        "            local mhp = bf.max_health(e) or bhp; "
        "            local want_hp = math.max(0, bhp - h.d); "
        "            pcall(bf.inflict_damage, e, h.d, 0, 0, 'impact', 5, 'none', 180); "
        "            local ahp = bf.health(e) or 0; "
        "            if ahp > want_hp + 0.5 then "
        "              pcall(bf.health_invulnerable, e, false); "
        "              pcall(bf.health_remove, e, ahp - want_hp); "
        "              if (bf.health(e) or 0) > want_hp + 0.5 and mhp > 0 then pcall(bf.health_normalized, e, want_hp / mhp); end; "
        "            end; "
        "            ahp = bf.health(e) or 0; "
        "            det.bhp = bhp; det.ahp = ahp; "
        "            local done = math.max(0, bhp - ahp); "
        "            if done > det.dmg_done then det.dmg_done = done; end; "
        "            if ahp < bhp - 0.5 then hit_applied = true; end; "
        "          end; "
        "          if hit_applied then det.applied = true; det.verified = true; hits_applied = hits_applied + 1; end; "
        "          end; "
        "        end; "
        "      end; "
        "      local okP, ep = pcall(nl_world_position, e); "
        "      local okF, ef = pcall(nl_world_axis_z, e); "
        "      local okH, ehp = pcall(bf.health, e); "
        "      local okM, emax = pcall(bf.max_health, e); "
        "      local okS, esh = pcall(bf.darkness_shield_alive, e); "
        "      local okA, eal = pcall(nl_is_alive, e); "
        "      if okP and ep ~= nil then "
        "        table.insert(eout, { "
        "          ptr = estr, x = ep.x, y = ep.y, z = ep.z, "
        "          fx = (okF and ef) and ef.x or 0, fz = (okF and ef) and ef.z or 1, "
        "          hp = (okH and type(ehp) == 'number') and ehp or 0, "
        "          max_hp = (okM and type(emax) == 'number') and emax or 100, "
        "          shield = (okS and esh == true) and true or false, "
        "          alive = (okA and eal == true) and true or false "
        "        }); "
        "      end; "
        "    end; "
        "  end; "
        "end; "
        "return {ok=true, php=php, pmax=pmax, revived=revived_now, hits_applied=hits_applied, hits_detail=hits_detail, enemies=eout}";

    std::string outJson, outErr;
    if (!nl.EvalLuau(script, outJson, outErr)) {
        return;
    }
    const auto res = nlohmann::json::parse(outJson, nullptr, false);
    if (!res.is_object() || !res.value("ok", false)) return;

    const float curPhp = res.value("php", 100.0f);
    const float curPmax = res.value("pmax", 100.0f);
    const bool revivedNow = res.value("revived", false);

    if (revivedNow) {
        last_revive_ms_ = nowMs;
        revive_invuln_until_ms_ = nowMs + 4000;
        ++coop_revives_triggered_;
        sync::WireWriter rw;
        rw.u8(1);
        rw.f32(puppet_state_.local_x);
        rw.f32(puppet_state_.local_y);
        rw.f32(puppet_state_.local_z);
        const sync::Bytes pkt = sync::FramePacket(sync::kPktPlayerRevive, sync_node_->WorldEpoch(), rw.b);
        if (active_role_ == net::TransportRole::Client) {
            transport_->Send(net::kHostPeerId, net::kChannelControlAndStory, net::SendMode::Reliable, pkt.data(), pkt.size());
        } else {
            for (uint32_t pid : transport_->ConnectedPeers()) {
                transport_->Send(pid, net::kChannelControlAndStory, net::SendMode::Reliable, pkt.data(), pkt.size());
            }
        }
    } else if (local_was_dead_) {
        if (curPhp > 1.0f && (local_was_loading_checkpoint_ || (curPmax > 1.0f && curPhp >= curPmax * 0.5f))) {
            local_was_dead_ = false;
            local_was_loading_checkpoint_ = false;
            ++checkpoint_recoveries_;
            host_world_enemies_.clear();
            recv_host_enemies_.clear();
            client_host_to_local_enemy_.clear();
            client_last_enemy_hp_.clear();
            client_last_enemy_shield_.clear();
            pending_client_enemy_hits_.clear();
            if (active_role_ == net::TransportRole::Client) {
                pending_snap_to_host_ = true;
            }
            pending_hud_banner_ = "Checkpoint Reloaded — Co-op Resynced!";
        }
    } else if (curPmax > 1.0f && curPhp <= 0.01f) {
        local_was_dead_ = true;
        local_was_loading_checkpoint_ = false;
        ++player_deaths_observed_;
        sync::WireWriter dw;
        dw.u8(2u); // PlayerDied
        const sync::Bytes pkt = sync::FramePacket(sync::kPktPlayerAction, sync_node_->WorldEpoch(), dw.b);
        if (active_role_ == net::TransportRole::Client) {
            transport_->Send(net::kHostPeerId, net::kChannelControlAndStory, net::SendMode::Reliable, pkt.data(), pkt.size());
        } else {
            for (uint32_t pid : transport_->ConnectedPeers()) {
                transport_->Send(pid, net::kChannelControlAndStory, net::SendMode::Reliable, pkt.data(), pkt.size());
            }
        }
    }

    // Exactly-once accounting: each pending hit is applied once (never re-applied
    // on retry) and verified later by measured HP drop, shield strip, or a lethal
    // target dead/gone. Counters are disjoint: applied on first application
    // (intended damage), verified when measured (measured dmg_done), expired only
    // for never-applied hits, applied_unverified for applied-but-unmeasured hits
    // at expiry. A hit is never counted in both applied and expired.
    // Per-hit diagnostics accumulate in the rolling hit_detail_history_ (last 64)
    // and are never overwritten by an empty tick.
    {
        struct MergedDet {
            bool found = false;
            bool appliedTick = false;
            bool stripped = false;
            bool verifiedTick = false;
            double bhp = 0.0;
            double ahp = 0.0;
            double dmg = 0.0;
        };
        struct Key {
            uint32_t peer = 0;
            uint32_t epoch = 0;
            uint32_t id = 0;
            bool operator<(const Key& o) const {
                if (peer != o.peer) return peer < o.peer;
                if (epoch != o.epoch) return epoch < o.epoch;
                return id < o.id;
            }
        };
        std::map<Key, MergedDet> merged;
        if (res.contains("hits_detail") && res["hits_detail"].is_array()) {
            for (const auto& d : res["hits_detail"]) {
                if (!d.is_object()) continue;
                const uint32_t did = d.value("hit_id", 0u);
                const uint32_t dep = d.value("hit_epoch", 0u);
                if (did == 0) continue;
                // Peer is echoed when present; fall back to matching by (epoch, id).
                Key k{0, dep, did};
                if (d.contains("peer") && d["peer"].is_number_unsigned()) {
                    k.peer = d.value("peer", 0u);
                }
                auto& m = merged[k];
                m.found = m.found || d.value("found", false);
                m.appliedTick = m.appliedTick || d.value("applied", false);
                m.stripped = m.stripped || d.value("stripped", false);
                m.verifiedTick = m.verifiedTick || d.value("verified", false);
                const double bhp = d.value("bhp", 0.0);
                const double ahp = d.value("ahp", 0.0);
                if (bhp > m.bhp) m.bhp = bhp;
                m.ahp = ahp;
                const double dd = d.value("dmg_done", 0.0);
                if (dd > m.dmg) m.dmg = dd;
            }
        }
        auto findDet = [&](const ClientEnemyHitEvent& h) -> const MergedDet* {
            auto it = merged.find(Key{h.from_peer, h.hit_epoch, h.hit_id});
            if (it != merged.end()) return &it->second;
            // Legacy/peer-less echo: match by (epoch, id) across any peer.
            for (const auto& kv : merged) {
                if (kv.first.epoch == h.hit_epoch && kv.first.id == h.hit_id) return &kv.second;
            }
            return nullptr;
        };
        uint64_t newlyApplied = 0;
        double newlyAppliedDamage = 0.0;
        uint64_t newlyVerified = 0;
        double newlyVerifiedDamage = 0.0;
        for (auto& h : pending_client_enemy_hits_) {
            const MergedDet* det = findDet(h);
            const bool found = (det != nullptr && det->found);
            // First application: bf.inflict_damage ran once (ap==true tick).
            if (!h.applied && det != nullptr && det->appliedTick) {
                h.applied = true;
                h.bhp = static_cast<float>(det->bhp);
                h.ahp = static_cast<float>(det->ahp);
                h.applied_ms = nowMs;
                peer_hit_ledgers_[h.from_peer].MarkApplied(h.hit_epoch, h.hit_id, nowMs);
                ++newlyApplied;
                newlyAppliedDamage += static_cast<double>(h.damage);
            } else if (!h.applied && det != nullptr && det->stripped) {
                // Shield-only strip counts as the single application.
                h.applied = true;
                h.applied_ms = nowMs;
                peer_hit_ledgers_[h.from_peer].MarkApplied(h.hit_epoch, h.hit_id, nowMs);
                ++newlyApplied;
                newlyAppliedDamage += static_cast<double>(h.damage);
            }
            // Verification by measured HP drop, shield strip, or lethal dead/gone.
            if (h.applied && !h.verified) {
                bool meas = false;
                double done = 0.0;
                if (det != nullptr) {
                    if (det->stripped) {
                        meas = true;
                        done = det->dmg;
                    } else if (det->dmg > 0.5) {
                        meas = true;
                        done = det->dmg;
                    } else if (found && h.bhp > 0.0f && det->ahp < h.bhp - 0.5) {
                        meas = true;
                        done = static_cast<double>(h.bhp) - det->ahp;
                    }
                    if (found) {
                        h.ahp = static_cast<float>(det->ahp);
                        if (h.bhp == 0.0f && det->bhp > 0.0) h.bhp = static_cast<float>(det->bhp);
                    }
                }
                if (!meas && !found && h.damage > 500.0f) {
                    // Lethal hit: target dead/gone after application.
                    meas = true;
                    done = (h.bhp > 0.0f) ? static_cast<double>(h.bhp) : static_cast<double>(h.damage);
                }
                if (meas) {
                    h.verified = true;
                    if (done < 0.0) done = 0.0;
                    peer_hit_ledgers_[h.from_peer].MarkVerified(h.hit_epoch, h.hit_id);
                    ++newlyVerified;
                    newlyVerifiedDamage += done;
                    UpsertHitDetailLocked(h, found, done, nowMs);
                } else if (found || det != nullptr) {
                    UpsertHitDetailLocked(h, found, (det != nullptr) ? det->dmg : 0.0, nowMs);
                }
            } else if (det != nullptr) {
                UpsertHitDetailLocked(h, found, det->dmg, nowMs);
            }
        }
        real_client_hits_applied_ += newlyApplied;
        real_client_damage_applied_ += newlyAppliedDamage;
        real_client_hits_verified_ += newlyVerified;
        real_client_damage_verified_ += newlyVerifiedDamage;
        // Sweep: verified hits leave the queue; expired ones are disjoint from applied.
        std::vector<ClientEnemyHitEvent> stillPending;
        stillPending.reserve(pending_client_enemy_hits_.size());
        for (auto& h : pending_client_enemy_hits_) {
            if (h.verified) continue;
            const bool expired = (h.first_seen_ms != 0 && nowMs >= h.first_seen_ms + 5000);
            if (!expired) {
                stillPending.push_back(h);
                continue;
            }
            UpsertHitDetailLocked(h, false, 0.0, nowMs);
            if (!h.applied) {
                ++real_client_hits_expired_;
            } else {
                ++real_client_hits_applied_unverified_;
            }
        }
        pending_client_enemy_hits_.swap(stillPending);
        if (!hit_detail_history_.empty()) {
            nlohmann::json arr = nlohmann::json::array();
            for (const auto& jd : hit_detail_history_) arr.push_back(jd);
            last_hits_detail_json_ = arr.dump();
        }
    }

    std::vector<WorldEnemySnapshot> localList;
    if (res.contains("enemies") && res["enemies"].is_array()) {
        for (const auto& item : res["enemies"]) {
            if (!item.is_object()) continue;
            WorldEnemySnapshot s{};
            s.host_guid = ParseEntityHandleHex(item.value("ptr", ""));
            if (s.host_guid == 0) continue;
            s.x = item.value("x", 0.0f);
            s.y = item.value("y", 0.0f);
            s.z = item.value("z", 0.0f);
            s.yaw = std::atan2(item.value("fx", 0.0f), item.value("fz", 1.0f));
            s.hp = item.value("hp", 0.0f);
            s.max_hp = item.value("max_hp", 100.0f);
            s.shield_alive = item.value("shield", false);
            s.dead = !item.value("alive", true) || s.hp <= 0.01f;
            s.last_seen_ms = nowMs;
            localList.push_back(s);
        }
    }
    world_enemies_active_count_ = static_cast<uint32_t>(localList.size());

    // ---- 2. Host: publish authoritative real active enemies (plus 2s death tombstone) ----
    if (active_role_ == net::TransportRole::Host) {
        std::map<uint64_t, bool> seenNow;
        for (const auto& e : localList) {
            host_world_enemies_[e.host_guid] = e;
            seenNow[e.host_guid] = true;
        }
        // Mark enemies that vanished after being alive as dead for 2s so Client kills them too
        for (auto it = host_world_enemies_.begin(); it != host_world_enemies_.end();) {
            if (!seenNow[it->first]) {
                if (!it->second.dead) {
                    it->second.dead = true;
                    it->second.hp = 0.0f;
                    it->second.last_seen_ms = nowMs;
                    ++it;
                } else if (nowMs > it->second.last_seen_ms + 2000) {
                    it = host_world_enemies_.erase(it);
                } else {
                    ++it;
                }
            } else {
                ++it;
            }
        }

        if (!host_world_enemies_.empty()) {
            sync::WireWriter w;
            w.u32(++world_enemies_seq_);
            const uint8_t cnt = static_cast<uint8_t>(std::min<size_t>(host_world_enemies_.size(), 24));
            w.u8(cnt);
            uint8_t written = 0;
            for (const auto& kv : host_world_enemies_) {
                if (written >= cnt) break;
                const auto& e = kv.second;
                w.u64(e.host_guid);
                w.f32(e.x);
                w.f32(e.y);
                w.f32(e.z);
                w.f32(e.yaw);
                w.f32(e.hp);
                w.f32(e.max_hp);
                uint8_t flags = (e.shield_alive ? 1u : 0u) | (e.dead ? 2u : 0u);
                w.u8(flags);
                ++written;
            }
            const sync::Bytes pkt = sync::FramePacket(sync::kPktWorldEnemies, sync_node_->WorldEpoch(), w.b);
            for (uint32_t pid : transport_->ConnectedPeers()) {
                transport_->Send(pid, net::kChannelUnreliableState, net::SendMode::Unreliable, pkt.data(), pkt.size());
            }
        }
        world_enemies_matched_count_ = world_enemies_active_count_;
        return;
    }

    // ---- 3. Client: match local enemies to Host enemies (2-pass: exact GUID first), forward Client hits & lethal kills, reconcile Host state ----
    if (active_role_ == net::TransportRole::Client && !recv_host_enemies_.empty()) {
        std::map<uint64_t, const WorldEnemySnapshot*> localByGuid;
        for (const auto& le : localList) {
            localByGuid[le.host_guid] = &le;
        }
        std::map<uint64_t, bool> usedLocal;
        std::map<uint64_t, const WorldEnemySnapshot*> paired;

        // Pass 1: exact deterministic GlobalID matches (prevents nearest-neighbor from stealing another enemy's GUID!)
        for (const auto& kv : recv_host_enemies_) {
            const WorldEnemySnapshot& he = kv.second;
            auto exactIt = localByGuid.find(he.host_guid);
            if (exactIt != localByGuid.end() && !usedLocal[exactIt->first]) {
                paired[he.host_guid] = exactIt->second;
                usedLocal[exactIt->first] = true;
            }
        }
        // Pass 2: cached pairing (only if cached local GUID is still alive)
        for (const auto& kv : recv_host_enemies_) {
            const WorldEnemySnapshot& he = kv.second;
            if (paired.count(he.host_guid)) continue;
            auto mapIt = client_host_to_local_enemy_.find(he.host_guid);
            if (mapIt != client_host_to_local_enemy_.end()) {
                auto lit = localByGuid.find(mapIt->second);
                if (lit != localByGuid.end() && !usedLocal[lit->first]) {
                    paired[he.host_guid] = lit->second;
                    usedLocal[lit->first] = true;
                }
            }
        }
        // Pass 3: nearest-neighbor within 25m ONLY for never-before-paired Host enemies (never steal another enemy when our paired enemy died!)
        for (const auto& kv : recv_host_enemies_) {
            const WorldEnemySnapshot& he = kv.second;
            if (paired.count(he.host_guid) || client_host_to_local_enemy_.count(he.host_guid)) continue;
            float bestDist2 = 25.0f * 25.0f;
            const WorldEnemySnapshot* best = nullptr;
            for (const auto& le : localList) {
                if (usedLocal[le.host_guid]) continue;
                const float dx = le.x - he.x;
                const float dy = le.y - he.y;
                const float dz = le.z - he.z;
                const float d2 = dx * dx + dy * dy + dz * dz;
                if (d2 < bestDist2) {
                    bestDist2 = d2;
                    best = &le;
                }
            }
            if (best) {
                paired[he.host_guid] = best;
                usedLocal[best->host_guid] = true;
            }
        }

        uint32_t matchedCount = 0;
        std::string reconcileLua = "local bf = require('bigfish'); local okB, bonsai = pcall(require, 'bonsai'); local okE, elist = pcall(bf.get_active_enemies); if not okE or type(elist) ~= 'table' then return 0 end; local bys = {}; for _, e in ipairs(elist) do local hx = string.lower(string.match(tostring(e), '0x0*(%x+)') or ''); if #hx > 0 then bys[hx] = e; end end; local n = 0; ";
        bool anyReconcile = false;

        // Detect Client lethal kills / shadow dispersals where previously-matched enemies left bf.get_active_enemies().
        // Ignore mass streaming unloads (> 6 on one tick) or the 1.5s window after a bulk episode fact snapshot,
        // and ALWAYS zero out vanished entries in client_last_enemy_hp_ so they never accumulate across ticks!
        std::vector<std::pair<uint64_t, float>> vanishedKills;
        const bool afterBulkFacts = (last_engine_fact_apply_ms_ != 0 && nowMs < last_engine_fact_apply_ms_ + 1500);
        for (const auto& kv : recv_host_enemies_) {
            const WorldEnemySnapshot& he = kv.second;
            if (paired.count(he.host_guid)) continue;
            auto prevHpIt = client_last_enemy_hp_.find(he.host_guid);
            if (!he.dead && he.hp > 1.0f && prevHpIt != client_last_enemy_hp_.end() && prevHpIt->second > 1.0f) {
                const float ldx = he.x - puppet_state_.local_x;
                const float ldy = he.y - puppet_state_.local_y;
                const float ldz = he.z - puppet_state_.local_z;
                if (ldx * ldx + ldy * ldy + ldz * ldz < 75.0f * 75.0f) {
                    vanishedKills.push_back({he.host_guid, std::max(prevHpIt->second, he.hp)});
                }
            }
        }
        if (!vanishedKills.empty()) {
            const bool sendKills = !afterBulkFacts && vanishedKills.size() <= 6;
            for (const auto& vk : vanishedKills) {
                client_last_enemy_hp_[vk.first] = 0.0f;
                if (sendKills) {
                    const uint32_t hid = NextClientHitIdLocked();
                    sync::WireWriter hw;
                    hw.u64(vk.first);
                    hw.f32(vk.second + 5000.0f);
                    hw.u8(1u); // strip shield + lethal kill
                    hw.u32(hid);
                    hw.u32(client_hit_epoch_);
                    const sync::Bytes pkt = sync::FramePacket(sync::kPktClientEnemyHit, sync_node_->WorldEpoch(), hw.b);
                    transport_->Send(net::kHostPeerId, net::kChannelControlAndStory, net::SendMode::Reliable, pkt.data(), pkt.size());
                    ++real_client_hits_sent_;
                }
            }
        }

        for (const auto& kv : recv_host_enemies_) {
            const WorldEnemySnapshot& he = kv.second;
            auto pit = paired.find(he.host_guid);
            const WorldEnemySnapshot* matched = (pit != paired.end()) ? pit->second : nullptr;
            if (!matched) continue;

            client_host_to_local_enemy_[he.host_guid] = matched->host_guid;
            ++matchedCount;

            // Detect Client's OWN real damage / flashlight shield burn BEFORE applying Host state!
            float clientDealt = 0.0f;
            bool clientStrippedShield = false;
            auto prevHpIt = client_last_enemy_hp_.find(he.host_guid);
            if (prevHpIt != client_last_enemy_hp_.end() && !he.dead) {
                if (matched->dead && prevHpIt->second > 1.0f) {
                    clientDealt = std::max(prevHpIt->second, he.hp) + 5000.0f;
                } else if (matched->hp < prevHpIt->second - 1.0f) {
                    clientDealt = prevHpIt->second - matched->hp;
                }
            }
            auto prevShIt = client_last_enemy_shield_.find(he.host_guid);
            if (prevShIt != client_last_enemy_shield_.end() && !he.dead) {
                if (prevShIt->second && !matched->shield_alive) {
                    clientStrippedShield = true;
                }
            }

            if (clientDealt > 1.0f || clientStrippedShield) {
                const uint32_t hid = NextClientHitIdLocked();
                sync::WireWriter hw;
                hw.u64(he.host_guid);
                hw.f32(clientDealt);
                hw.u8(clientStrippedShield ? 1u : 0u);
                hw.u32(hid);
                hw.u32(client_hit_epoch_);
                const sync::Bytes pkt = sync::FramePacket(sync::kPktClientEnemyHit, sync_node_->WorldEpoch(), hw.b);
                transport_->Send(net::kHostPeerId, net::kChannelControlAndStory, net::SendMode::Reliable, pkt.data(), pkt.size());
                ++real_client_hits_sent_;
                if (clientStrippedShield) ++real_shield_strips_sent_;
            }

            // Reconcile Client's local enemy to Host's authoritative HP, shield, death, and position
            char eHex[32]{};
            std::snprintf(eHex, sizeof(eHex), "%llx", static_cast<unsigned long long>(matched->host_guid));
            const float dx = he.x - matched->x;
            const float dy = he.y - matched->y;
            const float dz = he.z - matched->z;
            const float dist2 = dx * dx + dy * dy + dz * dz;

            if (he.dead && !matched->dead) {
                char buf[384]{};
                std::snprintf(buf, sizeof(buf),
                              "local e = bys[\"%s\"]; if e then "
                              "pcall(bf.darkness_shield_enabled, e, false); pcall(bf.health_invulnerable, e, false); "
                              "pcall(bf.inflict_damage, e, 99999.0, 0, 0, 'impact', 5, 'none', 180); "
                              "pcall(bf.health_normalized, e, 0); n=n+1; end; ",
                              eHex);
                reconcileLua += buf;
                anyReconcile = true;
            } else if (!he.dead) {
                const bool needStripShield = (!he.shield_alive && matched->shield_alive);
                const bool needDamage = (he.hp < matched->hp - 1.5f);
                const bool needMove = (dist2 > 3.0f * 3.0f && dist2 < 60.0f * 60.0f);
                if (needStripShield || needDamage || needMove) {
                    const float targetX = (dist2 > 64.0f) ? he.x : (matched->x + dx * 0.45f);
                    const float targetY = (dist2 > 64.0f) ? he.y : (matched->y + dy * 0.45f);
                    const float targetZ = (dist2 > 64.0f) ? he.z : (matched->z + dz * 0.45f);
                    std::string patch = "do local e = bys[\"" + std::string(eHex) + "\"]; if e then ";
                    if (needStripShield) {
                        patch += "pcall(bf.darkness_shield_enabled, e, false); ";
                    }
                    if (needDamage) {
                        char dbuf[360]{};
                        std::snprintf(dbuf, sizeof(dbuf),
                                      "local d=%.2f; local bh=bf.health(e) or 0; local mh=bf.max_health(e) or bh; local wh=math.max(0, bh-d); "
                                      "pcall(bf.inflict_damage, e, d, 0, 0, 'impact', 5, 'none', 180); "
                                      "local ah=bf.health(e) or 0; if ah > wh + 0.5 then pcall(bf.health_invulnerable, e, false); pcall(bf.health_remove, e, ah - wh); "
                                      "if (bf.health(e) or 0) > wh + 0.5 and mh > 0 then pcall(bf.health_normalized, e, wh / mh); end; end; ",
                                      matched->hp - he.hp);
                        patch += dbuf;
                    }
                    if (needMove) {
                        char mbuf[256]{};
                        std::snprintf(mbuf, sizeof(mbuf),
                                      "if okB and bonsai and bonsai.teleport_agent then "
                                      "pcall(bonsai.teleport_agent, e, vector(%.3f,%.3f,%.3f)); "
                                      "else pcall(nl_world_position, e, vector(%.3f,%.3f,%.3f)); end; ",
                                      targetX, targetY, targetZ, targetX, targetY, targetZ);
                        patch += mbuf;
                    }
                    patch += "n=n+1; end end; ";
                    reconcileLua += patch;
                    anyReconcile = true;
                }
            }

            client_last_enemy_hp_[he.host_guid] = (he.dead || matched->dead) ? 0.0f : std::min(matched->hp, he.hp);
            client_last_enemy_shield_[he.host_guid] = he.shield_alive && matched->shield_alive;
        }
        world_enemies_matched_count_ = matchedCount;

        if (anyReconcile) {
            reconcileLua += "return n";
            std::string oj, oe;
            nl.EvalLuau(reconcileLua, oj, oe);
        }
    } else if (active_role_ == net::TransportRole::Client) {
        world_enemies_matched_count_ = 0;
    }
}

void NetworkSession::Tick(uint64_t nowMs, uint64_t frameCounter) {
    std::lock_guard<std::mutex> lock(mu_);
    last_tick_ms_ = nowMs;
    if (recorder_) {
        recorder_->setFrame(static_cast<uint32_t>(frameCounter));
    }

    DrainCapturedFactsLocked();

    if (transport_ && transport_->IsActive() && sync_node_) {
        std::vector<net::IncomingPacket> pkts;
        std::vector<uint32_t> disconnected;
        transport_->Poll(nowMs, pkts, disconnected);

        if (active_role_ == net::TransportRole::Host) {
            for (uint32_t peerId : transport_->ConnectedPeers()) {
                if (peerId >= 1 && peerId < 4 &&
                    sync_node_->IsPeerAuthenticated(static_cast<int>(peerId)) &&
                    !sync_node_->IsPeerConnected(static_cast<int>(peerId))) {
                    if (puppet_state_.in_world && auto_config_applied_) {
                        size_t gAdded = 0, eAdded = 0;
                        HarvestExistingWorldFactsLocked(gAdded, eAdded);
                    }
                    sync_node_->HostHandlePeerJoin(static_cast<int>(peerId));
                    SendEntityFactSnapshotLocked(peerId);
                }
            }
            for (uint32_t peerId : disconnected) {
                if (peerId >= 1 && peerId < 4) {
                    sync_node_->HostHandlePeerLeave(static_cast<int>(peerId));
                    ClearPeerHitsLocked(peerId);
                    ForceUnbindPuppetInEngineLocked();
                }
            }
        } else if (active_role_ == net::TransportRole::Client) {
            if (!disconnected.empty()) {
                sync_node_->ClearRemotePuppetPose(0);
                ForceUnbindPuppetInEngineLocked();
                welcome_received_ = false;
                last_hello_sent_ms_ = 0;
            }
        }

        const bool curLoading = GetNorthlightLua().IsLoadingLevel();
        if (was_loading_level_ && !curLoading) {
            // Reset RTT min/max after level streaming finishes so post-load display reflects live network latency
            rtt_min_ms_ = rtt_max_ms_ = rtt_last_ms_;
            if (active_role_ == net::TransportRole::Client) {
                pending_snap_to_host_ = true;
                applied_engine_facts_.clear();
                applied_entity_facts_.clear();
            }
            last_applied_local_outfit_ = -99;
            last_applied_remote_outfit_ = -99;
        }
        was_loading_level_ = curLoading;
        if (local_was_dead_ && curLoading) {
            local_was_loading_checkpoint_ = true;
        }

        for (const auto& pkt : pkts) {
            const int fromSlot = (active_role_ == net::TransportRole::Client) ? 0 : static_cast<int>(pkt.from_peer);
            if (fromSlot < 0 || fromSlot >= 4) continue;
            bool handledAux = false;
            if (pkt.data.size() >= 15) {
                uint8_t ptype = 0;
                uint32_t wep = 0;
                sync::WireReader br(nullptr, 0);
                if (sync::UnframePacket(pkt.data.data(), pkt.data.size(), ptype, wep, br)) {
                    if (active_role_ == net::TransportRole::Host &&
                        ptype != sync::kPktHello &&
                        !sync_node_->IsPeerAuthenticated(fromSlot)) {
                        continue;
                    }
                    if (active_role_ == net::TransportRole::Client) {
                        if (ptype == sync::kPktReject) {
                            welcome_received_ = false;
                        } else if (ptype == sync::kPktWelcome ||
                                   (ptype == sync::kPktEventBatch && sync_node_->LastRejectCode() == 0)) {
                            welcome_received_ = true;
                        }
                    }
                    if (ptype == sync::kPktWorldEnemies ||
                        ptype == sync::kPktClientEnemyHit ||
                        ptype == sync::kPktPlayerRevive ||
                        ptype == sync::kPktEntityFact ||
                        ptype == sync::kPktEntityFactSnap ||
                        ptype == sync::kPktPlayerAction ||
                        ptype == sync::kPktPing ||
                        ptype == sync::kPktPong) {
                        handledAux = HandleCoopAuxiliaryPacketLocked(pkt.from_peer, ptype, br, nowMs);
                    }
                }
            }
            if (!handledAux) {
                // A new hello starts a fresh hit epoch for that peer: drop its
                // queued/applied hit keys so (epoch, id) pairs never collide
                // across sessions.
                if (active_role_ == net::TransportRole::Host && fromSlot >= 1 && fromSlot < 4 &&
                    pkt.data.size() >= 15) {
                    uint8_t helloType = 0;
                    uint32_t helloEpoch = 0;
                    sync::WireReader helloReader(nullptr, 0);
                    if (sync::UnframePacket(pkt.data.data(), pkt.data.size(), helloType, helloEpoch, helloReader) &&
                        helloType == sync::kPktHello) {
                        ClearPeerHitsLocked(static_cast<uint32_t>(fromSlot));
                    }
                }
                const bool wasConnected = (active_role_ == net::TransportRole::Host && fromSlot >= 1 && fromSlot < 4)
                    ? sync_node_->IsPeerConnected(fromSlot)
                    : false;
                sync_node_->OnPacket(fromSlot, pkt.data);
                if (active_role_ == net::TransportRole::Host && fromSlot >= 1 && fromSlot < 4 &&
                    sync_node_->IsPeerConnected(fromSlot) && !wasConnected) {
                    if (puppet_state_.in_world && auto_config_applied_) {
                        size_t gAdded = 0, eAdded = 0;
                        HarvestExistingWorldFactsLocked(gAdded, eAdded);
                    }
                    SendEntityFactSnapshotLocked(pkt.from_peer);
                }
            }
        }

        if (active_role_ == net::TransportRole::Client && !welcome_received_ &&
            (!sync_node_ || sync_node_->LastRejectCode() == 0) &&
            nowMs >= last_hello_sent_ms_ + 350) {
            SendHelloLocked();
        }

        if (nowMs >= next_50ms_) {
            next_50ms_ = nowMs + 50;
            sync_node_->PumpStreams(nowMs);
        }
        if (nowMs >= next_200ms_) {
            next_200ms_ = nowMs + 200;
            sync_node_->OwnershipTick(nowMs);
        }
        if (nowMs >= next_2000ms_) {
            next_2000ms_ = nowMs + 1000;
            sync_node_->SendDigests(nowMs);
        }

        if (nowMs >= next_40ms_ingame_) {
            next_40ms_ingame_ = nowMs + 40;
            TickCampaignFollowAndLoadingLocked(nowMs);
            TickInGameWorldLocked(nowMs);
            TickHotkeysLocked(nowMs);
            TickLatencyPingLocked(nowMs);
            TickAutoReconnectLocked(nowMs);
            UpdateDebugOverlayLocked();
        }
        if (nowMs >= next_80ms_world_enemies_) {
            next_80ms_world_enemies_ = nowMs + 80;
            TickRealWorldEnemiesAndReviveLocked(nowMs);
        }
    }
}

bool NetworkSession::SetGlobalFact(const std::string& name, const sync::FactValue& val, std::string& outReason) {
    std::lock_guard<std::mutex> lock(mu_);
    if (!sync_node_) {
        outReason = "sync_node not initialized";
        return false;
    }
    const uint64_t keyHash = sync::HashString64(name);
    if (sync_node_->FactFilter().IsLocalOnlyFact(name, keyHash)) {
        outReason = "local_only_fact_filtered";
        sync_node_->ActionSetGlobalFact(name, keyHash, val);
        return false;
    }
    const bool ok = sync_node_->ActionSetGlobalFact(name, keyHash, val);
    if (!ok) {
        outReason = "duplicate_or_suppressed";
        return false;
    }
    sync_node_->PumpStreams(::GetTickCount64());
    outReason = "committed";
    return true;
}

void NetworkSession::AdvanceQuest(uint32_t questId, int32_t stage) {
    std::lock_guard<std::mutex> lock(mu_);
    if (!sync_node_) return;
    sync_node_->ActionAdvanceQuest(questId, stage);
    sync_node_->PumpStreams(::GetTickCount64());
}

void NetworkSession::PublishPose(const sync::PuppetPose& pose) {
    std::lock_guard<std::mutex> lock(mu_);
    if (!sync_node_) return;
    sync_node_->PublishLocalPuppetPose(::GetTickCount64(), pose);
}

bool NetworkSession::SampleRemotePose(uint8_t slot, sync::PuppetPose& outPose) const {
    std::lock_guard<std::mutex> lock(mu_);
    if (!sync_node_) return false;
    return sync_node_->SampleRemotePuppetPose(slot, ::GetTickCount64(), outPose);
}

void NetworkSession::BeginLevelTransition(const std::string& world, const std::string& episode, const std::string& jumpPoint) {
    std::lock_guard<std::mutex> lock(mu_);
    if (!sync_node_) return;
    ForceUnbindPuppetInEngineLocked(false);
    in_world_ready_load_epoch_.store(UINT64_MAX, std::memory_order_release);
    applied_engine_facts_.clear();
    synced_entity_facts_.clear();
    applied_entity_facts_.clear();
    enemy_bindings_.clear();
    sync_node_->HostBeginLevelTransition(world, episode, jumpPoint);
    last_seen_world_epoch_ = sync_node_->WorldEpoch();
    sync_node_->PumpStreams(::GetTickCount64());
}

void NetworkSession::NotifyLevelReady() {
    std::lock_guard<std::mutex> lock(mu_);
    if (!sync_node_) return;
    sync_node_->NotifyLocalLevelReady();
    sync_node_->PumpStreams(::GetTickCount64());
}

std::string NetworkSession::DumpFlightRecord(const std::string& explicitPath) {
    std::lock_guard<std::mutex> lock(mu_);
    if (!recorder_ || !sync_node_) return "";
    sync_node_->WriteFlightDigestAndDetail(0, ::GetTickCount64());
    if (!explicitPath.empty()) {
        return recorder_->dump(explicitPath, cofr::kDumpManual) ? explicitPath : "";
    }
    if (!instance_dir_.empty()) {
        ::CreateDirectoryA((instance_dir_ + "\\flight").c_str(), nullptr);
    }
    return recorder_->dumpToDir(cofr::kDumpManual);
}

// ---- Phase 5B Stage 1-2: Remote Player Puppet MVP ----
std::string NetworkSession::PuppetStatusJson() {
    std::lock_guard<std::mutex> lock(mu_);
    TickInGameWorldLocked(::GetTickCount64());
    nlohmann::json j = {
        {"in_world", puppet_state_.in_world},
        {"loading", puppet_state_.loading},
        {"world", puppet_state_.current_world},
        {"episode", puppet_state_.current_episode},
        {"local_player_ptr", puppet_state_.local_player_ptr},
        {"local_avatar", puppet_state_.local_avatar},
        {"local_pos", {
            {"x", puppet_state_.local_x},
            {"y", puppet_state_.local_y},
            {"z", puppet_state_.local_z},
        }},
        {"local_rot", {
            {"qx", puppet_state_.local_qx},
            {"qy", puppet_state_.local_qy},
            {"qz", puppet_state_.local_qz},
            {"qw", puppet_state_.local_qw},
        }},
        {"puppet_bound", puppet_state_.puppet_bound},
        {"puppet_ptr", puppet_state_.puppet_ptr},
        {"puppet_label", puppet_state_.puppet_label},
        {"puppet_pos", {
            {"x", puppet_state_.puppet_x},
            {"y", puppet_state_.puppet_y},
            {"z", puppet_state_.puppet_z},
        }},
        {"puppet_rot", {
            {"qx", puppet_state_.puppet_qx},
            {"qy", puppet_state_.puppet_qy},
            {"qz", puppet_state_.puppet_qz},
            {"qw", puppet_state_.puppet_qw},
        }},
        {"puppet_hidden", puppet_state_.puppet_hidden},
        {"streaming_registered", puppet_state_.streaming_registered},
        {"poses_published", puppet_state_.poses_published},
        {"poses_applied", puppet_state_.poses_applied},
        {"disconnect_cleanups", puppet_state_.disconnect_cleanups},
        {"local_in_character_space", puppet_state_.local_in_character_space},
        {"local_ecs_ready", puppet_state_.local_ecs_ready},
        {"cs_transition", puppet_state_.cs_transition},
        {"cs_exit_pending", cs_exit_pending_},
        {"cs_exit_method", cs_exit_method_},
        {"cs_exit_result", cs_exit_result_},
        {"cs_exit_age_ms", (cs_exit_done_ms_ != 0 && ::GetTickCount64() >= cs_exit_done_ms_)
                               ? (::GetTickCount64() - cs_exit_done_ms_)
                               : 0},
        {"remote_in_character_space", puppet_state_.remote_in_character_space},
        {"remote_speed", puppet_state_.remote_speed},
        {"remote_aim_weight", puppet_state_.remote_aim_weight},
        {"remote_flashlight_boost", puppet_state_.remote_flashlight_boost},
        {"smooth_moves_applied", puppet_state_.smooth_moves_applied},
        {"teleport_snaps_applied", puppet_state_.teleport_snaps_applied},
        {"puppet_ecs_driving", puppet_ecs_driving_},
        {"active_remote_slots", puppet_state_.active_remote_slots},
        {"remote_weapon_fires_recv", remote_weapon_fires_recv_},
        {"mut_skip_puppet_transform", mut_skip_puppet_transform_.load(std::memory_order_relaxed)},
        {"last_eval_error", puppet_state_.last_eval_error},
    };
    return j.dump();
}

bool NetworkSession::TeleportLocalPlayerLocked(float x, float y, float z, std::string& outErr) {
    auto& nl = GetNorthlightLua();
    if (!nl.IsOnMainThread() || !nl.InGameControllerActive() || !nl.HasLiveVm()) {
        outErr = "not in active game world";
        return false;
    }
    char script[768]{};
    std::snprintf(
        script, sizeof(script),
        "local bf = require('bigfish'); local p = nl_player(); if not p then return false end; "
        "local cp = nl_world_position(p); local cr = nl_world_rotation(p); "
        "local dst = vector(%.3f, %.3f, %.3f); "
        "local ok_tm = pcall(bf.teleport_with_motion, p, cp, cr, dst, cr, 'dont_reset_temporal_filters'); "
        "if not ok_tm then pcall(nl_world_position, p, dst); end; "
        "pcall(nl_teleport, p); "
        "pcall(nl_show, p); pcall(nl_mesh_show, p); pcall(bf.hide_player_meshes, p, false); "
        "return nl_world_position(p)",
        x, y, z);
    std::string outJson;
    if (!nl.EvalLuau(script, outJson, outErr)) {
        return false;
    }
    uint64_t localGuid = ParseEntityHandleHex(puppet_state_.local_player_ptr);
    if (localGuid == 0) {
        std::string pj, pe;
        if (nl.EvalLuau("local p=nl_player(); return p and tostring(p) or ''", pj, pe)) {
            const auto j = nlohmann::json::parse(pj, nullptr, false);
            if (j.is_string()) localGuid = ParseEntityHandleHex(j.get<std::string>());
        }
    }
    if (localGuid != 0) {
        nl.SyncCharacterControllerTeleport(localGuid, x, y, z);
    }
    puppet_state_.local_x = x;
    puppet_state_.local_y = y;
    puppet_state_.local_z = z;
    return true;
}

bool NetworkSession::TeleportLocalPlayer(float x, float y, float z, std::string& outErr) {
    std::lock_guard<std::mutex> lock(mu_);
    if (!TeleportLocalPlayerLocked(x, y, z, outErr)) return false;
    TickInGameWorldLocked(::GetTickCount64());
    return true;
}

// Task 14: QA-driven one-shot engine clean-exit for the Mind Place void.
// Invokes the real character-space controller (manual_switch_to_real_world /
// request_transition) on the engine's live Lua VMs exactly once per character
// space entry. Reports the winning VM/method or an honest no_path detail;
// it never writes fallback facts or teleports.
std::string NetworkSession::RequestMindPlaceCleanExit() {
    std::lock_guard<std::mutex> lock(mu_);
    return RequestMindPlaceCleanExitLocked(::GetTickCount64());
}

std::string NetworkSession::RequestMindPlaceCleanExitLocked(uint64_t nowMs) {
    nlohmann::json j;
    j["cmd"] = "mindplace.clean_exit";
    if (cs_clean_exit_sent_) {
        j["ok"] = false;
        j["error"] = "already_attempted_this_entry";
        j["method"] = cs_exit_method_;
        j["result"] = cs_exit_result_;
        j["attempt_ms"] = cs_exit_attempt_ms_;
        return j.dump();
    }
    auto& nl = GetNorthlightLua();
    if (!nl.IsOnMainThread() || !nl.HasLiveVm()) {
        j["ok"] = false;
        j["error"] = "not in active game world";
        return j.dump();
    }
    cs_clean_exit_sent_ = true;
    cs_exit_attempt_ms_ = nowMs;
    std::string method, detail;
    const bool ok = nl.TryMindPlaceCleanExit(method, detail);
    cs_exit_done_ms_ = ::GetTickCount64();
    cs_exit_method_ = method;
    // Keep the stored result bounded; the full per-VM detail goes to the
    // bridge caller (and the QA evidence file), not the status ring.
    cs_exit_result_ = ok ? ("called:" + method)
                         : ("no_path:" + (detail.size() > 1500 ? detail.substr(0, 1500) : detail));
    j["ok"] = ok;
    j["method"] = method;
    const nlohmann::json parsed = nlohmann::json::parse(detail, nullptr, false);
    const nlohmann::json detailJson = parsed.is_discarded() ? nlohmann::json(detail) : parsed;
    // The bridge pipe caps responses at 64KB; keep the evidence detail but
    // never overflow the channel.
    std::string detailStr = detailJson.dump();
    if (detailStr.size() > 60000) detailStr.resize(60000);
    j["detail"] = nlohmann::json::parse(detailStr, nullptr, false);
    if (j["detail"].is_discarded()) j["detail"] = detailStr;
    j["attempt_ms"] = cs_exit_attempt_ms_;
    if (!ok && method.empty()) j["error"] = "no_path";
    return j.dump();
}

// Task 14: read-only global-table probe (no chunk compile, no engine calls).
std::string NetworkSession::RequestMindPlaceProbeGlobals() {
    std::lock_guard<std::mutex> lock(mu_);
    nlohmann::json j;
    j["cmd"] = "mindplace.probe_globals";
    auto& nl = GetNorthlightLua();
    std::string detail;
    const bool ok = nl.ProbeGlobalNames(detail);
    j["ok"] = ok;
    const nlohmann::json parsed = nlohmann::json::parse(detail, nullptr, false);
    std::string detailStr = parsed.is_discarded() ? detail : parsed.dump();
    if (detailStr.size() > 120000) detailStr.resize(120000);
    j["detail"] = nlohmann::json::parse(detailStr, nullptr, false);
    if (j["detail"].is_discarded()) j["detail"] = detailStr;
    return j.dump();
}

// Task 14: report-only controller surface scan (no engine calls, repeatable).
std::string NetworkSession::RequestMindPlaceScan() {
    std::lock_guard<std::mutex> lock(mu_);
    return RequestMindPlaceScanLocked();
}

std::string NetworkSession::RequestMindPlaceScanLocked() {
    nlohmann::json j;
    j["cmd"] = "mindplace.scan_controllers";
    auto& nl = GetNorthlightLua();
    std::string detail;
    const bool ok = nl.ScanControllerSurface(detail);
    j["ok"] = ok;
    const nlohmann::json parsed = nlohmann::json::parse(detail, nullptr, false);
    std::string detailStr = parsed.is_discarded() ? detail : parsed.dump();
    if (detailStr.size() > 60000) detailStr.resize(60000);
    j["detail"] = nlohmann::json::parse(detailStr, nullptr, false);
    if (j["detail"].is_discarded()) j["detail"] = detailStr;
    return j.dump();
}

void NetworkSession::SetPuppetMutation(bool skipTransform) {
    mut_skip_puppet_transform_.store(skipTransform, std::memory_order_relaxed);
}

// ---- Phase 5B Stage 3: Host-Authoritative Combat & Enemy/AI Authority ----
uint32_t NetworkSession::SpawnCombatEnemy(
    float offsetX,
    float offsetZ,
    int32_t hp,
    int32_t darknessShield,
    bool essentialStoryNpc,
    std::string& outErr
) {
    std::lock_guard<std::mutex> lock(mu_);
    if (!sync_node_ || active_role_ != net::TransportRole::Host) {
        outErr = "only Host can spawn authoritative enemies";
        return 0;
    }
    const uint64_t nowMs = ::GetTickCount64();
    TickInGameWorldLocked(nowMs);
    const float wx = puppet_state_.local_x + offsetX;
    const float wy = puppet_state_.local_y;
    const float wz = puppet_state_.local_z + offsetZ;
    const int32_t xDm = static_cast<int32_t>(std::lround(wx * 10.0f));
    const int32_t yDm = static_cast<int32_t>(std::lround(wy * 10.0f));
    const int32_t zDm = static_cast<int32_t>(std::lround(wz * 10.0f));

    const uint32_t netId = sync_node_->HostSpawnCombatActor(xDm, yDm, zDm, hp, darknessShield, essentialStoryNpc);
    sync_node_->PumpStreams(nowMs);
    TickInGameWorldLocked(nowMs);
    return netId;
}

bool NetworkSession::CombatFlashlightBurn(uint32_t netId, int32_t burnAmount) {
    std::lock_guard<std::mutex> lock(mu_);
    if (!sync_node_) return false;
    const uint64_t nowMs = ::GetTickCount64();
    sync_node_->ActionFlashlightBurn(netId, burnAmount);
    sync_node_->PumpStreams(nowMs);
    TickInGameWorldLocked(nowMs);
    return true;
}

bool NetworkSession::CombatWeaponHit(uint32_t netId, int32_t damage) {
    std::lock_guard<std::mutex> lock(mu_);
    if (!sync_node_) return false;
    const uint64_t nowMs = ::GetTickCount64();
    sync_node_->ActionWeaponHit(netId, damage);
    sync_node_->PumpStreams(nowMs);
    TickInGameWorldLocked(nowMs);
    return true;
}

bool NetworkSession::CombatStoryKill(uint32_t netId) {
    std::lock_guard<std::mutex> lock(mu_);
    if (!sync_node_ || active_role_ != net::TransportRole::Host) return false;
    const uint64_t nowMs = ::GetTickCount64();
    sync_node_->ActionStoryKillActor(netId);
    sync_node_->PumpStreams(nowMs);
    TickInGameWorldLocked(nowMs);
    return true;
}

void NetworkSession::SetCombatMutation(bool skipEngineApply) {
    mut_skip_combat_apply_.store(skipEngineApply, std::memory_order_relaxed);
}

std::string NetworkSession::CombatStatusJson() {
    std::lock_guard<std::mutex> lock(mu_);
    TickInGameWorldLocked(::GetTickCount64());

    uint64_t shieldBlocked = 0;
    uint64_t essentialSaved = 0;
    uint64_t storyKills = 0;
    uint64_t actorsDigest = 0;
    nlohmann::json enemiesArr = nlohmann::json::array();

    if (sync_node_) {
        actorsDigest = sync_node_->ComputeCategoryDigest(1);
        const auto& ctrs = sync_node_->Counters();
        auto it1 = ctrs.find("hits_blocked_by_darkness_shield");
        if (it1 != ctrs.end()) shieldBlocked = it1->second;
        auto it2 = ctrs.find("essential_npc_death_prevented");
        if (it2 != ctrs.end()) essentialSaved = it2->second;
        auto it3 = ctrs.find("story_kills");
        if (it3 != ctrs.end()) storyKills = it3->second;

        for (const auto& kv : sync_node_->Entities()) {
            const auto& ent = kv.second;
            if (ent.type != sync::kEntActor || ent.ident < 0xC000u) continue;
            const auto bit = enemy_bindings_.find(ent.net_id);
            const bool bound = (bit != enemy_bindings_.end() && bit->second.engine_bound);
            enemiesArr.push_back({
                {"net_id", ent.net_id},
                {"owner", ent.owner},
                {"epoch", ent.epoch},
                {"synced_hp", ent.hp},
                {"synced_shield", ent.darkness_shield},
                {"dead", ent.dead},
                {"essential_story_npc", ent.essential_story_npc},
                {"engine_bound", bound},
                {"engine_ptr", bound ? bit->second.engine_ptr : ""},
                {"engine_label", bound ? bit->second.engine_label : ""},
                {"engine_hp", bound ? bit->second.engine_hp : 0.0f},
                {"engine_hidden", bound ? bit->second.engine_hidden : false},
                {"death_apply_count", bound ? bit->second.death_apply_count : 0u},
                {"world_pos", {
                    {"x", bound ? bit->second.world_x : (static_cast<float>(ent.x) * 0.1f)},
                    {"y", bound ? bit->second.world_y : puppet_state_.local_y},
                    {"z", bound ? bit->second.world_z : (static_cast<float>(ent.y) * 0.1f)},
                }},
            });
        }
    }

    char actorsHex[32]{};
    std::snprintf(actorsHex, sizeof(actorsHex), "0x%016llx", static_cast<unsigned long long>(actorsDigest));

    nlohmann::json j = {
        {"role", net::ToString(active_role_)},
        {"guest_spawner_disabled", puppet_state_.guest_spawner_disabled},
        {"mut_skip_combat_apply", mut_skip_combat_apply_.load(std::memory_order_relaxed)},
        {"hits_blocked_by_darkness_shield", shieldBlocked},
        {"essential_npc_death_prevented", essentialSaved},
        {"story_kills", storyKills},
        {"actors_digest", actorsHex},
        {"enemy_count", enemiesArr.size()},
        {"enemies", std::move(enemiesArr)},
        {"world_enemies_active", world_enemies_active_count_},
        {"world_enemies_matched", world_enemies_matched_count_},
        {"real_client_hits_sent", real_client_hits_sent_},
        {"real_client_hits_applied", real_client_hits_applied_},
        {"real_client_hits_verified", real_client_hits_verified_},
        {"real_client_hits_expired", real_client_hits_expired_},
        {"real_client_hits_applied_unverified", real_client_hits_applied_unverified_},
        {"real_client_hits_dropped", real_client_hits_dropped_},
        {"real_client_damage_applied", real_client_damage_applied_},
        {"real_client_damage_verified", real_client_damage_verified_},
        {"pending_client_hits", pending_client_enemy_hits_.size()},
        {"last_hits_detail", nlohmann::json::parse(last_hits_detail_json_, nullptr, false)},
        {"real_shield_strips_sent", real_shield_strips_sent_},
        {"coop_revives_triggered", coop_revives_triggered_},
        {"player_deaths_observed", player_deaths_observed_},
        {"checkpoint_recoveries", checkpoint_recoveries_},
        {"local_was_dead", local_was_dead_},
    };
    return j.dump();
}

// ---- Phase 5B Stage 4: Effect-Capture Story & GlobalFact Sync ----
void NetworkSession::SetStoryMutation(bool skipCapture) {
    mut_skip_fact_capture_.store(skipCapture, std::memory_order_relaxed);
}

std::string NetworkSession::StoryStatusJson() {
    std::lock_guard<std::mutex> lock(mu_);
    DrainCapturedFactsLocked();
    TickInGameWorldLocked(::GetTickCount64());

    nlohmann::json factsJson = nlohmann::json::object();
    nlohmann::json questsJson = nlohmann::json::object();
    uint64_t storyDigest = 0;
    size_t dedupDrops = 0;
    size_t localDrops = 0;

    size_t totalFacts = 0;
    if (sync_node_) {
        storyDigest = sync_node_->ComputeCategoryDigest(0);
        dedupDrops = sync_node_->FactFilter().DeduplicatedDrops();
        localDrops = sync_node_->FactFilter().LocalOnlyDrops();
        const auto& allFacts = sync_node_->GlobalFacts();
        totalFacts = allFacts.size();
        constexpr size_t kMaxFactsInRpc = 64;
        // Pass 1: prioritize named test/coop/mission/story facts so RPC stays well under 32 KB even after full save harvest
        for (const auto& kv : allFacts) {
            if (factsJson.size() >= kMaxFactsInRpc) break;
            const std::string fname = sync_node_->FactFilter().LookupName(kv.first);
            if (fname.rfind("hash:", 0) != 0 &&
                (fname.find("coop") != std::string::npos ||
                 fname.find("test") != std::string::npos ||
                 fname.find("missions/") != std::string::npos ||
                 fname.find("story") != std::string::npos ||
                 fname.find("cauldron") != std::string::npos ||
                 fname.find("brightfalls") != std::string::npos)) {
                factsJson[fname] = kv.second.ToReadableString();
            }
        }
        // Pass 2: fill remaining slots up to cap
        for (const auto& kv : allFacts) {
            if (factsJson.size() >= kMaxFactsInRpc) break;
            const std::string fname = sync_node_->FactFilter().LookupName(kv.first);
            if (!factsJson.contains(fname)) {
                factsJson[fname] = kv.second.ToReadableString();
            }
        }
        for (const auto& kv : sync_node_->QuestStages()) {
            questsJson[std::to_string(kv.first)] = kv.second;
        }
    }

    char storyHex[32]{};
    std::snprintf(storyHex, sizeof(storyHex), "0x%016llx", static_cast<unsigned long long>(storyDigest));

    nlohmann::json j = {
        {"story_digest", storyHex},
        {"facts_count", totalFacts},
        {"facts", std::move(factsJson)},
        {"quests", std::move(questsJson)},
        {"fact_dedup_drops", dedupDrops},
        {"fact_local_only_drops", localDrops},
        {"reentrant_hook_drops", reentrant_hook_drops_.load(std::memory_order_relaxed)},
        {"engine_facts_captured", engine_facts_captured_},
        {"engine_facts_applied", engine_facts_applied_},
        {"last_captured_fact", last_captured_fact_},
        {"last_applied_fact", last_applied_fact_},
        {"entity_facts_count", synced_entity_facts_.size()},
        {"entity_facts_captured", entity_facts_captured_},
        {"entity_facts_applied", entity_facts_applied_},
        {"last_entity_fact_key", last_entity_fact_key_},
        {"harvested_global_facts", harvested_global_facts_},
        {"harvested_entity_facts", harvested_entity_facts_},
        {"mut_skip_fact_capture", mut_skip_fact_capture_.load(std::memory_order_relaxed)},
    };
    return j.dump();
}

// ---- Phase 5B Stage 5: Level Transitions, Load Barriers & Canonical Host Saves ----
bool NetworkSession::CoopSaveHost(std::string& outPath, std::string& outErr) {
    std::lock_guard<std::mutex> lock(mu_);
    if (!sync_node_) {
        outErr = "sync_node not initialized";
        return false;
    }
    if (active_role_ != net::TransportRole::Host) {
        ++puppet_state_.guest_saves_suppressed;
        outErr = "guest_save_suppressed";
        return false;
    }
    sync_node_->HostSave();

    nlohmann::json factsJson = nlohmann::json::object();
    for (const auto& kv : sync_node_->GlobalFacts()) {
        factsJson[sync_node_->FactFilter().LookupName(kv.first)] = kv.second.ToReadableString();
    }
    nlohmann::json questsJson = nlohmann::json::object();
    for (const auto& kv : sync_node_->QuestStages()) {
        questsJson[std::to_string(kv.first)] = kv.second;
    }

    char storyHex[32]{};
    std::snprintf(storyHex, sizeof(storyHex), "0x%016llx",
                  static_cast<unsigned long long>(sync_node_->ComputeCategoryDigest(0)));

    nlohmann::json saveDoc = {
        {"format", "aw2_coop_canonical_host_save_v1"},
        {"world_epoch", sync_node_->WorldEpoch()},
        {"world_name", sync_node_->WorldName()},
        {"episode_name", sync_node_->EpisodeName()},
        {"jump_point", sync_node_->JumpPoint()},
        {"story_digest", storyHex},
        {"facts", std::move(factsJson)},
        {"quests", std::move(questsJson)},
    };
    const std::string text = saveDoc.dump(2);
    FILE* f = nullptr;
    if (fopen_s(&f, host_save_path_.c_str(), "wb") != 0 || !f) {
        outErr = "failed to open host save path: " + host_save_path_;
        return false;
    }
    std::fwrite(text.data(), 1, text.size(), f);
    std::fclose(f);
    outPath = host_save_path_;
    return true;
}

bool NetworkSession::CoopLoadHost(std::string& outErr) {
    std::lock_guard<std::mutex> lock(mu_);
    if (!sync_node_ || active_role_ != net::TransportRole::Host) {
        outErr = "only Host can load canonical co-op save";
        return false;
    }
    if (!sync_node_->HasSave()) {
        outErr = "no canonical host save recorded yet";
        return false;
    }
    applied_engine_facts_.clear();
    enemy_bindings_.clear();
    ForceUnbindPuppetInEngineLocked(false);
    if (!sync_node_->HostLoad()) {
        outErr = "HostLoad failed";
        return false;
    }
    last_seen_world_epoch_ = sync_node_->WorldEpoch();
    const uint64_t nowMs = ::GetTickCount64();
    sync_node_->PumpStreams(nowMs);
    TickInGameWorldLocked(nowMs);
    return true;
}

void NetworkSession::SetBarrierMutation(bool skipAutoReady) {
    mut_skip_barrier_ready_.store(skipAutoReady, std::memory_order_relaxed);
}

bool NetworkSession::TryInterceptGuestLuaSave() {
    std::lock_guard<std::mutex> lock(mu_);
    if (active_role_ == net::TransportRole::Client) {
        ++puppet_state_.guest_saves_suppressed;
        return true;
    }
    return false;
}

std::string NetworkSession::CoopStatusJson() {
    std::lock_guard<std::mutex> lock(mu_);
    TickInGameWorldLocked(::GetTickCount64());

    uint64_t transitions = 0;
    uint64_t barriersReleased = 0;
    uint64_t saves = 0;
    uint64_t loads = 0;
    if (sync_node_) {
        const auto& ctrs = sync_node_->Counters();
        if (auto it = ctrs.find("level_transitions"); it != ctrs.end()) transitions = it->second;
        if (auto it = ctrs.find("barriers_released"); it != ctrs.end()) barriersReleased = it->second;
        if (auto it = ctrs.find("saves"); it != ctrs.end()) saves = it->second;
        if (auto it = ctrs.find("loads"); it != ctrs.end()) loads = it->second;
    }

    nlohmann::json j = {
        {"role", net::ToString(active_role_)},
        {"in_world", puppet_state_.in_world},
        {"loading", puppet_state_.loading},
        {"engine_world", puppet_state_.current_world},
        {"engine_episode", puppet_state_.current_episode},
        {"world_epoch", sync_node_ ? sync_node_->WorldEpoch() : 0u},
        {"sync_world", sync_node_ ? sync_node_->WorldName() : ""},
        {"sync_episode", sync_node_ ? sync_node_->EpisodeName() : ""},
        {"sync_jump_point", sync_node_ ? sync_node_->JumpPoint() : ""},
        {"barrier_active", sync_node_ ? sync_node_->BarrierActive() : false},
        {"has_save", sync_node_ ? sync_node_->HasSave() : false},
        {"host_save_path", host_save_path_},
        {"guest_saves_suppressed", puppet_state_.guest_saves_suppressed},
        {"level_transitions", transitions},
        {"barriers_released", barriersReleased},
        {"saves", saves},
        {"loads", loads},
        {"puppet_bound", puppet_state_.puppet_bound},
        {"streaming_registered", puppet_state_.streaming_registered},
        {"hud_overlay_enabled", hud_overlay_enabled_},
        {"debug_menu_enabled", debug_menu_enabled_},
        {"overlay_hwnd", overlay_.OverlayHwndValue()},
        {"hotkey_f6_count", hotkey_f6_count_},
        {"hotkey_f7_count", hotkey_f7_count_},
        {"hotkey_f8_count", hotkey_f8_count_},
        {"hotkey_f9_count", hotkey_f9_count_},
        {"hotkey_f10_count", hotkey_f10_count_},
        {"password_protected", session_password_hash_ != 0},
        {"reject_reason", sync_node_ ? sync_node_->LastRejectReason() : ""},
        {"auto_reconnect", auto_reconnect_},
        {"reconnect_attempts", reconnect_attempts_},
        {"partner_model", partner_match_protagonist_ ? "match" : "crossover"},
        {"saga_outfit", local_saga_outfit_},
        {"alan_outfit", local_alan_outfit_},
        {"remote_outfit", remote_outfit_received_},
        {"rtt_ms", rtt_last_ms_},
        {"rtt_avg_ms", rtt_avg_ms_},
        {"rtt_samples", rtt_samples_},
        {"player_deaths_observed", player_deaths_observed_},
        {"checkpoint_recoveries", checkpoint_recoveries_},
        {"entity_facts_count", synced_entity_facts_.size()},
        {"harvested_global_facts", harvested_global_facts_},
        {"harvested_entity_facts", harvested_entity_facts_},
        {"mut_skip_barrier_ready", mut_skip_barrier_ready_.load(std::memory_order_relaxed)},
    };
    return j.dump();
}

std::string NetworkSession::StatusJson() const {
    std::lock_guard<std::mutex> lock(mu_);
    const bool active = transport_ && transport_->IsActive();
    net::TransportStats tstats{};
    std::vector<uint32_t> peers;
    std::string connInfo;
    uint16_t localPort = 0;
    uint64_t localId = node_token_;
    uint64_t lobbyId = 0;

    if (transport_) {
        tstats = transport_->Stats();
        peers = transport_->ConnectedPeers();
        connInfo = transport_->ConnectInfo();
        localPort = transport_->LocalPort();
        localId = transport_->LocalIdentity();
        lobbyId = transport_->LobbyId();
    }

    nlohmann::json factsJson = nlohmann::json::object();
    nlohmann::json questsJson = nlohmann::json::object();
    uint64_t storyDigest = 0;
    uint64_t actorsDigest = 0;
    uint32_t worldEpoch = 1;
    std::string worldName;
    std::string episodeName;
    std::string jumpPoint;
    bool barrierActive = false;
    size_t evLogSize = 0;
    uint32_t evExpected = 1;
    uint64_t repairs = 0;
    size_t dedupDrops = 0;
    size_t localDrops = 0;

    size_t totalFacts = 0;
    if (sync_node_) {
        worldEpoch = sync_node_->WorldEpoch();
        worldName = sync_node_->WorldName();
        episodeName = sync_node_->EpisodeName();
        jumpPoint = sync_node_->JumpPoint();
        barrierActive = sync_node_->BarrierActive();
        storyDigest = sync_node_->ComputeCategoryDigest(0);
        actorsDigest = sync_node_->ComputeCategoryDigest(1);
        evLogSize = sync_node_->EventLogSize();
        evExpected = sync_node_->EventExpected();
        repairs = sync_node_->RepairsCount();
        dedupDrops = sync_node_->FactFilter().DeduplicatedDrops();
        localDrops = sync_node_->FactFilter().LocalOnlyDrops();

        const auto& allFacts = sync_node_->GlobalFacts();
        totalFacts = allFacts.size();
        constexpr size_t kMaxFactsInRpc = 64;
        for (const auto& kv : allFacts) {
            if (factsJson.size() >= kMaxFactsInRpc) break;
            const std::string fname = sync_node_->FactFilter().LookupName(kv.first);
            if (fname.rfind("hash:", 0) != 0 &&
                (fname.find("coop") != std::string::npos ||
                 fname.find("test") != std::string::npos ||
                 fname.find("missions/") != std::string::npos ||
                 fname.find("story") != std::string::npos ||
                 fname.find("cauldron") != std::string::npos ||
                 fname.find("brightfalls") != std::string::npos)) {
                factsJson[fname] = kv.second.ToReadableString();
            }
        }
        for (const auto& kv : allFacts) {
            if (factsJson.size() >= kMaxFactsInRpc) break;
            const std::string fname = sync_node_->FactFilter().LookupName(kv.first);
            if (!factsJson.contains(fname)) {
                factsJson[fname] = kv.second.ToReadableString();
            }
        }
        for (const auto& kv : sync_node_->QuestStages()) {
            questsJson[std::to_string(kv.first)] = kv.second;
        }
    }

    char storyHex[32]{};
    char actorsHex[32]{};
    std::snprintf(storyHex, sizeof(storyHex), "0x%016llx", static_cast<unsigned long long>(storyDigest));
    std::snprintf(actorsHex, sizeof(actorsHex), "0x%016llx", static_cast<unsigned long long>(actorsDigest));

    nlohmann::json j = {
        {"active", active},
        {"transport_kind", net::ToString(active_kind_)},
        {"role", net::ToString(active_role_)},
        {"protocol_version", sync::kProtocolVersion},
        {"wire_version", sync::kWireVersion},
        {"connect_info", connInfo},
        {"local_port", localPort},
        {"local_identity", localId},
        {"lobby_id", lobbyId},
        {"node_token", node_token_},
        {"connected_peers", peers},
        {"welcome_received", welcome_received_},
        {"auto_config_applied", auto_config_applied_},
        {"auto_config_source", auto_config_source_},
        {"hud_overlay_enabled", hud_overlay_enabled_},
        {"debug_menu_enabled", debug_menu_enabled_},
        {"overlay_hwnd", overlay_.OverlayHwndValue()},
        {"password_protected", session_password_hash_ != 0},
        {"reject_code", sync_node_ ? sync_node_->LastRejectCode() : 0},
        {"reject_reason", sync_node_ ? sync_node_->LastRejectReason() : ""},
        {"auto_reconnect", auto_reconnect_},
        {"reconnect_attempts", reconnect_attempts_},
        {"partner_model", partner_match_protagonist_ ? "match" : "crossover"},
        {"saga_outfit", local_saga_outfit_},
        {"alan_outfit", local_alan_outfit_},
        {"remote_outfit", remote_outfit_received_},
        {"auto_dismiss_loading", auto_dismiss_loading_},
        {"active_sockets", net::ActiveTransportSocketCount()},
        {"latency", {
            {"rtt_ms", rtt_last_ms_},
            {"avg_ms", rtt_avg_ms_},
            {"min_ms", rtt_min_ms_},
            {"max_ms", rtt_max_ms_},
            {"jitter_ms", rtt_jitter_ms_},
            {"samples", rtt_samples_},
        }},
        {"transport_stats", {
            {"packets_sent", tstats.packets_sent},
            {"packets_received", tstats.packets_received},
            {"bytes_sent", tstats.bytes_sent},
            {"bytes_received", tstats.bytes_received},
            {"send_errors", tstats.send_errors},
            {"keepalives_sent", tstats.keepalives_sent},
            {"keepalives_received", tstats.keepalives_received},
            {"peer_timeouts", tstats.peer_timeouts},
            {"session_requests_accepted", tstats.session_requests_accepted},
            {"fragments_reassembled", tstats.fragments_reassembled},
        }},
        {"sync", {
            {"machine_id", sync_node_ ? sync_node_->Id() : 0},
            {"world_epoch", worldEpoch},
            {"world_name", worldName},
            {"episode_name", episodeName},
            {"jump_point", jumpPoint},
            {"barrier_active", barrierActive},
            {"story_digest", storyHex},
            {"actors_digest", actorsHex},
            {"event_log_size", evLogSize},
            {"event_expected", evExpected},
            {"repairs", repairs},
            {"fact_dedup_drops", dedupDrops},
            {"fact_local_only_drops", localDrops},
            {"facts_count", totalFacts},
            {"facts", std::move(factsJson)},
            {"quests", std::move(questsJson)},
        }},
    };
    return j.dump();
}

std::string NetworkSession::CompactSummaryJson() const {
    std::lock_guard<std::mutex> lock(mu_);
    const bool active = transport_ && transport_->IsActive();
    uint64_t storyDigest = sync_node_ ? sync_node_->ComputeCategoryDigest(0) : 0;
    char storyHex[32]{};
    std::snprintf(storyHex, sizeof(storyHex), "0x%016llx", static_cast<unsigned long long>(storyDigest));
    nlohmann::json j = {
        {"active", active},
        {"transport", net::ToString(active_kind_)},
        {"role", net::ToString(active_role_)},
        {"connect_info", transport_ ? transport_->ConnectInfo() : ""},
        {"peers", transport_ ? transport_->ConnectedPeers().size() : 0u},
        {"world_epoch", sync_node_ ? sync_node_->WorldEpoch() : 1u},
        {"story_digest", storyHex},
        {"facts_count", sync_node_ ? sync_node_->GlobalFacts().size() : 0u},
        {"puppet_bound", puppet_state_.puppet_bound},
    };
    return j.dump();
}

bool NetworkSession::SaveReloadState(hotreload::Writer& w) {
    std::lock_guard<std::mutex> lock(mu_);
    w.u8(static_cast<uint8_t>(active_kind_));
    w.u8(static_cast<uint8_t>(active_role_));
    w.u16(host_port_);
    w.u64(node_token_);
    w.str(client_target_);

    sync::Bytes syncBlob;
    if (sync_node_) {
        sync_node_->ExportReloadState(syncBlob);
    }
    w.bytes(syncBlob);
    return true;
}

bool NetworkSession::RestoreReloadState(hotreload::Reader& r) {
    std::lock_guard<std::mutex> lock(mu_);
    pending_kind_ = r.u8();
    pending_role_ = r.u8();
    pending_port_ = r.u16();
    pending_token_ = r.u64();
    pending_target_ = r.str();
    pending_sync_blob_ = r.bytes();
    if (!r.ok()) {
        has_pending_reload_ = false;
        return false;
    }
    if (pending_token_ != 0) {
        node_token_ = pending_token_;
    }
    has_pending_reload_ = true;
    return true;
}

void NetworkSession::ApplyRestoredTransport() {
    net::TransportKind kind = net::TransportKind::None;
    net::TransportRole role = net::TransportRole::None;
    uint16_t port = 0;
    std::string target;
    sync::Bytes blob;

    {
        std::lock_guard<std::mutex> lock(mu_);
        if (!has_pending_reload_) return;
        has_pending_reload_ = false;
        kind = static_cast<net::TransportKind>(pending_kind_);
        role = static_cast<net::TransportRole>(pending_role_);
        port = pending_port_;
        target = pending_target_;
        blob = std::move(pending_sync_blob_);
    }

    if (kind != net::TransportKind::None && role == net::TransportRole::Host) {
        std::string connInfo, err;
        StartHost(kind, port, connInfo, err);
    } else if (kind != net::TransportKind::None && role == net::TransportRole::Client && !target.empty()) {
        std::string err;
        StartClient(kind, target, err);
    }

    if (!blob.empty()) {
        std::lock_guard<std::mutex> lock(mu_);
        if (sync_node_) {
            sync_node_->ImportReloadState(blob.data(), blob.size());
            last_seen_world_epoch_ = sync_node_->WorldEpoch();
            sync_node_->PumpStreams(::GetTickCount64());
        }
    }
}

}  // namespace aw2::core
