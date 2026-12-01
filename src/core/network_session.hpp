#pragma once

#include <atomic>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include <hotreload/reload_state.h>

#include <nlohmann/json.hpp>

#include "core/coop_debug_overlay.hpp"
#include "net/transport.hpp"
#include "sync/aw2_sync_core.hpp"
#include "sync/client_hit_ledger.hpp"

namespace aw2::core {

struct InGamePuppetState {
    bool in_world = false;
    bool loading = false;
    std::string current_world;
    std::string current_episode;
    std::string local_player_ptr;
    std::string local_avatar;
    float local_x = 0.0f;
    float local_y = 0.0f;
    float local_z = 0.0f;
    float local_qx = 0.0f;
    float local_qy = 0.0f;
    float local_qz = 0.0f;
    float local_qw = 1.0f;

    bool puppet_bound = false;
    std::string puppet_ptr;
    std::string puppet_label;
    float puppet_x = 0.0f;
    float puppet_y = 0.0f;
    float puppet_z = 0.0f;
    float puppet_qx = 0.0f;
    float puppet_qy = 0.0f;
    float puppet_qz = 0.0f;
    float puppet_qw = 1.0f;
    bool puppet_hidden = true;
    bool streaming_registered = false;

    uint64_t poses_published = 0;
    uint64_t poses_applied = 0;
    uint64_t disconnect_cleanups = 0;
    uint64_t guest_saves_suppressed = 0;
    bool guest_spawner_disabled = false;
    bool local_in_character_space = false;
    bool local_ecs_ready = false;
    std::string cs_transition;
    bool remote_in_character_space = false;
    bool has_last_physical_pose = false;
    float last_physical_x = 0.0f;
    float last_physical_y = 0.0f;
    float last_physical_z = 0.0f;
    float last_physical_qx = 0.0f;
    float last_physical_qy = 0.0f;
    float last_physical_qz = 0.0f;
    float last_physical_qw = 1.0f;
    float remote_speed = 0.0f;
    float remote_aim_weight = 0.0f;
    bool remote_flashlight_boost = false;
    uint64_t smooth_moves_applied = 0;
    uint64_t teleport_snaps_applied = 0;
    uint32_t active_remote_slots = 0;
    std::string last_eval_error;
};

struct SyncedEntityFact {
    uint64_t entity_guid = 0;
    uint64_t key_hash = 0;
    uint8_t kind = 0; // 1=bool, 2=double, 3=string
    uint8_t bool_val = 0;
    double double_val = 0.0;
    std::string str_val;
    std::string key_name;

    bool SameValue(const SyncedEntityFact& o) const {
        if (kind != o.kind) return false;
        if (kind == 1) return bool_val == o.bool_val;
        if (kind == 2) return (double_val == o.double_val);
        if (kind == 3) return str_val == o.str_val;
        return true;
    }
};

struct InGameEnemyBinding {
    uint32_t net_id = 0;
    uint32_t pool_slot = 0;
    bool engine_bound = false;
    bool death_applied = false;
    std::string engine_ptr;
    std::string engine_label;
    float world_x = 0.0f;
    float world_y = 0.0f;
    float world_z = 0.0f;
    float engine_hp = 0.0f;
    bool engine_hidden = false;
    uint32_t death_apply_count = 0;
};

struct WorldEnemySnapshot {
    uint64_t host_guid = 0;
    float x = 0.0f;
    float y = 0.0f;
    float z = 0.0f;
    float yaw = 0.0f;
    float hp = 0.0f;
    float max_hp = 100.0f;
    bool shield_alive = false;
    bool dead = false;
    uint64_t last_seen_ms = 0;
};

struct ClientEnemyHitEvent {
    uint64_t host_guid = 0;
    float damage = 0.0f;
    bool strip_shield = false;
    uint32_t hit_id = 0;
    uint32_t hit_epoch = 0;
    uint32_t from_peer = 0;  // host-side key: (peer, hit_epoch, hit_id)
    uint64_t first_seen_ms = 0; // host-side receipt time; unverified hits retry until this age exceeds kClientHitRetryMs
    bool applied = false;
    bool verified = false;
    uint64_t applied_ms = 0;
    float bhp = 0.0f;
    float ahp = 0.0f;
};

class NetworkSession {
public:
    NetworkSession();
    ~NetworkSession();

    void ConfigureInstance(uint32_t slotIndex, const std::string& instanceDir);
    bool ApplyAutoConfigFromIni();

    bool StartHost(net::TransportKind kind, uint16_t port, std::string& outConnectInfo, std::string& outErr);
    bool StartClient(net::TransportKind kind, const std::string& target, std::string& outErr);
    bool RejoinSession(std::string& outErr);
    void SetSessionPassword(const std::string& password);
    void SetCosmeticConfig(const std::string& partnerModel, int sagaOutfit, int alanOutfit);
    void SetAutoReconnect(bool enabled);
    void Stop();

    void Tick(uint64_t nowMs, uint64_t frameCounter);

    // Sync actions exposed to RPC bridge & game hooks
    bool SetGlobalFact(const std::string& name, const sync::FactValue& val, std::string& outReason);
    void AdvanceQuest(uint32_t questId, int32_t stage);
    void PublishPose(const sync::PuppetPose& pose);
    bool SampleRemotePose(uint8_t slot, sync::PuppetPose& outPose) const;
    void BeginLevelTransition(const std::string& world, const std::string& episode, const std::string& jumpPoint);
    void NotifyLevelReady();
    std::string DumpFlightRecord(const std::string& explicitPath);

    // Phase 5B Stage 1-2: Remote Player Puppet MVP
    std::string PuppetStatusJson();
    bool TeleportLocalPlayer(float x, float y, float z, std::string& outErr);
    void SetPuppetMutation(bool skipTransform);
    // Task 14: one-shot C++ engine clean-exit for the Mind Place (QA-driven).
    // Calls the real character-space controller on the engine's live Lua VMs;
    // never falls back to fact/teleport guesses. Returns a JSON string with
    // ok/method/detail for the bridge caller.
    std::string RequestMindPlaceCleanExit();
    // Task 14: report-only deep scan of the live Lua VMs for controller
    // surface (nl_*/bf_* API names + fuzzy controller table fields). Never
    // calls engine functions. Returns a JSON string for the bridge caller.
    std::string RequestMindPlaceProbeGlobals();
    std::string RequestMindPlaceScan();

    // Phase 5B Stage 3: Host-Authoritative Combat & Enemy/AI Authority
    uint32_t SpawnCombatEnemy(float offsetX, float offsetZ, int32_t hp, int32_t darknessShield,
                              bool essentialStoryNpc, std::string& outErr);
    bool CombatFlashlightBurn(uint32_t netId, int32_t burnAmount);
    bool CombatWeaponHit(uint32_t netId, int32_t damage);
    bool CombatStoryKill(uint32_t netId);
    void SetCombatMutation(bool skipEngineApply);
    std::string CombatStatusJson();

    // Phase 5B Stage 4: Effect-Capture Story & GlobalFact Sync
    static void OnEngineFactHook(const char* key, uint64_t keyHash, uint8_t valueKind,
                                 const char* valueText, uint8_t fromLua);
    static void OnEngineEntityFactHook(uint64_t entityGuid, const char* optKey, uint64_t keyHash,
                                       uint8_t valueKind, const char* valueText, uint8_t fromLua);
    bool SetEntityFactDirect(uint64_t entityGuid, const std::string& keyName, uint8_t valueKind,
                             uint8_t boolVal, double doubleVal, const std::string& strVal, std::string& outErr);
    std::string HarvestWorldFactsJson();
    void SetStoryMutation(bool skipCapture);
    std::string StoryStatusJson();

    // Phase 5B Stage 5: Level Transitions, Load Barriers & Canonical Host Saves
    bool CoopSaveHost(std::string& outPath, std::string& outErr);
    bool CoopLoadHost(std::string& outErr);
    void SetBarrierMutation(bool skipAutoReady);
    void SetAllowBackgroundHotkeys(bool allow) { allow_bg_hotkeys_.store(allow, std::memory_order_relaxed); }
    bool TriggerHotkey(int vk);
    std::string CoopStatusJson();
    bool TryInterceptGuestLuaSave();

    std::string StatusJson() const;
    std::string CompactSummaryJson() const;

    // Hot-reload state persistence
    bool SaveReloadState(hotreload::Writer& w);
    bool RestoreReloadState(hotreload::Reader& r);
    void ApplyRestoredTransport();

private:
    struct CapturedFactItem {
        std::string key;
        sync::FactValue val;
    };
    struct CapturedEntityFactItem {
        SyncedEntityFact fact;
    };

    void InitSyncNodeLocked(int machineId, int numPlayers);
    void SendWirePacketLocked(int fromMachine, int toMachine, const sync::Bytes& packet);
    void SendHelloLocked();
    void EnqueueCapturedFact(const char* key, uint8_t valueKind, const char* valueText, uint8_t fromLua);
    void EnqueueCapturedEntityFact(uint64_t entityGuid, const char* optKey, uint64_t keyHash,
                                   uint8_t valueKind, const char* valueText, uint8_t fromLua);
    void DrainCapturedFactsLocked();
    void SendEntityFactPacketLocked(const SyncedEntityFact& f, uint32_t excludePeer = 0xFFFFFFFFu);
    void SendEntityFactSnapshotLocked(uint32_t toPeer);
    void HarvestExistingWorldFactsLocked(size_t& outGlobalAdded, size_t& outEntityAdded);
    bool IsActivelyStreamingLevel() const;
    void TickInGameWorldLocked(uint64_t nowMs);
    void TickCampaignFollowAndLoadingLocked(uint64_t nowMs);
    void TickRealWorldEnemiesAndReviveLocked(uint64_t nowMs);
    uint32_t NextClientHitIdLocked();
    void BumpClientHitEpochLocked();
    void ClearPeerHitsLocked(uint32_t peer);
    void UpsertHitDetailLocked(const ClientEnemyHitEvent& e, bool found, double dmg_done, uint64_t nowMs);
    bool HandleCoopAuxiliaryPacketLocked(uint32_t fromPeer, uint8_t pktType, sync::WireReader& body, uint64_t nowMs);
    void TickHotkeysLocked(uint64_t nowMs);
    bool HandleHotkeyLocked(int vk, uint64_t nowMs);
    void TickLatencyPingLocked(uint64_t nowMs);
    void TickAutoReconnectLocked(uint64_t nowMs);
    bool RejoinSessionLocked(std::string& outErr);
    void UpdateDebugOverlayLocked();
    void ForceUnbindPuppetInEngineLocked(bool hideInEngine = true);
    bool TeleportLocalPlayerLocked(float x, float y, float z, std::string& outErr);
    std::string RequestMindPlaceCleanExitLocked(uint64_t nowMs);
    std::string RequestMindPlaceScanLocked();
    void ApplySyncMissionFactsToEngineLocked(const std::string& targetEp = "");

    mutable std::mutex mu_;
    uint32_t slot_index_ = 0;
    uint64_t node_token_ = 0;
    std::string instance_dir_;
    std::string steam_dll_path_;

    std::unique_ptr<net::ITransport> transport_;
    std::unique_ptr<sync::SyncNode> sync_node_;
    std::unique_ptr<cofr::Recorder> recorder_;

    net::TransportKind active_kind_ = net::TransportKind::None;
    net::TransportRole active_role_ = net::TransportRole::None;
    uint16_t host_port_ = net::kDefaultUdpPort;
    std::string client_target_;

    uint64_t last_tick_ms_ = 0;
    uint64_t next_40ms_ingame_ = 0;
    uint64_t next_50ms_ = 0;
    uint64_t next_200ms_ = 0;
    uint64_t next_2000ms_ = 0;
    uint64_t last_hello_sent_ms_ = 0;
    bool welcome_received_ = false;

    // In-game puppet & combat state
    InGamePuppetState puppet_state_{};
    uint64_t last_local_pose_ms_ = 0;
    uint64_t last_force_show_ms_ = 0;
    uint64_t last_follow_trigger_ms_ = 0;
    uint64_t next_loading_poll_ms_ = 0;
    uint64_t next_host_early_poll_ms_ = 0;
    uint64_t loading_ready_since_ms_ = 0;
    uint64_t last_space_pulse_ms_ = 0;
    bool space_key_held_ = false;
    bool auto_dismiss_loading_ = false;
    bool hud_overlay_enabled_ = true;
    bool debug_menu_enabled_ = false;
    bool auto_config_applied_ = false;
    std::string auto_config_source_;
    bool host_was_in_world_at_start_ = false;
    bool has_received_remote_pose_ever_ = false;
    bool pending_snap_to_host_ = false;
    bool was_loading_level_ = false;
    std::string last_client_applied_episode_;
    bool announced_partner_connected_ = false;
    std::string host_last_synced_world_;
    std::string host_last_synced_episode_;
    std::string host_last_synced_jp_;
    std::string client_pending_follow_ep_;
    uint64_t client_pending_follow_since_ms_ = 0;
    bool prev_key_f6_ = false;
    bool prev_key_f7_ = false;
    bool prev_key_f8_ = false;
    bool prev_key_f9_ = false;
    bool prev_key_f10_ = false;
    bool prev_lmb_down_ = false;
    uint64_t hotkey_f6_count_ = 0;
    uint64_t hotkey_f7_count_ = 0;
    uint64_t hotkey_f8_count_ = 0;
    uint64_t hotkey_f9_count_ = 0;
    uint64_t hotkey_f10_count_ = 0;

    // Session password, mid-game auto-rejoin & per-player character/DLC outfit customization
    uint64_t session_password_hash_ = 0;
    bool auto_reconnect_ = true;
    net::TransportKind last_client_kind_ = net::TransportKind::None;
    std::string last_client_target_;
    uint64_t last_reconnect_attempt_ms_ = 0;
    uint64_t reconnect_attempts_ = 0;
    bool partner_match_protagonist_ = true;  // true = Saga+Saga / Alan+Alan; false = Crossover
    int local_saga_outfit_ = -1;             // -1 = Story Default, 0..10 = explicit Saga outfit
    int local_alan_outfit_ = -1;             // -1 = Story Default, 0..10 = explicit Alan outfit
    int last_applied_local_outfit_ = -99;
    int last_applied_remote_outfit_ = -99;
    int remote_outfit_received_ = -1;

    // Live device-to-device RTT latency telemetry (QPC microsecond ping/pong every 250ms)
    uint64_t next_250ms_ping_ = 0;
    uint32_t ping_seq_ = 0;
    double rtt_last_ms_ = -1.0;
    double rtt_avg_ms_ = -1.0;
    double rtt_min_ms_ = -1.0;
    double rtt_max_ms_ = -1.0;
    double rtt_jitter_ms_ = 0.0;
    uint64_t rtt_samples_ = 0;
    uint32_t rtt_history_count_ = 0;
    std::array<float, 32> rtt_history_{};
    CoopDebugOverlay overlay_{};
    uint64_t remote_weapon_fires_recv_ = 0;
    uint64_t player_deaths_observed_ = 0;
    uint64_t checkpoint_recoveries_ = 0;
    bool local_was_dead_ = false;
    bool local_was_loading_checkpoint_ = false;
    uint64_t last_weapon_fire_sent_ms_ = 0;
    bool pending_remote_fire_cue_ = false;
    bool puppet_ecs_driving_ = false;
    bool force_unstuck_tp_ = false;
    bool prev_local_in_cs_ = false;
    bool cs_exit_pending_ = false;
    uint64_t cs_exit_since_ms_ = 0;
    // Task 14 one-shot engine clean-exit state (mindplace.clean_exit).
    std::string cs_exit_method_;
    std::string cs_exit_result_;
    uint64_t cs_exit_attempt_ms_ = 0;
    uint64_t cs_exit_done_ms_ = 0;
    bool cs_clean_exit_sent_ = false;
    uint64_t cs_transition_out_since_ms_ = 0;
    uint64_t puppet_stuck_since_ms_ = 0;
    float puppet_stuck_ref_x_ = 0.0f;
    float puppet_stuck_ref_z_ = 0.0f;
    std::string pending_hud_banner_;
    std::string overlay_banner_text_;
    uint64_t overlay_banner_until_ms_ = 0;
    std::map<uint32_t, InGameEnemyBinding> enemy_bindings_;

    // Live entity-fact sync (doors, Angel Lamp light-shifters, Cult Stashes, Nursery Rhymes, pickups)
    std::map<std::pair<uint64_t, uint64_t>, SyncedEntityFact> synced_entity_facts_;
    std::map<std::pair<uint64_t, uint64_t>, SyncedEntityFact> applied_entity_facts_;
    std::mutex captured_entity_fact_mu_;
    std::vector<CapturedEntityFactItem> captured_entity_fact_queue_;
    uint64_t entity_facts_captured_ = 0;
    uint64_t entity_facts_applied_ = 0;
    uint64_t harvested_global_facts_ = 0;
    uint64_t harvested_entity_facts_ = 0;
    std::string last_entity_fact_key_;

    // Real campaign enemy replication (bf.get_active_enemies()) & co-op revive recovery
    uint64_t next_80ms_world_enemies_ = 0;
    uint64_t client_in_world_since_ms_ = 0;
    uint64_t last_engine_fact_apply_ms_ = 0;
    uint32_t world_enemies_seq_ = 0;
    uint32_t last_recv_enemies_seq_ = 0;
    std::map<uint64_t, WorldEnemySnapshot> host_world_enemies_;
    std::map<uint64_t, WorldEnemySnapshot> recv_host_enemies_;
    std::map<uint64_t, uint64_t> client_host_to_local_enemy_;
    std::map<uint64_t, float> client_last_enemy_hp_;
    std::map<uint64_t, bool> client_last_enemy_shield_;
    std::vector<ClientEnemyHitEvent> pending_client_enemy_hits_;
    uint32_t next_client_hit_id_ = 0;
    uint32_t client_hit_epoch_ = 1;
    std::map<uint32_t, sync::ClientHitLedger> peer_hit_ledgers_;
    std::vector<nlohmann::json> hit_detail_history_;
    uint64_t real_client_hits_sent_ = 0;
    uint64_t real_client_hits_applied_ = 0;
    uint64_t real_client_hits_verified_ = 0;
    uint64_t real_client_hits_expired_ = 0;
    uint64_t real_client_hits_applied_unverified_ = 0;
    uint64_t real_client_hits_dropped_ = 0;
    double real_client_damage_applied_ = 0.0;
    double real_client_damage_verified_ = 0.0;
    std::string last_hits_detail_json_ = "[]";
    uint64_t real_shield_strips_sent_ = 0;
    uint32_t world_enemies_active_count_ = 0;
    uint32_t world_enemies_matched_count_ = 0;
    uint64_t last_revive_ms_ = 0;
    uint64_t revive_invuln_until_ms_ = 0;
    uint64_t coop_revives_triggered_ = 0;
    std::map<uint64_t, sync::FactValue> applied_engine_facts_;
    uint32_t last_seen_world_epoch_ = 0;
    std::string host_save_path_;

    // Hook-captured facts queue (separate lock so hook callback never contends with mu_)
    mutable std::mutex captured_fact_mu_;
    std::vector<CapturedFactItem> captured_fact_queue_;
    std::atomic<uint32_t> applying_remote_fact_depth_{0};
    std::atomic<uint64_t> reentrant_hook_drops_{0};
    uint64_t engine_facts_captured_ = 0;
    uint64_t engine_facts_applied_ = 0;
    std::string last_captured_fact_;
    std::string last_applied_fact_;

    // Injectable Mutation Twin Switches for Phase 5B Stages 1-5
    std::atomic<bool> mut_skip_puppet_transform_{false};
    std::atomic<bool> mut_skip_combat_apply_{false};
    std::atomic<bool> mut_skip_fact_capture_{false};
    std::atomic<bool> mut_skip_barrier_ready_{false};
    std::atomic<bool> allow_bg_hotkeys_{false};
    std::atomic<uint64_t> in_world_ready_load_epoch_{UINT64_MAX};

    // Pending reload state restored before CoreInit finishes
    bool has_pending_reload_ = false;
    uint8_t pending_kind_ = 0;
    uint8_t pending_role_ = 0;
    uint16_t pending_port_ = 0;
    uint64_t pending_token_ = 0;
    std::string pending_target_;
    sync::Bytes pending_sync_blob_;
};

NetworkSession& GetNetworkSession();

}  // namespace aw2::core
