#pragma once

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include "coop/ownership.h"
#include "cofr.h"

namespace aw2::sync {

constexpr uint32_t kWireMagic = 0x43325741u;       // 'AW2C'
constexpr uint8_t kWireVersion = 1;
constexpr uint8_t kProtocolVersion = 2;
constexpr uint32_t kBuildHash = 0x20260203u;       // AlanWake2.exe 2026.2.3.0

constexpr uint32_t kAvatarBase = 0x100u;
constexpr uint32_t kItemBase = 0x200u;
constexpr uint32_t kDoorBase = 0x300u;
constexpr uint32_t kStoryNpcBase = 0x400u;
constexpr uint32_t kDynamicActorBase = 0x1000u;

using Bytes = std::vector<uint8_t>;

// ---- 12 Injectable Mutation Twin Bug Switches ----
struct SyncBugs {
    bool staleEpoch = false;            // owner / epoch checks skipped when taking actor updates and events
    bool staleSeq = false;              // per-(actor, epoch) update sequence ignored
    bool echoAdopted = false;           // a machine applies the echo of its own update
    bool noIdempotency = false;         // duplicate packets / intents / events are applied again
    bool twoOwners = false;             // transfer does not bump the ownership epoch
    bool spawnDup = false;              // an encounter site can spawn more than once
    bool pickupDup = false;             // the loser of a loot race also gets a copy
    bool handoffRespawn = false;        // a transfer re-creates the actor under a new net id and leaves the old one
    bool digestUnstable = false;        // client digests fold positions differently than the host's (repairs never settle)
    bool noRetransmit = false;          // reliable streams send each item once
    bool noWorldEpoch = false;          // requests from before a host load / level transition are not rejected
    bool staleAssignmentEcho = false;   // Skyrim Together PR #906 bug: owner takes stale snapshot from assignment, resurrects & rediscovers actor
};

bool SetSyncBugByName(SyncBugs& bugs, const std::string& name);
std::vector<std::string> AllSyncBugNames();

// ---- Wire Serializer & Checksum ----
uint32_t Fnv1a32(const uint8_t* data, size_t size);
uint64_t Fnv1a64(const void* data, size_t size);
uint64_t HashString64(const std::string& s);
uint64_t HashSessionPassword(const std::string& password);

struct WireWriter {
    Bytes b;
    void u8(uint8_t v);
    void u16(uint16_t v);
    void u32(uint32_t v);
    void i32(int32_t v);
    void u64(uint64_t v);
    void f32(float v);
    void f64(double v);
    void str(const std::string& s);
};

struct WireReader {
    const uint8_t* p = nullptr;
    size_t n = 0;
    size_t i = 0;
    bool ok = true;

    WireReader(const uint8_t* data, size_t len) : p(data), n(len) {}
    uint8_t u8();
    uint16_t u16();
    uint32_t u32();
    int32_t i32();
    uint64_t u64();
    float f32();  // sets ok=false if NaN or Inf
    double f64(); // sets ok=false if NaN or Inf
    std::string str(size_t maxLen = 256);
};

enum PacketType : uint8_t {
    kPktHello = 1,
    kPktWelcome = 2,
    kPktReject = 3,
    kPktEventBatch = 4,
    kPktEventAck = 5,
    kPktIntentBatch = 6,
    kPktIntentAck = 7,
    kPktActorUpdate = 8,
    kPktDigest = 9,
    kPktRepairRequest = 10,
    kPktOwnershipMsg = 11,
    kPktBarrierReady = 12,
    kPktPuppetPose = 13,
    kPktWorldEnemies = 14,
    kPktClientEnemyHit = 15,
    kPktPlayerRevive = 16,
    kPktEntityFact = 17,
    kPktEntityFactSnap = 18,
    kPktPlayerAction = 19,
    kPktPing = 20,
    kPktPong = 21,
};

// Wraps payload with [kWireMagic(4), kWireVersion(1), kProtocolVersion(1), pktType(1), worldEpoch(4), payload..., fnv32(4)]
Bytes FramePacket(uint8_t pktType, uint32_t worldEpoch, const Bytes& body);
bool UnframePacket(const uint8_t* data, size_t size, uint8_t& outType, uint32_t& outWorldEpoch, WireReader& outBodyReader);

// Flight Recorder (.cofr) datagram decoder and schema
bool DecodeAw2NetPacket(const uint8_t* data, size_t size, cofr::NetMeta& out);
const char* Aw2FlightSchemaJson();

// ---- Northlight GlobalFact Filter, Deduplicator & Re-Entrancy Guard ----
enum class FactKind : uint8_t {
    Bool = 0,
    Int = 1,
    Float = 2,
    String = 3,
};

struct FactValue {
    FactKind kind = FactKind::Int;
    int64_t int_val = 0;
    double float_val = 0.0;
    std::string str_val;

    bool operator==(const FactValue& o) const;
    bool operator!=(const FactValue& o) const { return !(*this == o); }
    uint32_t ValueHash32() const;
    std::string ToReadableString() const;
};

class NorthlightFactFilter {
public:
    NorthlightFactFilter();

    void RegisterFactName(uint64_t keyHash, const std::string& name);
    std::string LookupName(uint64_t keyHash) const;

    // True for character_space/* (Mind Place / Writer's Room room-switch triggers), ui/*, hud/*, debug/*, camera/*, input/*
    bool IsLocalOnlyFact(const std::string& keyName, uint64_t keyHash = 0) const;

    // Re-entrancy suppression depth (non-zero while applying remote story effects to Northlight)
    void EnterRemoteApply() { ++suppress_depth_; }
    void LeaveRemoteApply() { if (suppress_depth_ > 0) --suppress_depth_; }
    bool IsInRemoteApply() const { return suppress_depth_ > 0; }

    // Value-change deduplication: returns true ONLY if not in remote apply, not local-only, and value changed.
    bool ShouldCaptureWrite(uint64_t keyHash, const std::string& optionalName, const FactValue& newVal);

    // Force-sets the deduplication cache (used when applying remote effects or snapshots).
    void RecordAppliedValue(uint64_t keyHash, const std::string& optionalName, const FactValue& val);

    void ClearValues() { last_values_.clear(); }
    size_t DeduplicatedDrops() const { return dedup_drops_; }
    size_t LocalOnlyDrops() const { return local_only_drops_; }
    size_t ReentrantDrops() const { return reentrant_drops_; }

private:
    uint32_t suppress_depth_ = 0;
    size_t dedup_drops_ = 0;
    size_t local_only_drops_ = 0;
    size_t reentrant_drops_ = 0;
    std::set<uint64_t> local_only_hashes_;
    std::map<uint64_t, std::string> hash_to_name_;
    std::map<uint64_t, FactValue> last_values_;
};

class ScopedFactApplyGuard {
public:
    explicit ScopedFactApplyGuard(NorthlightFactFilter& filter) : filter_(filter) {
        filter_.EnterRemoteApply();
    }
    ~ScopedFactApplyGuard() {
        filter_.LeaveRemoteApply();
    }
    ScopedFactApplyGuard(const ScopedFactApplyGuard&) = delete;
    ScopedFactApplyGuard& operator=(const ScopedFactApplyGuard&) = delete;

private:
    NorthlightFactFilter& filter_;
};

// ---- Jitter-Adaptive Remote Puppet Pose Interpolator ----
struct PuppetPose {
    uint32_t pose_seq = 0;
    uint64_t sender_time_ms = 0;
    float x = 0.0f, y = 0.0f, z = 0.0f;
    float qx = 0.0f, qy = 0.0f, qz = 0.0f, qw = 1.0f;
    float look_pitch = 0.0f, look_yaw = 0.0f;
    float speed = 0.0f, move_angle = 0.0f, aim_weight = 0.0f;
    uint16_t archetype_id = 0;      // 0 = Saga, 1 = Alan, 2 = Casey
    uint16_t weapon_id = 0;
    bool flashlight_boost = false;
};

Bytes EncodePuppetPose(uint8_t playerSlot, uint32_t worldEpoch, const PuppetPose& p);
bool DecodePuppetPose(WireReader& r, uint8_t& outSlot, uint32_t& outWorldEpoch, PuppetPose& outPose);

class PoseInterpolator {
public:
    static constexpr size_t kMaxSnapshots = 32;
    static constexpr float kTeleportSnapDistMeters = 10.0f;

    void Reset();
    // Returns false if out-of-order / duplicate (pose.pose_seq <= last_seq_) or non-finite floats.
    bool PushSample(const PuppetPose& pose, uint64_t recv_time_ms);

    // Evaluates interpolated pose at `render_now_ms`. Returns false if no samples received yet.
    bool Sample(uint64_t render_now_ms, PuppetPose& outPose) const;

    uint32_t HighestSeq() const { return highest_seq_; }
    uint32_t AdaptiveDelayMs() const { return adaptive_delay_ms_; }
    uint64_t DroppedOutOfOrder() const { return dropped_out_of_order_; }
    uint64_t TeleportSnaps() const { return teleport_snaps_; }
    size_t BufferedCount() const { return buffer_.size(); }
    uint64_t LatestRecvTimeMs() const { return buffer_.empty() ? 0 : buffer_.back().recv_time_ms; }

private:
    struct Entry {
        PuppetPose pose;
        uint64_t recv_time_ms = 0;
    };
    std::deque<Entry> buffer_;
    uint32_t highest_seq_ = 0;
    uint32_t adaptive_delay_ms_ = 60;
    int64_t min_clock_offset_ms_ = 0;
    bool has_clock_offset_ = false;
    uint64_t dropped_out_of_order_ = 0;
    uint64_t teleport_snaps_ = 0;
};

// ---- Sync World Entities & Events ----
enum EntityKind : uint8_t {
    kEntPlayer = 0,
    kEntActor = 1,
    kEntItem = 2,
    kEntDoor = 3,
};

struct WorldEntity {
    uint32_t net_id = 0;
    uint8_t type = kEntPlayer;      // 0=player, 1=actor(Taken/NPC), 2=item, 3=door
    uint32_t ident = 0;             // spawn site / original item identity
    int32_t x = 0, y = 0, cell = 0;
    int32_t hp = 100;
    int32_t darkness_shield = 0;    // AW2 Taken darkness shield (0..100); must burn to 0 before weapons can kill
    bool dead = false;
    bool essential_story_npc = false;
    int32_t owner = -1;
    uint32_t epoch = 0;
    int32_t holder = -1;            // items: player slot holding it, -1 on ground
    bool open = false;              // doors

    bool operator==(const WorldEntity& o) const;
};

enum StoryEventType : uint8_t {
    E_Spawn = 1,
    E_Remove = 2,
    E_Pos = 3,
    E_Hp = 4,
    E_Owner = 5,
    E_Holder = 6,
    E_Door = 7,
    E_Reset = 8,
    E_PlayerPos = 9,
    E_GlobalFact = 10,
    E_QuestStage = 11,
    E_LevelChange = 12,
};

struct StoryEvent {
    uint8_t type = 0;
    uint32_t id = 0;
    int32_t x = 0, y = 0, cell = 0;
    int32_t v = 0;                  // hp or holder or quest stage
    int32_t shield = 0;             // darkness_shield
    int32_t owner = -1;
    int32_t origin = -1;
    uint8_t flag = 0;               // dead or open
    uint32_t epoch = 0;
    uint32_t useq = 0;
    uint32_t world_epoch = 0;
    uint64_t fact_key = 0;
    FactValue fact_val;
    std::string world_name;
    std::string episode_name;
    std::string jump_point;
    WorldEntity entity;
    std::vector<WorldEntity> entities;
    std::map<uint64_t, FactValue> facts_snapshot;
    std::map<uint64_t, std::string> fact_names_snapshot;
    std::map<uint32_t, int32_t> quests_snapshot;
};

Bytes EncodeStoryEvent(const StoryEvent& e);
bool DecodeStoryEvent(const Bytes& b, StoryEvent& e);
uint64_t HashStoryEvent(const StoryEvent& e);

enum IntentType : uint8_t {
    I_Move = 1,
    I_Hit = 2,
    I_Pickup = 3,
    I_Drop = 4,
    I_Spawn = 5,
    I_Activate = 6,
    I_Rediscover = 7,
    I_FlashlightBurn = 8,
    I_SetFact = 9,
    I_QuestAdvance = 10,
};

struct ClientIntent {
    uint8_t kind = 0;
    uint32_t world_epoch = 0;
    int32_t a = 0, b = 0, c = 0, d = 0;
    uint64_t fact_key = 0;
    std::string fact_name;
    FactValue fact_val;
};

Bytes EncodeClientIntent(const ClientIntent& in);
bool DecodeClientIntent(const Bytes& b, ClientIntent& in);

// ---- Deterministic PRNG for AI & Offline Simulation ----
struct SplitMixRng {
    uint64_t state = 1;
    explicit SplitMixRng(uint64_t seed = 1) : state(seed ? seed : 1) {}
    void reseed(uint64_t s) { state = s ? s : 1; }
    uint64_t next() {
        uint64_t z = (state += 0x9E3779B97F4A7C15ULL);
        z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
        z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
        return z ^ (z >> 31);
    }
    uint32_t range(uint32_t lo, uint32_t hi) {
        return lo + static_cast<uint32_t>(next() % (hi - lo + 1));
    }
    bool chance(double p) {
        return (next() >> 11) * (1.0 / 9007199254740992.0) < p;
    }
};

// ---- Applied/Ownership callbacks for Fuzzer & Flight Recorder ----
enum class LogApplyKind : uint8_t {
    Pos = 0,
    PlayerPos = 1,
    Hp = 2,
    Owner = 3,
    Holder = 4,
    Door = 5,
    Spawn = 6,
    Remove = 7,
    Reset = 8,
    Intent = 9,
};

using ApplyCallback = std::function<void(int machine, uint64_t idem, int ref, uint32_t epoch, uint32_t seq,
                                         int origin, LogApplyKind kind, bool accepted, uint32_t worldEpoch,
                                         const char* why)>;

using OwnershipCallback = std::function<void(uint8_t opKind, int ref, int owner, int prevOwner, uint32_t epoch)>;

using SendPacketCallback = std::function<void(int fromMachine, int toMachine, const Bytes& packet)>;

// ---- Single Machine Sync Node (runs on Host or Client, in-game or in offline cluster) ----
class SyncNode {
public:
    SyncNode(int machineId, int numPlayers, uint64_t seed, const SyncBugs& bugs,
             SendPacketCallback sendCb, ApplyCallback applyCb = nullptr, OwnershipCallback ownCb = nullptr);

    int Id() const { return id_; }
    bool IsHost() const { return id_ == 0; }
    uint32_t WorldEpoch() const { return world_epoch_; }
    const std::string& WorldName() const { return world_name_; }
    const std::string& EpisodeName() const { return episode_name_; }
    const std::string& JumpPoint() const { return jump_point_; }
    bool BarrierActive() const { return barrier_active_; }

    void AttachFlightRecorder(cofr::Recorder* rec);
    cofr::Recorder* FlightRecorder() const { return recorder_; }

    // Network entry point
    void OnPacket(int fromMachine, const Bytes& packet);

    // Periodic ticks (virtual or real clock in ms)
    void PumpStreams(uint64_t nowMs);
    void OwnershipTick(uint64_t nowMs);
    void AiTick(uint64_t nowMs, bool frozen);
    void SendDigests(uint64_t nowMs);

    // Local Gameplay Actions (generate Intents on clients, or commit directly on host)
    void ActionMove(int32_t x, int32_t y, int32_t cell);
    void ActionFlashlightBurn(uint32_t actorNetId, int32_t burnAmount);
    void ActionWeaponHit(uint32_t actorNetId, int32_t damage, int32_t optionalBurn = 0);
    void ActionPickup(uint32_t itemNetId);
    void ActionDrop(uint32_t itemNetId, int32_t x, int32_t y, int32_t cell);
    void ActionSpawnSite(int32_t siteId);
    void ActionToggleDoor(uint32_t doorNetId);
    bool ActionSetGlobalFact(const std::string& factName, uint64_t factKey, const FactValue& val);
    void ActionAdvanceQuest(uint32_t questId, int32_t stage);
    void ActionStoryKillActor(uint32_t actorNetId);
    uint32_t HostSpawnTakenActor(int32_t x, int32_t y, int32_t cell, int32_t hp, int32_t darknessShield, bool essentialStoryNpc);
    uint32_t HostSpawnCombatActor(int32_t xDm, int32_t yDm, int32_t zDm, int32_t hp, int32_t darknessShield, bool essentialStoryNpc);

    // Remote Player Puppet 3D Pose Stream (Stage 1-2)
    void PublishLocalPuppetPose(uint64_t nowMs, const PuppetPose& pose);
    bool SampleRemotePuppetPose(uint8_t remoteSlot, uint64_t renderNowMs, PuppetPose& outPose) const;
    const PoseInterpolator* GetInterpolator(uint8_t remoteSlot) const;
    void ClearRemotePuppetPose(uint8_t remoteSlot);

    // Host Level Transitions, Load Barriers, and Save/Load
    void HostSetInitialWorldMetadata(const std::string& world, const std::string& episode, const std::string& jumpPoint);
    void HostBeginLevelTransition(const std::string& world, const std::string& episode, const std::string& jumpPoint);
    void NotifyLocalLevelReady();
    void HostSave();
    bool HostLoad();
    bool HasSave() const { return has_save_; }

    // Join / Leave management
    void SetSessionPasswordHash(uint64_t h) { session_password_hash_ = h; }
    uint64_t SessionPasswordHash() const { return session_password_hash_; }
    bool IsPeerAuthenticated(int peerId) const {
        return session_password_hash_ == 0 || authenticated_peers_.count(peerId) != 0;
    }
    uint8_t LastRejectCode() const { return last_reject_code_; }
    const std::string& LastRejectReason() const { return last_reject_reason_; }
    void ClearRejectState() { last_reject_code_ = 0; last_reject_reason_.clear(); }
    void HostHandlePeerJoin(int peerId);
    void HostHandlePeerLeave(int peerId);
    void SetPeerConnected(int peerId, bool connected);
    bool IsPeerConnected(int peerId) const;

    // Inspection & Verification Oracles
    const std::map<uint32_t, WorldEntity>& Entities() const { return world_; }
    const std::map<uint64_t, FactValue>& GlobalFacts() const { return facts_; }
    const std::map<uint32_t, int32_t>& QuestStages() const { return quests_; }
    NorthlightFactFilter& FactFilter() { return fact_filter_; }
    const NorthlightFactFilter& FactFilter() const { return fact_filter_; }
    const coop::OwnershipService& OwnershipSvc() const { return ownership_svc_; }
    const coop::OwnershipView& OwnershipVw() const { return ownership_view_; }

    uint64_t ComputeCategoryDigest(int cat, int skipMachine = -1, bool clientSide = false) const;
    void WriteFlightDigestAndDetail(uint8_t category, uint64_t nowMs);
    // Test helper: deliberately corrupts a local fact or stage outside the sync path to verify flight recorder divergence detection
    void DebugSilentOverwriteFact(const std::string& name, uint64_t keyHash, const FactValue& corruptVal);

    bool IsCaughtUpWithHost(const SyncNode& host) const;
    uint64_t RepairsCount() const { return repairs_; }
    size_t EventLogSize() const { return ev_log_.size(); }
    uint32_t EventExpected() const { return ev_expected_; }
    uint32_t AckedEventAtHost(int clientSlot) const;
    size_t IntentCount() const { return intents_.size(); }
    uint32_t IntentAcked() const { return intent_acked_; }
    uint32_t IntentExpectedAtHost(int clientSlot) const;
    const std::map<std::string, uint64_t>& Counters() const { return counters_; }

    // Replay stale packet helper for fuzzer OpKind::Stale
    bool ReplayRecordedPacket(int targetPeer, int whichIdx, bool rawDuplicate);

    // Hot-reload state serialization
    void ExportReloadState(Bytes& out) const;
    bool ImportReloadState(const uint8_t* data, size_t size);

private:
    struct SavedWorld {
        std::map<uint32_t, WorldEntity> world;
        std::map<uint64_t, FactValue> facts;
        std::map<uint32_t, int32_t> quests;
        std::set<int> spawned_sites;
        std::string world_name;
        std::string episode_name;
        std::string jump_point;
    };

    void BuildInitialWorld();
    void SendFramed(int toMachine, uint8_t pktType, const Bytes& body, uint8_t channel = 0);
    void EmitHostEvent(const StoryEvent& e);
    void SubmitIntent(const ClientIntent& in);
    void HostProcessIntent(int clientSlot, uint32_t seq, const ClientIntent& in);
    void HostProcessActorUpdate(int fromSlot, uint32_t pktId, uint32_t actorId, uint32_t epoch, uint32_t useq,
                                int32_t x, int32_t y, int32_t cell);
    void ClientApplyEvent(const StoryEvent& ev, uint32_t evSeq);
    void ApplyOwnershipMsgLocal(const coop::OwnMsg& m, bool broadcastIfHost);
    void SetActorOwnerHost(WorldEntity& t, int newOwner, uint8_t ownEventKind, bool bumpEpoch);
    void TransferActorHost(WorldEntity& t, int toSlot);
    void EmitFullReset();
    void ReassertOwnAvatar();
    void RebuildBucketedStates();

    int id_ = 0;
    int num_players_ = 2;
    SyncBugs bugs_{};
    SendPacketCallback send_cb_;
    ApplyCallback apply_cb_;
    OwnershipCallback own_cb_;
    cofr::Recorder* recorder_ = nullptr;

    uint32_t world_epoch_ = 0;
    std::string world_name_ = "gameworld";
    std::string episode_name_ = "cauldronlake";
    std::string jump_point_ = "jp_005_prologue_after_witch_ladle";
    bool barrier_active_ = false;
    std::set<int> barrier_ready_peers_;

    std::map<uint32_t, WorldEntity> world_;
    std::map<uint64_t, FactValue> facts_;
    std::map<uint32_t, int32_t> quests_;
    NorthlightFactFilter fact_filter_;
    cofr::BucketedState bucketed_story_{256};

    coop::OwnershipService ownership_svc_;
    coop::OwnershipView ownership_view_;

    std::vector<bool> peer_up_;
    std::map<int, std::array<int32_t, 3>> last_avatar_pos_;
    std::array<int32_t, 3> my_pos_{{100, 100, 0}};

    // Host reliable event log & client acks
    std::vector<Bytes> ev_log_;
    std::map<int, uint32_t> ack_at_host_;
    std::map<int, uint32_t> sent_to_client_;
    std::map<int, uint32_t> intent_expected_at_host_;
    uint32_t host_local_intent_seq_ = 0;
    uint32_t next_net_id_ = kDynamicActorBase;
    uint32_t epoch_ctr_ = 0;
    std::set<int> site_spawned_;
    std::map<uint32_t, std::array<int32_t, 3>> pub_pos_;
    std::map<uint32_t, std::pair<uint32_t, uint32_t>> last_useq_at_host_;
    std::map<uint32_t, uint64_t> last_xfer_ms_;
    std::map<int, std::set<uint32_t>> seen_pkt_at_host_;
    uint64_t last_reset_ms_ = 0;

    // Client reliable intent log & event cursor
    std::vector<Bytes> intents_;
    uint32_t intent_acked_ = 0;
    uint32_t intent_sent_to_ = 0;
    uint32_t ev_expected_ = 1;
    std::map<uint32_t, std::pair<uint32_t, uint32_t>> local_useq_;
    uint32_t pkt_ctr_ = 0;
    uint64_t next_heartbeat_ms_ = 0;
    uint64_t repairs_ = 0;
    uint64_t now_ms_ = 0;

    // 3D Puppet pose streaming & interpolation
    uint32_t local_pose_seq_ = 0;
    std::map<uint8_t, PoseInterpolator> pose_interpolators_;
    std::map<int, uint64_t> peer_hello_nonce_;
    std::map<int, uint32_t> peer_start_seq_;

    // History rings for Stale replay testing
    std::deque<std::array<uint32_t, 6>> upd_hist_;
    std::map<int, std::deque<Bytes>> sent_ring_;

    // Save state
    bool has_save_ = false;
    SavedWorld saved_;

    // Session password auth & reject telemetry
    uint64_t session_password_hash_ = 0;
    std::set<int> authenticated_peers_;
    uint8_t last_reject_code_ = 0;
    std::string last_reject_reason_;

    SplitMixRng rng_;
    mutable std::map<std::string, uint64_t> counters_;
};

}  // namespace aw2::sync
