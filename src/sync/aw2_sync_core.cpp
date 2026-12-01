#include "sync/aw2_sync_core.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

namespace aw2::sync {

namespace {

const char* const kBugNames[] = {
    "stale_epoch_accepted",
    "stale_seq_accepted",
    "echo_adopted",
    "no_idempotency",
    "two_owners",
    "spawn_dup",
    "pickup_dup",
    "handoff_respawn",
    "digest_unstable",
    "no_retransmit",
    "no_world_epoch",
    "stale_assignment_echo",
};

constexpr const char* kAw2SchemaJson = R"({
  "game": "alan_wake_2_coop",
  "digest_categories": {
    "0": "story_facts",
    "1": "actors_players",
    "2": "items_pickups",
    "3": "doors_world"
  },
  "message_types": {
    "1": "Hello",
    "2": "Welcome",
    "3": "Reject",
    "4": "EventBatch",
    "5": "EventAck",
    "6": "IntentBatch",
    "7": "IntentAck",
    "8": "ActorUpdate",
    "9": "Digest",
    "10": "RepairRequest",
    "11": "OwnershipMsg",
    "12": "BarrierReady",
    "13": "PuppetPose",
    "14": "WorldEnemies",
    "15": "ClientEnemyHit",
    "16": "PlayerRevive",
    "17": "EntityFact",
    "18": "EntityFactSnap",
    "19": "PlayerAction",
    "20": "Ping",
    "21": "Pong"
  }
})";

int32_t ClampI32(int32_t v, int32_t lo, int32_t hi) {
    return v < lo ? lo : (v > hi ? hi : v);
}

void PutEntity(WireWriter& w, const WorldEntity& t) {
    w.u32(t.net_id);
    w.u8(t.type);
    w.u32(t.ident);
    w.i32(t.x);
    w.i32(t.y);
    w.i32(t.cell);
    w.i32(t.hp);
    w.i32(t.darkness_shield);
    w.u8(t.dead ? 1 : 0);
    w.u8(t.essential_story_npc ? 1 : 0);
    w.i32(t.owner);
    w.u32(t.epoch);
    w.i32(t.holder);
    w.u8(t.open ? 1 : 0);
}

WorldEntity GetEntity(WireReader& r) {
    WorldEntity t{};
    t.net_id = r.u32();
    t.type = r.u8();
    t.ident = r.u32();
    t.x = r.i32();
    t.y = r.i32();
    t.cell = r.i32();
    t.hp = r.i32();
    t.darkness_shield = r.i32();
    t.dead = r.u8() != 0;
    t.essential_story_npc = r.u8() != 0;
    t.owner = r.i32();
    t.epoch = r.u32();
    t.holder = r.i32();
    t.open = r.u8() != 0;
    return t;
}

void PutFactValue(WireWriter& w, const FactValue& fv) {
    w.u8(static_cast<uint8_t>(fv.kind));
    w.u64(static_cast<uint64_t>(fv.int_val));
    uint64_t fbits = 0;
    std::memcpy(&fbits, &fv.float_val, sizeof(fbits));
    w.u64(fbits);
    w.str(fv.str_val);
}

FactValue GetFactValue(WireReader& r) {
    FactValue fv{};
    const uint8_t k = r.u8();
    if (k > static_cast<uint8_t>(FactKind::String)) {
        r.ok = false;
        return fv;
    }
    fv.kind = static_cast<FactKind>(k);
    fv.int_val = static_cast<int64_t>(r.u64());
    const uint64_t fbits = r.u64();
    std::memcpy(&fv.float_val, &fbits, sizeof(fbits));
    if (!std::isfinite(fv.float_val)) {
        r.ok = false;
    }
    fv.str_val = r.str(256);
    return fv;
}

}  // namespace

bool SetSyncBugByName(SyncBugs& bugs, const std::string& name) {
    bool* fields[] = {
        &bugs.staleEpoch,
        &bugs.staleSeq,
        &bugs.echoAdopted,
        &bugs.noIdempotency,
        &bugs.twoOwners,
        &bugs.spawnDup,
        &bugs.pickupDup,
        &bugs.handoffRespawn,
        &bugs.digestUnstable,
        &bugs.noRetransmit,
        &bugs.noWorldEpoch,
        &bugs.staleAssignmentEcho,
    };
    for (size_t i = 0; i < sizeof(kBugNames) / sizeof(kBugNames[0]); ++i) {
        if (name == kBugNames[i]) {
            *fields[i] = true;
            return true;
        }
    }
    return false;
}

std::vector<std::string> AllSyncBugNames() {
    std::vector<std::string> res;
    for (const char* s : kBugNames) {
        res.emplace_back(s);
    }
    return res;
}

uint32_t Fnv1a32(const uint8_t* data, size_t size) {
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < size; ++i) {
        h ^= data[i];
        h *= 16777619u;
    }
    return h;
}

uint64_t Fnv1a64(const void* data, size_t size) {
    return cofr::hash64(data, size);
}

uint64_t HashString64(const std::string& s) {
    return cofr::hash64(s.data(), s.size());
}

uint64_t HashSessionPassword(const std::string& password) {
    if (password.empty()) return 0;
    const std::string salted = "AW2COOP_PW_V1:" + password;
    return cofr::hash64(salted.data(), salted.size());
}

// ---- WireWriter / WireReader ----
void WireWriter::u8(uint8_t v) { b.push_back(v); }
void WireWriter::u16(uint16_t v) {
    b.push_back(static_cast<uint8_t>(v & 0xFFu));
    b.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
}
void WireWriter::u32(uint32_t v) {
    for (int i = 0; i < 4; ++i) b.push_back(static_cast<uint8_t>((v >> (8 * i)) & 0xFFu));
}
void WireWriter::i32(int32_t v) { u32(static_cast<uint32_t>(v)); }
void WireWriter::u64(uint64_t v) {
    u32(static_cast<uint32_t>(v & 0xFFFFFFFFULL));
    u32(static_cast<uint32_t>(v >> 32));
}
void WireWriter::f32(float v) {
    uint32_t bits = 0;
    std::memcpy(&bits, &v, sizeof(bits));
    u32(bits);
}
void WireWriter::f64(double v) {
    uint64_t bits = 0;
    std::memcpy(&bits, &v, sizeof(bits));
    u64(bits);
}
void WireWriter::str(const std::string& s) {
    const uint16_t len = static_cast<uint16_t>(std::min<size_t>(s.size(), 65535));
    u16(len);
    b.insert(b.end(), s.begin(), s.begin() + len);
}

uint8_t WireReader::u8() {
    if (i + 1 > n) { ok = false; return 0; }
    return p[i++];
}
uint16_t WireReader::u16() {
    if (i + 2 > n) { ok = false; return 0; }
    uint16_t v = static_cast<uint16_t>(p[i]) | (static_cast<uint16_t>(p[i + 1]) << 8);
    i += 2;
    return v;
}
uint32_t WireReader::u32() {
    if (i + 4 > n) { ok = false; return 0; }
    uint32_t v = 0;
    for (int k = 0; k < 4; ++k) v |= static_cast<uint32_t>(p[i + static_cast<size_t>(k)]) << (8 * k);
    i += 4;
    return v;
}
int32_t WireReader::i32() { return static_cast<int32_t>(u32()); }
uint64_t WireReader::u64() {
    const uint64_t lo = u32();
    const uint64_t hi = u32();
    return lo | (hi << 32);
}
float WireReader::f32() {
    const uint32_t bits = u32();
    float v = 0.0f;
    std::memcpy(&v, &bits, sizeof(v));
    if (!std::isfinite(v)) ok = false;
    return v;
}
double WireReader::f64() {
    const uint64_t bits = u64();
    double v = 0.0;
    std::memcpy(&v, &bits, sizeof(v));
    if (!std::isfinite(v)) ok = false;
    return v;
}
std::string WireReader::str(size_t maxLen) {
    const uint16_t len = u16();
    if (!ok || len > maxLen || i + len > n) {
        ok = false;
        return {};
    }
    std::string s(reinterpret_cast<const char*>(p + i), len);
    i += len;
    return s;
}

Bytes FramePacket(uint8_t pktType, uint32_t worldEpoch, const Bytes& body) {
    WireWriter w;
    w.u32(kWireMagic);
    w.u8(kWireVersion);
    w.u8(kProtocolVersion);
    w.u8(pktType);
    w.u32(worldEpoch);
    w.b.insert(w.b.end(), body.begin(), body.end());
    const uint32_t crc = Fnv1a32(w.b.data(), w.b.size());
    w.u32(crc);
    return w.b;
}

bool UnframePacket(const uint8_t* data, size_t size, uint8_t& outType, uint32_t& outWorldEpoch, WireReader& outBodyReader) {
    if (!data || size < 15) return false;
    const uint32_t wantCrc = Fnv1a32(data, size - 4);
    WireReader tail(data + size - 4, 4);
    if (tail.u32() != wantCrc) return false;

    WireReader hdr(data, size - 4);
    const uint32_t magic = hdr.u32();
    const uint8_t wireVer = hdr.u8();
    const uint8_t protoVer = hdr.u8();
    const uint8_t pktType = hdr.u8();
    const uint32_t worldEpoch = hdr.u32();
    if (!hdr.ok || magic != kWireMagic || wireVer != kWireVersion || protoVer != kProtocolVersion) {
        return false;
    }
    outType = pktType;
    outWorldEpoch = worldEpoch;
    outBodyReader = WireReader(data + 11, size - 15);
    return true;
}

bool DecodeAw2NetPacket(const uint8_t* data, size_t size, cofr::NetMeta& out) {
    uint8_t pktType = 0;
    uint32_t worldEpoch = 0;
    WireReader body(nullptr, 0);
    if (!UnframePacket(data, size, pktType, worldEpoch, body)) {
        return false;
    }
    out.msgType = pktType;
    out.session = 1;
    out.epoch = worldEpoch;
    out.seqLo = 0;
    out.seqHi = 0;
    if (pktType == kPktEventBatch || pktType == kPktIntentBatch) {
        const uint32_t count = body.u32();
        if (body.ok && count > 0 && count <= 64) {
            uint64_t firstSeq = 0, lastSeq = 0;
            for (uint32_t i = 0; i < count; ++i) {
                const uint32_t seq = body.u32();
                const uint32_t len = body.u32();
                if (!body.ok || body.i + len > body.n) break;
                body.i += len;
                if (i == 0) firstSeq = seq;
                lastSeq = seq;
            }
            out.seqLo = firstSeq;
            out.seqHi = lastSeq;
        }
    } else if (pktType == kPktEventAck || pktType == kPktIntentAck) {
        const uint32_t ackSeq = body.u32();
        if (body.ok) {
            out.seqLo = ackSeq;
            out.seqHi = ackSeq;
        }
    }
    return true;
}

const char* Aw2FlightSchemaJson() {
    return kAw2SchemaJson;
}

// ---- FactValue & NorthlightFactFilter ----
bool FactValue::operator==(const FactValue& o) const {
    if (kind != o.kind) return false;
    switch (kind) {
        case FactKind::Bool: return (int_val != 0) == (o.int_val != 0);
        case FactKind::Int: return int_val == o.int_val;
        case FactKind::Float: return std::fabs(float_val - o.float_val) < 1e-5;
        case FactKind::String: return str_val == o.str_val;
    }
    return false;
}

uint32_t FactValue::ValueHash32() const {
    uint64_t h = 14695981039346656037ULL;
    const uint8_t k = static_cast<uint8_t>(kind);
    h = cofr::hash64(&k, 1, h);
    switch (kind) {
        case FactKind::Bool: {
            const uint8_t b = int_val ? 1 : 0;
            h = cofr::hash64(&b, 1, h);
            break;
        }
        case FactKind::Int:
            h = cofr::hash64(&int_val, sizeof(int_val), h);
            break;
        case FactKind::Float: {
            const int64_t q = static_cast<int64_t>(std::llround(float_val * 1000.0));
            h = cofr::hash64(&q, sizeof(q), h);
            break;
        }
        case FactKind::String:
            h = cofr::hash64(str_val.data(), str_val.size(), h);
            break;
    }
    return static_cast<uint32_t>(h & 0xFFFFFFFFu);
}

std::string FactValue::ToReadableString() const {
    switch (kind) {
        case FactKind::Bool: return int_val ? "true" : "false";
        case FactKind::Int: return std::to_string(int_val);
        case FactKind::Float: {
            char buf[64]{};
            std::snprintf(buf, sizeof(buf), "%.3f", float_val);
            return buf;
        }
        case FactKind::String: return str_val;
    }
    return "?";
}

NorthlightFactFilter::NorthlightFactFilter() {
    // Pre-seed known local-only Northlight fact keys (Mind Place / Writer's Room character_space/*, UI, debug)
    const char* const kKnownLocalFacts[] = {
        "character_space/in_mind_place",
        "character_space/in_writers_room",
        "character_space/current_room",
        "character_space/case_board_active",
        "character_space/profiling_active",
        "character_space/plot_board_active",
        "ui/hud_visible",
        "ui/pause_menu_open",
        "debug/autotest_active",
        "camera/fov_override",
        "input/last_device",
    };
    for (const char* name : kKnownLocalFacts) {
        const uint64_t h = HashString64(name);
        local_only_hashes_.insert(h);
        hash_to_name_[h] = name;
    }
}

void NorthlightFactFilter::RegisterFactName(uint64_t keyHash, const std::string& name) {
    if (keyHash == 0 && !name.empty()) {
        keyHash = HashString64(name);
    }
    if (keyHash != 0 && !name.empty()) {
        hash_to_name_[keyHash] = name;
        if (IsLocalOnlyFact(name, 0)) {
            local_only_hashes_.insert(keyHash);
        }
    }
}

std::string NorthlightFactFilter::LookupName(uint64_t keyHash) const {
    auto it = hash_to_name_.find(keyHash);
    if (it != hash_to_name_.end()) return it->second;
    char buf[32]{};
    std::snprintf(buf, sizeof(buf), "fact_0x%016llx", static_cast<unsigned long long>(keyHash));
    return buf;
}

bool NorthlightFactFilter::IsLocalOnlyFact(const std::string& keyName, uint64_t keyHash) const {
    if (keyHash != 0 && local_only_hashes_.count(keyHash) != 0) {
        return true;
    }
    if (!keyName.empty()) {
        const char* const kLocalPrefixes[] = {
            "character_space/",
            "character_space.",
            "mind_place/",
            "writers_room/",
            "ui/",
            "hud/",
            "debug/",
            "missions/debug/",
            "camera/",
            "input/",
            "audio_local/",
            "spawning_system/",
            "Ambiance/",
            "images/",
            "override_skin/",
            "PostProcess",
            "Exposure",
            "Camera:",
            "cine_active",
        };
        for (const char* pfx : kLocalPrefixes) {
            if (keyName.rfind(pfx, 0) == 0) return true;
        }
    }
    return false;
}

bool NorthlightFactFilter::ShouldCaptureWrite(uint64_t keyHash, const std::string& optionalName, const FactValue& newVal) {
    if (suppress_depth_ > 0) {
        ++reentrant_drops_;
        return false;
    }
    if (keyHash == 0 && !optionalName.empty()) {
        keyHash = HashString64(optionalName);
    }
    if (!optionalName.empty()) {
        RegisterFactName(keyHash, optionalName);
    }
    if (IsLocalOnlyFact(optionalName, keyHash)) {
        ++local_only_drops_;
        return false;
    }
    auto it = last_values_.find(keyHash);
    if (it != last_values_.end() && it->second == newVal) {
        ++dedup_drops_;
        return false;
    }
    last_values_[keyHash] = newVal;
    return true;
}

void NorthlightFactFilter::RecordAppliedValue(uint64_t keyHash, const std::string& optionalName, const FactValue& val) {
    if (keyHash == 0 && !optionalName.empty()) {
        keyHash = HashString64(optionalName);
    }
    if (!optionalName.empty()) {
        RegisterFactName(keyHash, optionalName);
    }
    last_values_[keyHash] = val;
}

// ---- PuppetPose & PoseInterpolator ----
Bytes EncodePuppetPose(uint8_t playerSlot, uint32_t worldEpoch, const PuppetPose& p) {
    WireWriter w;
    w.u8(playerSlot);
    w.u32(p.pose_seq);
    w.u64(p.sender_time_ms);
    w.f32(p.x); w.f32(p.y); w.f32(p.z);
    w.f32(p.qx); w.f32(p.qy); w.f32(p.qz); w.f32(p.qw);
    w.f32(p.look_pitch); w.f32(p.look_yaw);
    w.f32(p.speed); w.f32(p.move_angle); w.f32(p.aim_weight);
    w.u16(p.archetype_id);
    w.u16(p.weapon_id);
    w.u8(p.flashlight_boost ? 1 : 0);
    return FramePacket(kPktPuppetPose, worldEpoch, w.b);
}

bool DecodePuppetPose(WireReader& r, uint8_t& outSlot, uint32_t& /*outWorldEpoch*/, PuppetPose& outPose) {
    outSlot = r.u8();
    outPose.pose_seq = r.u32();
    outPose.sender_time_ms = r.u64();
    outPose.x = r.f32(); outPose.y = r.f32(); outPose.z = r.f32();
    outPose.qx = r.f32(); outPose.qy = r.f32(); outPose.qz = r.f32(); outPose.qw = r.f32();
    outPose.look_pitch = r.f32(); outPose.look_yaw = r.f32();
    outPose.speed = r.f32(); outPose.move_angle = r.f32(); outPose.aim_weight = r.f32();
    outPose.archetype_id = r.u16();
    outPose.weapon_id = r.u16();
    outPose.flashlight_boost = (r.u8() != 0);
    return r.ok;
}

void PoseInterpolator::Reset() {
    buffer_.clear();
    highest_seq_ = 0;
    adaptive_delay_ms_ = 60;
    min_clock_offset_ms_ = 0;
    has_clock_offset_ = false;
    dropped_out_of_order_ = 0;
    teleport_snaps_ = 0;
}

bool PoseInterpolator::PushSample(const PuppetPose& pose, uint64_t recv_time_ms) {
    if (!std::isfinite(pose.x) || !std::isfinite(pose.y) || !std::isfinite(pose.z) ||
        !std::isfinite(pose.qx) || !std::isfinite(pose.qy) || !std::isfinite(pose.qz) || !std::isfinite(pose.qw)) {
        return false;
    }
    if (pose.pose_seq <= highest_seq_) {
        ++dropped_out_of_order_;
        return false;
    }
    highest_seq_ = pose.pose_seq;

    const int64_t offset = static_cast<int64_t>(recv_time_ms) - static_cast<int64_t>(pose.sender_time_ms);
    if (!has_clock_offset_ || offset < min_clock_offset_ms_) {
        min_clock_offset_ms_ = offset;
        has_clock_offset_ = true;
    }
    const uint32_t lateness = static_cast<uint32_t>(std::max<int64_t>(0, offset - min_clock_offset_ms_));
    const uint32_t targetDelay = std::max<uint32_t>(20, std::min<uint32_t>(200, lateness + 35));
    adaptive_delay_ms_ = (adaptive_delay_ms_ * 3 + targetDelay) / 4;

    if (!buffer_.empty()) {
        const PuppetPose& prev = buffer_.back().pose;
        const float dx = pose.x - prev.x;
        const float dy = pose.y - prev.y;
        const float dz = pose.z - prev.z;
        const float distSq = dx * dx + dy * dy + dz * dz;
        if (distSq > kTeleportSnapDistMeters * kTeleportSnapDistMeters) {
            // Teleport or level jump point: clear older interpolation history and snap immediately
            buffer_.clear();
            ++teleport_snaps_;
        }
    }

    buffer_.push_back(Entry{pose, recv_time_ms});
    while (buffer_.size() > kMaxSnapshots) {
        buffer_.pop_front();
    }
    return true;
}

bool PoseInterpolator::Sample(uint64_t render_now_ms, PuppetPose& outPose) const {
    if (buffer_.empty()) return false;
    if (buffer_.size() == 1) {
        outPose = buffer_.front().pose;
        return true;
    }

    const int64_t targetSenderTime =
        static_cast<int64_t>(render_now_ms) - min_clock_offset_ms_ - static_cast<int64_t>(adaptive_delay_ms_);

    if (targetSenderTime <= static_cast<int64_t>(buffer_.front().pose.sender_time_ms)) {
        outPose = buffer_.front().pose;
        return true;
    }
    if (targetSenderTime >= static_cast<int64_t>(buffer_.back().pose.sender_time_ms)) {
        outPose = buffer_.back().pose;
        return true;
    }

    for (size_t i = 0; i + 1 < buffer_.size(); ++i) {
        const PuppetPose& a = buffer_[i].pose;
        const PuppetPose& b = buffer_[i + 1].pose;
        if (targetSenderTime >= static_cast<int64_t>(a.sender_time_ms) &&
            targetSenderTime <= static_cast<int64_t>(b.sender_time_ms)) {
            const double span = static_cast<double>(b.sender_time_ms - a.sender_time_ms);
            const float t = (span > 1e-3)
                                ? static_cast<float>((targetSenderTime - static_cast<int64_t>(a.sender_time_ms)) / span)
                                : 1.0f;

            outPose = b;
            outPose.x = a.x + (b.x - a.x) * t;
            outPose.y = a.y + (b.y - a.y) * t;
            outPose.z = a.z + (b.z - a.z) * t;
            outPose.look_pitch = a.look_pitch + (b.look_pitch - a.look_pitch) * t;
            outPose.look_yaw = a.look_yaw + (b.look_yaw - a.look_yaw) * t;
            outPose.speed = a.speed + (b.speed - a.speed) * t;
            outPose.move_angle = a.move_angle + (b.move_angle - a.move_angle) * t;
            outPose.aim_weight = a.aim_weight + (b.aim_weight - a.aim_weight) * t;

            // Normalized quaternion lerp with shortest-arc sign flip
            float dot = a.qx * b.qx + a.qy * b.qy + a.qz * b.qz + a.qw * b.qw;
            const float sign = (dot < 0.0f) ? -1.0f : 1.0f;
            float qx = a.qx * (1.0f - t) + (b.qx * sign) * t;
            float qy = a.qy * (1.0f - t) + (b.qy * sign) * t;
            float qz = a.qz * (1.0f - t) + (b.qz * sign) * t;
            float qw = a.qw * (1.0f - t) + (b.qw * sign) * t;
            const float norm = std::sqrt(qx * qx + qy * qy + qz * qz + qw * qw);
            if (norm > 1e-6f) {
                outPose.qx = qx / norm;
                outPose.qy = qy / norm;
                outPose.qz = qz / norm;
                outPose.qw = qw / norm;
            }
            return true;
        }
    }

    outPose = buffer_.back().pose;
    return true;
}

// ---- WorldEntity / StoryEvent / ClientIntent Codec ----
bool WorldEntity::operator==(const WorldEntity& o) const {
    return net_id == o.net_id && type == o.type && ident == o.ident &&
           x == o.x && y == o.y && cell == o.cell &&
           hp == o.hp && darkness_shield == o.darkness_shield &&
           dead == o.dead && essential_story_npc == o.essential_story_npc &&
           owner == o.owner && epoch == o.epoch &&
           holder == o.holder && open == o.open;
}

Bytes EncodeStoryEvent(const StoryEvent& e) {
    WireWriter w;
    w.u8(e.type);
    w.u32(e.id);
    w.i32(e.x);
    w.i32(e.y);
    w.i32(e.cell);
    w.i32(e.v);
    w.i32(e.shield);
    w.i32(e.owner);
    w.i32(e.origin);
    w.u8(e.flag);
    w.u32(e.epoch);
    w.u32(e.useq);
    w.u32(e.world_epoch);

    if (e.type == E_Spawn) {
        PutEntity(w, e.entity);
    } else if (e.type == E_GlobalFact) {
        w.u64(e.fact_key);
        w.str(e.world_name);
        PutFactValue(w, e.fact_val);
    } else if (e.type == E_LevelChange) {
        w.str(e.world_name);
        w.str(e.episode_name);
        w.str(e.jump_point);
    } else if (e.type == E_Reset) {
        w.str(e.world_name);
        w.str(e.episode_name);
        w.str(e.jump_point);
        w.u32(static_cast<uint32_t>(e.entities.size()));
        for (const auto& ent : e.entities) {
            PutEntity(w, ent);
        }
        w.u32(static_cast<uint32_t>(e.facts_snapshot.size()));
        for (const auto& kv : e.facts_snapshot) {
            w.u64(kv.first);
            auto nit = e.fact_names_snapshot.find(kv.first);
            w.str(nit != e.fact_names_snapshot.end() ? nit->second : "");
            PutFactValue(w, kv.second);
        }
        w.u32(static_cast<uint32_t>(e.quests_snapshot.size()));
        for (const auto& kv : e.quests_snapshot) {
            w.u32(kv.first);
            w.i32(kv.second);
        }
    }
    return w.b;
}

bool DecodeStoryEvent(const Bytes& b, StoryEvent& e) {
    WireReader r(b.data(), b.size());
    e = StoryEvent{};
    e.type = r.u8();
    e.id = r.u32();
    e.x = r.i32();
    e.y = r.i32();
    e.cell = r.i32();
    e.v = r.i32();
    e.shield = r.i32();
    e.owner = r.i32();
    e.origin = r.i32();
    e.flag = r.u8();
    e.epoch = r.u32();
    e.useq = r.u32();
    e.world_epoch = r.u32();

    if (!r.ok) return false;

    if (e.type == E_Spawn) {
        e.entity = GetEntity(r);
    } else if (e.type == E_GlobalFact) {
        e.fact_key = r.u64();
        e.world_name = r.str(256);
        e.fact_val = GetFactValue(r);
    } else if (e.type == E_LevelChange) {
        e.world_name = r.str(128);
        e.episode_name = r.str(128);
        e.jump_point = r.str(128);
    } else if (e.type == E_Reset) {
        e.world_name = r.str(128);
        e.episode_name = r.str(128);
        e.jump_point = r.str(128);
        const uint32_t nEnt = r.u32();
        if (nEnt > 4096) return false;
        for (uint32_t i = 0; i < nEnt && r.ok; ++i) {
            e.entities.push_back(GetEntity(r));
        }
        const uint32_t nFacts = r.u32();
        if (nFacts > 16384) return false;
        for (uint32_t i = 0; i < nFacts && r.ok; ++i) {
            const uint64_t k = r.u64();
            const std::string fname = r.str(256);
            const FactValue fv = GetFactValue(r);
            if (r.ok) {
                e.facts_snapshot[k] = fv;
                if (!fname.empty()) e.fact_names_snapshot[k] = fname;
            }
        }
        const uint32_t nQuests = r.u32();
        if (nQuests > 4096) return false;
        for (uint32_t i = 0; i < nQuests && r.ok; ++i) {
            const uint32_t qid = r.u32();
            const int32_t st = r.i32();
            if (r.ok) e.quests_snapshot[qid] = st;
        }
    }
    return r.ok;
}

uint64_t HashStoryEvent(const StoryEvent& e) {
    const Bytes b = EncodeStoryEvent(e);
    return cofr::hash64(b.data(), b.size());
}

Bytes EncodeClientIntent(const ClientIntent& in) {
    WireWriter w;
    w.u8(in.kind);
    w.u32(in.world_epoch);
    w.i32(in.a);
    w.i32(in.b);
    w.i32(in.c);
    w.i32(in.d);
    if (in.kind == I_SetFact) {
        w.u64(in.fact_key);
        w.str(in.fact_name);
        PutFactValue(w, in.fact_val);
    }
    return w.b;
}

bool DecodeClientIntent(const Bytes& b, ClientIntent& in) {
    WireReader r(b.data(), b.size());
    in = ClientIntent{};
    in.kind = r.u8();
    in.world_epoch = r.u32();
    in.a = r.i32();
    in.b = r.i32();
    in.c = r.i32();
    in.d = r.i32();
    if (in.kind == I_SetFact) {
        in.fact_key = r.u64();
        in.fact_name = r.str(256);
        in.fact_val = GetFactValue(r);
    }
    return r.ok;
}

// ---- SyncNode Implementation ----
SyncNode::SyncNode(int machineId, int numPlayers, uint64_t seed, const SyncBugs& bugs,
                   SendPacketCallback sendCb, ApplyCallback applyCb, OwnershipCallback ownCb)
    : id_(machineId),
      num_players_(std::max(1, std::min(4, numPlayers))),
      bugs_(bugs),
      send_cb_(std::move(sendCb)),
      apply_cb_(std::move(applyCb)),
      own_cb_(std::move(ownCb)),
      ownership_view_(static_cast<coop::PlayerId>(machineId)),
      rng_(seed * 1000003ULL + static_cast<uint64_t>(machineId) + 17ULL) {
    peer_up_.assign(static_cast<size_t>(num_players_), true);
    for (int m = 0; m < num_players_; ++m) {
        ownership_svc_.playerJoined(static_cast<coop::PlayerId>(m));
        ack_at_host_[m] = 0;
        sent_to_client_[m] = 0;
        intent_expected_at_host_[m] = 1;
        last_avatar_pos_[m] = {100 * (m + 1), 100, 0};
    }
    my_pos_ = {100 * (id_ + 1), 100, 0};
    BuildInitialWorld();
    RebuildBucketedStates();
}

void SyncNode::BuildInitialWorld() {
    world_.clear();
    for (int m = 0; m < num_players_; ++m) {
        WorldEntity t{};
        t.net_id = kAvatarBase + static_cast<uint32_t>(m);
        t.type = kEntPlayer;
        t.x = 100 * (m + 1);
        t.y = 100;
        t.cell = 0;
        t.hp = 100;
        world_[t.net_id] = t;
    }
    for (int i = 0; i < 6; ++i) {
        WorldEntity t{};
        t.net_id = kItemBase + static_cast<uint32_t>(i);
        t.type = kEntItem;
        t.ident = 1000 + static_cast<uint32_t>(i);
        t.x = 100 + 90 * i;
        t.y = 500;
        t.cell = i % 3;
        world_[t.net_id] = t;
    }
    for (int i = 0; i < 4; ++i) {
        WorldEntity t{};
        t.net_id = kDoorBase + static_cast<uint32_t>(i);
        t.type = kEntDoor;
        t.x = 50 * i;
        t.y = 900;
        t.cell = i % 3;
        world_[t.net_id] = t;
    }
}

void SyncNode::AttachFlightRecorder(cofr::Recorder* rec) {
    recorder_ = rec;
    if (recorder_) {
        recorder_->setIdentity(static_cast<uint8_t>(id_), id_ == 0 ? cofr::kRoleHost : cofr::kRoleClient);
        recorder_->setSession(1, world_epoch_);
    }
}

void SyncNode::RebuildBucketedStates() {
    bucketed_story_ = cofr::BucketedState(256);
    for (const auto& kv : facts_) {
        bucketed_story_.set(kv.first, kv.second.ValueHash32());
    }
    for (const auto& kv : quests_) {
        const uint64_t qkey = 0x5155455354000000ULL | kv.first;
        const uint32_t vhash = static_cast<uint32_t>(cofr::hash64(&kv.second, sizeof(kv.second)) & 0xFFFFFFFFu);
        bucketed_story_.set(qkey, vhash);
    }
}

void SyncNode::SendFramed(int toMachine, uint8_t pktType, const Bytes& body, uint8_t channel) {
    const Bytes raw = FramePacket(pktType, world_epoch_, body);
    auto& ring = sent_ring_[toMachine];
    ring.push_back(raw);
    if (ring.size() > 32) ring.pop_front();
    if (recorder_) {
        recorder_->netOut(static_cast<uint32_t>(toMachine), raw.data(), raw.size(), channel);
    }
    if (send_cb_) {
        send_cb_(id_, toMachine, raw);
    }
}

void SyncNode::OnPacket(int fromMachine, const Bytes& packet) {
    if (recorder_) {
        recorder_->netIn(static_cast<uint32_t>(fromMachine), packet.data(), packet.size());
    }
    uint8_t pktType = 0;
    uint32_t pktWorldEpoch = 0;
    WireReader r(nullptr, 0);
    if (!UnframePacket(packet.data(), packet.size(), pktType, pktWorldEpoch, r)) {
        ++counters_["corrupt_dropped"];
        return;
    }

    switch (pktType) {
        case kPktHello: {
            if (!IsHost()) return;
            const uint32_t buildHash = r.u32();
            const uint64_t clientNonce = r.u64();
            const uint64_t clientPwHash = (r.n - r.i >= 8) ? r.u64() : 0;
            if (!r.ok) return;
            if (buildHash != kBuildHash) {
                WireWriter w;
                w.u8(1);
                w.str("AlanWake2.exe build mismatch (expected 2026.2.3.0)");
                SendFramed(fromMachine, kPktReject, w.b);
                ++counters_["hello_rejected"];
                return;
            }
            if (session_password_hash_ != 0 && clientPwHash != session_password_hash_) {
                authenticated_peers_.erase(fromMachine);
                HostHandlePeerLeave(fromMachine);
                WireWriter w;
                w.u8(2);
                w.str("Invalid session password");
                SendFramed(fromMachine, kPktReject, w.b);
                ++counters_["hello_rejected"];
                ++counters_["password_rejected"];
                return;
            }
            if (session_password_hash_ != 0) {
                authenticated_peers_.insert(fromMachine);
            }
            auto nit = peer_hello_nonce_.find(fromMachine);
            const bool isFreshSession = (nit == peer_hello_nonce_.end() || nit->second != clientNonce);
            HostHandlePeerJoin(fromMachine);
            uint32_t startEvSeq = 1;
            if (isFreshSession) {
                peer_hello_nonce_[fromMachine] = clientNonce;
                intent_expected_at_host_[fromMachine] = 1;
                pose_interpolators_.erase(static_cast<uint8_t>(fromMachine));
                if (ev_log_.size() > 64) {
                    // Fast-forward late-joining / mid-game rejoining clients directly to a single current
                    // E_Reset snapshot instead of replaying thousands of stale historical events & old
                    // E_LevelChange barriers from earlier chapters!
                    const uint32_t resetIdx = static_cast<uint32_t>(ev_log_.size());
                    EmitFullReset();
                    ack_at_host_[fromMachine] = resetIdx;
                    sent_to_client_[fromMachine] = resetIdx;
                    startEvSeq = resetIdx + 1;
                    ++counters_["rejoin_fast_forwards"];
                } else {
                    ack_at_host_[fromMachine] = 0;
                    sent_to_client_[fromMachine] = 0;
                    startEvSeq = 1;
                }
                peer_start_seq_[fromMachine] = startEvSeq;
            } else {
                auto sit = peer_start_seq_.find(fromMachine);
                startEvSeq = (sit != peer_start_seq_.end()) ? sit->second : 1;
            }
            WireWriter w;
            w.u8(static_cast<uint8_t>(fromMachine));
            w.u32(world_epoch_);
            w.str(world_name_);
            w.str(episode_name_);
            w.str(jump_point_);
            w.u32(startEvSeq);
            SendFramed(fromMachine, kPktWelcome, w.b);
            ++counters_["hello_accepted"];
            break;
        }
        case kPktWelcome: {
            if (IsHost()) return;
            const uint8_t assignedSlot = r.u8();
            const uint32_t hostEpoch = r.u32();
            const std::string wName = r.str(128);
            const std::string epName = r.str(128);
            const std::string jpName = r.str(128);
            const uint32_t startEvSeq = (r.n - r.i >= 4) ? r.u32() : 1;
            if (!r.ok) return;
            (void)assignedSlot;
            last_reject_code_ = 0;
            last_reject_reason_.clear();
            world_epoch_ = std::max(world_epoch_, hostEpoch);
            world_name_ = wName;
            episode_name_ = epName;
            jump_point_ = jpName;
            if (startEvSeq >= 1 && ev_expected_ < startEvSeq) {
                ev_expected_ = startEvSeq;
            }
            ++counters_["welcomes_received"];
            break;
        }
        case kPktReject: {
            if (IsHost()) return;
            const uint8_t code = r.u8();
            const std::string reason = r.str(256);
            if (!r.ok) return;
            last_reject_code_ = code;
            last_reject_reason_ = reason;
            ++counters_["rejects_received"];
            break;
        }
        case kPktEventBatch:
        case kPktIntentBatch: {
            const uint32_t count = r.u32();
            if (!r.ok || count > 64) return;
            const bool toHost = IsHost();
            if (toHost && pktType != kPktIntentBatch) return;
            if (!toHost && pktType != kPktEventBatch) return;
            uint32_t& expected = toHost ? intent_expected_at_host_[fromMachine] : ev_expected_;
            for (uint32_t i = 0; i < count; ++i) {
                const uint32_t seq = r.u32();
                const uint32_t len = r.u32();
                if (!r.ok || r.i + len > r.n) return;
                Bytes item(r.p + r.i, r.p + r.i + len);
                r.i += len;
                const bool fresh = (seq == expected);
                const bool dup = (seq < expected);
                if (!fresh && !(dup && bugs_.noIdempotency)) continue;
                if (fresh) ++expected;
                if (toHost) {
                    ClientIntent in;
                    if (DecodeClientIntent(item, in)) {
                        HostProcessIntent(fromMachine, seq, in);
                    }
                } else {
                    StoryEvent ev;
                    if (DecodeStoryEvent(item, ev)) {
                        ClientApplyEvent(ev, seq);
                    }
                }
            }
            WireWriter ackW;
            ackW.u32(expected - 1);
            SendFramed(fromMachine, toHost ? kPktIntentAck : kPktEventAck, ackW.b);
            break;
        }
        case kPktEventAck: {
            if (!IsHost()) return;
            const uint32_t cum = r.u32();
            if (!r.ok) return;
            ack_at_host_[fromMachine] = std::max(ack_at_host_[fromMachine],
                                                 std::min<uint32_t>(cum, static_cast<uint32_t>(ev_log_.size())));
            break;
        }
        case kPktIntentAck: {
            if (IsHost()) return;
            const uint32_t cum = r.u32();
            if (!r.ok) return;
            intent_acked_ = std::max(intent_acked_,
                                     std::min<uint32_t>(cum, static_cast<uint32_t>(intents_.size())));
            break;
        }
        case kPktActorUpdate: {
            if (!IsHost()) return;
            const uint32_t pktId = r.u32();
            const uint32_t actorId = r.u32();
            const uint32_t epoch = r.u32();
            const uint32_t useq = r.u32();
            const int32_t x = r.i32();
            const int32_t y = r.i32();
            const int32_t cell = r.i32();
            if (r.ok) {
                HostProcessActorUpdate(fromMachine, pktId, actorId, epoch, useq, x, y, cell);
            }
            break;
        }
        case kPktDigest: {
            if (IsHost()) return;
            const uint32_t evSeq = r.u32();
            uint64_t h[4]{};
            for (int c = 0; c < 4; ++c) h[c] = r.u64();
            if (!r.ok) return;
            if (ev_expected_ - 1 != evSeq) return;
            for (int cat = 0; cat < 4; ++cat) {
                if (ComputeCategoryDigest(cat, id_, true) == h[cat]) continue;
                ++repairs_;
                SendFramed(0, kPktRepairRequest, Bytes());
                return;
            }
            break;
        }
        case kPktRepairRequest: {
            if (!IsHost()) return;
            if (last_reset_ms_ != 0 && now_ms_ - last_reset_ms_ < 1000) return;
            last_reset_ms_ = now_ms_;
            ++counters_["repairs_served"];
            EmitFullReset();
            break;
        }
        case kPktOwnershipMsg: {
            coop::OwnMsg m{};
            if (!coop::decode(r.p + r.i, r.n - r.i, m)) return;
            if (IsHost() && m.kind == coop::OwnMsg::Ack) {
                coop::OwnershipService::Out out;
                if (ownership_svc_.onAck(m, static_cast<coop::PlayerId>(fromMachine), static_cast<uint32_t>(now_ms_), out)) {
                    for (const auto& cm : out) {
                        ApplyOwnershipMsgLocal(cm, true);
                    }
                }
            } else {
                ApplyOwnershipMsgLocal(m, false);
            }
            break;
        }
        case kPktBarrierReady: {
            if (!IsHost()) return;
            const uint32_t readyEpoch = r.u32();
            if (!r.ok || readyEpoch != world_epoch_) return;
            barrier_ready_peers_.insert(fromMachine);
            bool allReady = true;
            for (int m = 0; m < num_players_; ++m) {
                if (peer_up_[static_cast<size_t>(m)] && barrier_ready_peers_.count(m) == 0) {
                    allReady = false;
                    break;
                }
            }
            if (allReady) {
                barrier_active_ = false;
                ++counters_["barriers_released"];
            }
            break;
        }
        case kPktPuppetPose: {
            uint8_t slot = 0;
            uint32_t poseEpoch = pktWorldEpoch;
            PuppetPose pose{};
            if (!DecodePuppetPose(r, slot, poseEpoch, pose)) return;
            if (!bugs_.noWorldEpoch && poseEpoch != world_epoch_) return;
            const uint8_t effSlot = (IsHost() && fromMachine >= 1 && fromMachine < num_players_)
                ? static_cast<uint8_t>(fromMachine)
                : slot;
            if (effSlot == static_cast<uint8_t>(id_) && !bugs_.echoAdopted) return;
            pose_interpolators_[effSlot].PushSample(pose, now_ms_);
            auto avIt = world_.find(kAvatarBase + static_cast<uint32_t>(effSlot));
            if (avIt != world_.end()) {
                avIt->second.x = static_cast<int32_t>(std::lround(pose.x * 10.0f));
                avIt->second.y = static_cast<int32_t>(std::lround(pose.z * 10.0f));
                avIt->second.cell = 0;
            }
            if (IsHost()) {
                // Relay client puppet pose to other connected clients
                for (int c = 1; c < num_players_; ++c) {
                    if (c != fromMachine && peer_up_[static_cast<size_t>(c)]) {
                        if (send_cb_) send_cb_(0, c, packet);
                    }
                }
            }
            break;
        }
        default:
            break;
    }
}

void SyncNode::PumpStreams(uint64_t nowMs) {
    now_ms_ = nowMs;
    constexpr size_t kMaxBatchBytes = 4096;
    if (IsHost()) {
        for (int c = 1; c < num_players_; ++c) {
            if (!peer_up_[static_cast<size_t>(c)]) continue;
            const uint32_t from = bugs_.noRetransmit ? sent_to_client_[c] : ack_at_host_[c];
            const uint32_t total = static_cast<uint32_t>(ev_log_.size());
            if (from < total) {
                const uint32_t maxCnt = std::min<uint32_t>(24, total - from);
                uint32_t cnt = 0;
                size_t budget = 4;
                for (uint32_t i = 0; i < maxCnt; ++i) {
                    const size_t add = 8 + ev_log_[from + i].size();
                    if (cnt > 0 && budget + add > kMaxBatchBytes) break;
                    budget += add;
                    ++cnt;
                }
                WireWriter w;
                w.u32(cnt);
                for (uint32_t i = 0; i < cnt; ++i) {
                    const Bytes& e = ev_log_[from + i];
                    w.u32(from + i + 1);
                    w.u32(static_cast<uint32_t>(e.size()));
                    w.b.insert(w.b.end(), e.begin(), e.end());
                }
                SendFramed(c, kPktEventBatch, w.b);
                sent_to_client_[c] = from + cnt;
            }
        }
    } else {
        if (!peer_up_[static_cast<size_t>(id_)]) return;
        const uint32_t from = bugs_.noRetransmit ? intent_sent_to_ : intent_acked_;
        const uint32_t total = static_cast<uint32_t>(intents_.size());
        if (from < total) {
            const uint32_t maxCnt = std::min<uint32_t>(16, total - from);
            uint32_t cnt = 0;
            size_t budget = 4;
            for (uint32_t i = 0; i < maxCnt; ++i) {
                const size_t add = 8 + intents_[from + i].size();
                if (cnt > 0 && budget + add > kMaxBatchBytes) break;
                budget += add;
                ++cnt;
            }
            WireWriter w;
            w.u32(cnt);
            for (uint32_t i = 0; i < cnt; ++i) {
                const Bytes& e = intents_[from + i];
                w.u32(from + i + 1);
                w.u32(static_cast<uint32_t>(e.size()));
                w.b.insert(w.b.end(), e.begin(), e.end());
            }
            SendFramed(0, kPktIntentBatch, w.b);
            intent_sent_to_ = from + cnt;
        }
    }
}

void SyncNode::EmitHostEvent(const StoryEvent& e) {
    if (e.type == E_Spawn) {
        pub_pos_[e.entity.net_id] = {e.entity.x, e.entity.y, e.entity.cell};
    } else if (e.type == E_Pos || e.type == E_Owner) {
        pub_pos_[e.id] = {e.x, e.y, e.cell};
    } else if (e.type == E_Reset) {
        for (const auto& ent : e.entities) {
            pub_pos_[ent.net_id] = {ent.x, ent.y, ent.cell};
        }
    }
    const Bytes encoded = EncodeStoryEvent(e);
    ev_log_.push_back(encoded);
    const uint64_t seq = ev_log_.size();
    const uint64_t evHash = cofr::hash64(encoded.data(), encoded.size());
    if (recorder_) {
        cofr::CapturedEvent cap{};
        cap.kind = 0;
        cap.seq = seq;
        cap.effectCount = 1;
        cap.hash = evHash;
        cap.cause = e.type;
        cap.epoch = world_epoch_;
        recorder_->captured(cap);

        cofr::AppliedEvent app{};
        app.seq = seq;
        app.epoch = world_epoch_;
        app.origin = static_cast<uint8_t>(e.origin >= 0 ? e.origin : 0);
        app.index = 0;
        app.flags = 0;
        app.cause = e.type;
        app.effectTag = e.type;
        app.hash = evHash;
        recorder_->applied(app);
    }
}

void SyncNode::SubmitIntent(const ClientIntent& in) {
    if (IsHost()) {
        HostProcessIntent(0, ++host_local_intent_seq_, in);
        return;
    }
    intents_.push_back(EncodeClientIntent(in));
}

void SyncNode::HostProcessIntent(int c, uint32_t seq, const ClientIntent& in) {
    const uint64_t idem = (static_cast<uint64_t>(c) << 32) | seq;
    auto rec = [&](bool acc, int ref, const char* why) {
        if (apply_cb_) {
            apply_cb_(0, idem, ref, 0, seq, c, LogApplyKind::Intent, acc, in.world_epoch, why);
        }
    };

    if (!bugs_.noWorldEpoch && in.world_epoch != world_epoch_) {
        rec(false, in.a, "stale world epoch");
        return;
    }

    switch (in.kind) {
        case I_Move: {
            auto it = world_.find(kAvatarBase + static_cast<uint32_t>(c));
            if (it == world_.end() || !peer_up_[static_cast<size_t>(c)]) {
                rec(false, in.a, "not joined");
                return;
            }
            it->second.x = in.a;
            it->second.y = in.b;
            it->second.cell = in.c;
            last_avatar_pos_[c] = {in.a, in.b, in.c};
            StoryEvent e{};
            e.type = E_PlayerPos;
            e.id = it->first;
            e.x = in.a;
            e.y = in.b;
            e.cell = in.c;
            e.origin = c;
            e.world_epoch = world_epoch_;
            EmitHostEvent(e);
            rec(true, static_cast<int>(it->first), "");
            return;
        }
        case I_FlashlightBurn: {
            auto it = world_.find(static_cast<uint32_t>(in.a));
            if (it == world_.end() || it->second.type != kEntActor || it->second.dead) {
                rec(false, in.a, "gone");
                return;
            }
            const int32_t burn = std::max<int32_t>(0, in.b);
            it->second.darkness_shield = std::max<int32_t>(0, it->second.darkness_shield - burn);
            ++counters_["flashlight_burns"];
            StoryEvent e{};
            e.type = E_Hp;
            e.id = it->first;
            e.v = it->second.hp;
            e.shield = it->second.darkness_shield;
            e.flag = it->second.dead ? 1 : 0;
            e.world_epoch = world_epoch_;
            EmitHostEvent(e);
            rec(true, in.a, "");
            return;
        }
        case I_Hit: {
            auto it = world_.find(static_cast<uint32_t>(in.a));
            if (it == world_.end() || it->second.type != kEntActor || it->second.dead) {
                rec(false, in.a, "gone");
                return;
            }
            WorldEntity& target = it->second;
            if (in.c > 0 && target.darkness_shield > 0) {
                target.darkness_shield = std::max<int32_t>(0, target.darkness_shield - in.c);
            }
            if (target.darkness_shield > 0) {
                // AW2 Taken Darkness Shield protects against normal weapon lethality until burned off
                ++counters_["hits_blocked_by_darkness_shield"];
            } else {
                target.hp -= in.b;
                if (target.essential_story_npc && target.hp <= 0) {
                    target.hp = 1;
                    ++counters_["essential_npc_death_prevented"];
                } else if (target.hp <= 0) {
                    target.hp = 0;
                    target.dead = true;
                    ++counters_["deaths"];
                }
            }
            StoryEvent e{};
            e.type = E_Hp;
            e.id = it->first;
            e.v = target.hp;
            e.shield = target.darkness_shield;
            e.flag = target.dead ? 1 : 0;
            e.world_epoch = world_epoch_;
            EmitHostEvent(e);
            rec(true, in.a, "");
            return;
        }
        case I_Pickup: {
            auto it = world_.find(static_cast<uint32_t>(in.a));
            if (it == world_.end() || it->second.type != kEntItem) {
                rec(false, in.a, "gone");
                return;
            }
            if (it->second.holder == -1) {
                it->second.holder = c;
                StoryEvent e{};
                e.type = E_Holder;
                e.id = it->first;
                e.v = c;
                e.x = it->second.x;
                e.y = it->second.y;
                e.cell = it->second.cell;
                e.world_epoch = world_epoch_;
                EmitHostEvent(e);
                rec(true, in.a, "");
            } else if (bugs_.pickupDup && it->second.holder != c) {
                WorldEntity clone = it->second;
                clone.net_id = next_net_id_++;
                clone.holder = c;
                world_[clone.net_id] = clone;
                StoryEvent e{};
                e.type = E_Spawn;
                e.id = clone.net_id;
                e.entity = clone;
                e.world_epoch = world_epoch_;
                EmitHostEvent(e);
                rec(true, in.a, "loot race loser also served");
            } else {
                ++counters_["loot_races_lost"];
                rec(false, in.a, "contested");
            }
            return;
        }
        case I_Drop: {
            auto it = world_.find(static_cast<uint32_t>(in.a));
            if (it == world_.end() || it->second.type != kEntItem || it->second.holder != c) {
                rec(false, in.a, "not held");
                return;
            }
            it->second.holder = -1;
            it->second.x = in.b;
            it->second.y = in.c;
            it->second.cell = in.d;
            StoryEvent e{};
            e.type = E_Holder;
            e.id = it->first;
            e.v = -1;
            e.x = in.b;
            e.y = in.c;
            e.cell = in.d;
            e.world_epoch = world_epoch_;
            EmitHostEvent(e);
            rec(true, in.a, "");
            return;
        }
        case I_Spawn: {
            const int site = in.a;
            if (site_spawned_.count(site) && !bugs_.spawnDup) {
                ++counters_["spawn_races_lost"];
                rec(false, site, "already spawned");
                return;
            }
            site_spawned_.insert(site);
            ++counters_["spawns"];
            for (int k = 0; k < 3; ++k) {
                WorldEntity t{};
                t.net_id = next_net_id_++;
                t.x = 200 * site + 100 + k * 20;
                t.y = 300;
                t.cell = site % 3;
                if (k < 2) {
                    t.type = kEntActor;
                    t.ident = static_cast<uint32_t>(site * 16 + 1 + k);
                    t.hp = 100;
                    t.darkness_shield = 0;  // ready for fuzzer hit ops; explicit shielded Taken tested via spawn helper
                } else {
                    t.type = kEntItem;
                    t.ident = static_cast<uint32_t>(5000 + site * 16);
                }
                world_[t.net_id] = t;
                StoryEvent e{};
                e.type = E_Spawn;
                e.id = t.net_id;
                e.entity = t;
                e.world_epoch = world_epoch_;
                EmitHostEvent(e);
            }
            rec(true, site, "");
            return;
        }
        case I_Activate: {
            auto it = world_.find(static_cast<uint32_t>(in.a));
            if (it == world_.end() || it->second.type != kEntDoor) {
                rec(false, in.a, "gone");
                return;
            }
            it->second.open = !it->second.open;
            StoryEvent e{};
            e.type = E_Door;
            e.id = it->first;
            e.flag = it->second.open ? 1 : 0;
            e.world_epoch = world_epoch_;
            EmitHostEvent(e);
            rec(true, in.a, "");
            return;
        }
        case I_Rediscover: {
            auto it = world_.find(static_cast<uint32_t>(in.a));
            if (it == world_.end() || it->second.type != kEntActor) {
                rec(false, in.a, "gone");
                return;
            }
            WorldEntity clone = it->second;
            clone.net_id = next_net_id_++;
            clone.owner = -1;
            clone.epoch = 0;
            world_[clone.net_id] = clone;
            ++counters_["rediscovered"];
            StoryEvent e{};
            e.type = E_Spawn;
            e.id = clone.net_id;
            e.entity = clone;
            e.world_epoch = world_epoch_;
            EmitHostEvent(e);
            rec(true, in.a, "rediscovered as new");
            return;
        }
        case I_SetFact: {
            uint64_t key = in.fact_key;
            if (key == 0 && !in.fact_name.empty()) {
                key = HashString64(in.fact_name);
            }
            if (!fact_filter_.ShouldCaptureWrite(key, in.fact_name, in.fact_val)) {
                rec(false, static_cast<int>(key & 0x7FFFFFFFu), "fact filtered or duplicate");
                return;
            }
            facts_[key] = in.fact_val;
            bucketed_story_.set(key, in.fact_val.ValueHash32());
            ++counters_["facts_committed"];
            StoryEvent e{};
            e.type = E_GlobalFact;
            e.id = static_cast<uint32_t>(key & 0xFFFFFFFFu);
            e.fact_key = key;
            e.world_name = in.fact_name;
            e.fact_val = in.fact_val;
            e.origin = c;
            e.world_epoch = world_epoch_;
            EmitHostEvent(e);
            rec(true, static_cast<int>(key & 0x7FFFFFFFu), "");
            return;
        }
        case I_QuestAdvance: {
            const uint32_t qid = static_cast<uint32_t>(in.a);
            const int32_t newStage = in.b;
            const int32_t curStage = quests_.count(qid) ? quests_[qid] : 0;
            if (newStage <= curStage) {
                rec(false, in.a, "quest stage not monotonic");
                return;
            }
            quests_[qid] = newStage;
            const uint64_t qkey = 0x5155455354000000ULL | qid;
            const uint32_t vhash = static_cast<uint32_t>(cofr::hash64(&newStage, sizeof(newStage)) & 0xFFFFFFFFu);
            bucketed_story_.set(qkey, vhash);
            StoryEvent e{};
            e.type = E_QuestStage;
            e.id = qid;
            e.v = newStage;
            e.origin = c;
            e.world_epoch = world_epoch_;
            EmitHostEvent(e);
            rec(true, in.a, "");
            return;
        }
        default:
            rec(false, in.a, "bad intent");
            return;
    }
}

void SyncNode::HostProcessActorUpdate(int fromSlot, uint32_t pktId, uint32_t actorId, uint32_t epoch, uint32_t useq,
                                      int32_t x, int32_t y, int32_t cell) {
    const uint64_t idem = (2ULL << 62) | (static_cast<uint64_t>(fromSlot) << 32) | pktId;
    auto rec = [&](bool acc, const char* why) {
        if (apply_cb_) {
            apply_cb_(0, idem, static_cast<int>(actorId), epoch, useq, fromSlot, LogApplyKind::Pos, acc, world_epoch_, why);
        }
    };

    if (!bugs_.noIdempotency) {
        if (!seen_pkt_at_host_[fromSlot].insert(pktId).second) {
            ++counters_["dup_packets_dropped"];
            return;
        }
    }

    auto it = world_.find(actorId);
    if (it == world_.end() || it->second.type != kEntActor) {
        rec(false, "gone");
        return;
    }
    WorldEntity& t = it->second;
    if (t.dead) {
        rec(false, "dead");
        return;
    }

    // Consult both our actor table and OwnershipView
    const coop::UpdateVerdict verdict = ownership_view_.check(
        actorId, static_cast<coop::PlayerId>(fromSlot), epoch);
    (void)verdict;

    if (!bugs_.staleEpoch) {
        if (t.owner != fromSlot) {
            rec(false, "stale: not the owner");
            return;
        }
        if (epoch != t.epoch) {
            rec(false, "stale epoch");
            return;
        }
    }

    if (!bugs_.staleSeq) {
        auto ls = last_useq_at_host_.find(actorId);
        if (ls != last_useq_at_host_.end() && ls->second.first == epoch && useq <= ls->second.second) {
            rec(false, "stale update sequence");
            return;
        }
    }

    auto& slot = last_useq_at_host_[actorId];
    if (slot.first != epoch) slot = {epoch, 0};
    slot.second = std::max(slot.second, useq);

    auto pb = pub_pos_.find(actorId);
    const bool changed = pb == pub_pos_.end() || pb->second[0] != x || pb->second[1] != y || pb->second[2] != cell;
    t.x = x;
    t.y = y;
    t.cell = cell;
    if (changed) {
        StoryEvent e{};
        e.type = E_Pos;
        e.id = actorId;
        e.x = x;
        e.y = y;
        e.cell = cell;
        e.epoch = epoch;
        e.useq = useq;
        e.origin = fromSlot;
        e.world_epoch = world_epoch_;
        EmitHostEvent(e);
    }
    rec(true, "");
}

void SyncNode::SetActorOwnerHost(WorldEntity& t, int newOwner, uint8_t ownEventKind, bool bumpEpoch) {
    const int prev = t.owner;
    if (bumpEpoch) {
        t.epoch = ++epoch_ctr_;
    }
    t.owner = newOwner;
    last_useq_at_host_.erase(t.net_id);
    last_xfer_ms_[t.net_id] = now_ms_;

    if (own_cb_) {
        own_cb_(ownEventKind, static_cast<int>(t.net_id), newOwner, prev, t.epoch);
    }

    // Keep OwnershipView in sync with the authoritative epoch
    coop::OwnMsg om{};
    om.netId = t.net_id;
    om.epoch = t.epoch;
    om.owner = (newOwner < 0) ? coop::kNoPlayer : static_cast<coop::PlayerId>(newOwner);
    om.prevOwner = (prev < 0) ? coop::kNoPlayer : static_cast<coop::PlayerId>(prev);
    om.kind = (newOwner < 0) ? coop::OwnMsg::Release : coop::OwnMsg::Grant;
    ownership_view_.apply(om);

    if (recorder_) {
        cofr::OwnershipEvent oe{};
        oe.op = (newOwner < 0) ? cofr::kOwnRelease : (ownEventKind == 1 ? cofr::kOwnTransfer : cofr::kOwnGrant);
        oe.actor = t.net_id;
        oe.epoch = t.epoch;
        oe.fromOwner = (prev < 0) ? cofr::kNoSlot : static_cast<uint8_t>(prev);
        oe.toOwner = (newOwner < 0) ? cofr::kNoSlot : static_cast<uint8_t>(newOwner);
        recorder_->ownership(oe);
    }

    StoryEvent e{};
    e.type = E_Owner;
    e.id = t.net_id;
    e.owner = newOwner;
    e.epoch = t.epoch;
    e.x = t.x;
    e.y = t.y;
    e.cell = t.cell;
    e.v = t.hp;
    e.shield = t.darkness_shield;
    e.flag = t.dead ? 1 : 0;
    e.world_epoch = world_epoch_;
    EmitHostEvent(e);

    if (ownEventKind == 0) ++counters_["grants"];
    else if (ownEventKind == 1) ++counters_["transfers"];
    else ++counters_["releases"];
}

void SyncNode::TransferActorHost(WorldEntity& t, int toSlot) {
    if (bugs_.handoffRespawn) {
        WorldEntity ghost = t;
        ghost.net_id = next_net_id_++;
        ghost.owner = -1;
        ghost.dead = true;
        world_[ghost.net_id] = ghost;
        StoryEvent e{};
        e.type = E_Spawn;
        e.id = ghost.net_id;
        e.entity = ghost;
        e.world_epoch = world_epoch_;
        EmitHostEvent(e);
    }
    SetActorOwnerHost(t, toSlot, 1 /*Transfer*/, !bugs_.twoOwners);
}

void SyncNode::OwnershipTick(uint64_t nowMs) {
    now_ms_ = nowMs;
    if (!IsHost()) return;

    std::vector<uint32_t> actorIds;
    for (const auto& kv : world_) {
        if (kv.second.type == kEntActor) {
            actorIds.push_back(kv.first);
        }
    }

    for (uint32_t id : actorIds) {
        WorldEntity& t = world_[id];
        std::vector<coop::Presence> presences;
        presences.reserve(static_cast<size_t>(num_players_));

        auto distTo = [&](int m) -> int {
            auto a = world_.find(kAvatarBase + static_cast<uint32_t>(m));
            if (a == world_.end()) return 999999;
            const int d = std::abs(a->second.x - t.x) + std::abs(a->second.y - t.y);
            return (m == 0) ? (d - 150) : d;
        };

        int best = -1;
        bool curOk = false;
        for (int m = 0; m < num_players_; ++m) {
            const bool up = peer_up_[static_cast<size_t>(m)];
            auto a = world_.find(kAvatarBase + static_cast<uint32_t>(m));
            const bool inCell = up && a != world_.end() && (a->second.cell == t.cell);

            coop::Presence pr{};
            pr.player = static_cast<coop::PlayerId>(m);
            pr.connected = up;
            pr.inCell = inCell;
            pr.adjacent = false;
            pr.distance = (a != world_.end())
                              ? static_cast<float>(std::abs(a->second.x - t.x) + std::abs(a->second.y - t.y))
                              : 999999.0f;
            presences.push_back(pr);

            if (!inCell) continue;
            if (m == t.owner) curOk = true;
            if (best < 0 || distTo(m) < distTo(best)) best = m;
        }

        // Drive coop::OwnershipService alongside our event log
        coop::OwnershipService::Out svcOut;
        if (ownership_svc_.epochOf(id) == 0 && ownership_svc_.ownerOf(id) == coop::kNoPlayer) {
            ownership_svc_.track(id, presences, static_cast<uint32_t>(nowMs), svcOut);
        } else {
            ownership_svc_.evaluate(id, presences, static_cast<uint32_t>(nowMs), svcOut);
        }
        ownership_svc_.tick(static_cast<uint32_t>(nowMs), svcOut);

        if (t.dead || best < 0) {
            if (t.owner != -1) {
                SetActorOwnerHost(t, -1, 2 /*Release*/, true);
            }
        } else if (t.owner == -1) {
            SetActorOwnerHost(t, best, 0 /*Grant*/, true);
        } else if (!curOk) {
            TransferActorHost(t, best);
        } else if (best != t.owner && distTo(t.owner) - distTo(best) > 300 && nowMs - last_xfer_ms_[id] > 1000) {
            TransferActorHost(t, best);
        }
    }
}

void SyncNode::ApplyOwnershipMsgLocal(const coop::OwnMsg& m, bool broadcastIfHost) {
    ownership_view_.apply(m);
    if (broadcastIfHost && IsHost()) {
        Bytes enc;
        coop::encode(m, enc);
        for (int c = 1; c < num_players_; ++c) {
            if (peer_up_[static_cast<size_t>(c)]) {
                SendFramed(c, kPktOwnershipMsg, enc);
            }
        }
    }
}

void SyncNode::ClientApplyEvent(const StoryEvent& ev, uint32_t evSeq) {
    const uint64_t idem = (1ULL << 62) | evSeq;
    if (recorder_) {
        cofr::AppliedEvent app{};
        app.seq = evSeq;
        app.epoch = world_epoch_;
        app.origin = static_cast<uint8_t>(ev.origin >= 0 ? ev.origin : 0);
        app.index = 0;
        app.flags = 0;
        app.cause = ev.type;
        app.effectTag = ev.type;
        app.hash = HashStoryEvent(ev);
        recorder_->applied(app);
    }
    auto rec = [&](LogApplyKind k, bool acc, const char* why) {
        if (apply_cb_) {
            apply_cb_(id_, idem, static_cast<int>(ev.id), ev.epoch, ev.useq, ev.origin, k, acc, ev.world_epoch, why);
        }
    };

    auto findEnt = [&](uint32_t netId) -> WorldEntity* {
        auto it = world_.find(netId);
        return it == world_.end() ? nullptr : &it->second;
    };

    switch (ev.type) {
        case E_Spawn: {
            const uint32_t selfId = kAvatarBase + static_cast<uint32_t>(id_);
            WorldEntity t = ev.entity;
            const bool mine = (t.net_id == selfId);
            if (mine) {
                t.x = my_pos_[0];
                t.y = my_pos_[1];
                t.cell = my_pos_[2];
            }
            world_[t.net_id] = t;
            rec(LogApplyKind::Spawn, true, "");
            if (mine) ReassertOwnAvatar();
            break;
        }
        case E_Remove: {
            world_.erase(ev.id);
            ownership_view_.forget(ev.id);
            rec(LogApplyKind::Remove, true, "");
            break;
        }
        case E_PlayerPos: {
            WorldEntity* t = findEnt(ev.id);
            if (!t) {
                rec(LogApplyKind::PlayerPos, false, "gone");
                break;
            }
            if (ev.origin == id_ && !bugs_.echoAdopted) {
                rec(LogApplyKind::PlayerPos, false, "echo of own update");
                break;
            }
            t->x = ev.x;
            t->y = ev.y;
            t->cell = ev.cell;
            rec(LogApplyKind::PlayerPos, true, "");
            break;
        }
        case E_Pos: {
            WorldEntity* t = findEnt(ev.id);
            if (!t) {
                rec(LogApplyKind::Pos, false, "gone");
                break;
            }
            if (ev.origin == id_ && !bugs_.echoAdopted) {
                rec(LogApplyKind::Pos, false, "echo of own update");
                break;
            }
            if (!bugs_.staleEpoch && ev.epoch < t->epoch) {
                rec(LogApplyKind::Pos, false, "stale epoch");
                break;
            }
            t->x = ev.x;
            t->y = ev.y;
            t->cell = ev.cell;
            rec(LogApplyKind::Pos, true, "");
            break;
        }
        case E_Hp: {
            WorldEntity* t = findEnt(ev.id);
            if (t) {
                t->hp = ev.v;
                t->darkness_shield = ev.shield;
                t->dead = (ev.flag != 0);
            }
            rec(LogApplyKind::Hp, t != nullptr, t ? "" : "gone");
            break;
        }
        case E_Holder: {
            WorldEntity* t = findEnt(ev.id);
            if (t) {
                t->holder = ev.v;
                t->x = ev.x;
                t->y = ev.y;
                t->cell = ev.cell;
            }
            rec(LogApplyKind::Holder, t != nullptr, t ? "" : "gone");
            break;
        }
        case E_Door: {
            WorldEntity* t = findEnt(ev.id);
            if (t) {
                t->open = (ev.flag != 0);
            }
            rec(LogApplyKind::Door, t != nullptr, t ? "" : "gone");
            break;
        }
        case E_Owner: {
            WorldEntity* t = findEnt(ev.id);
            if (!t) {
                rec(LogApplyKind::Owner, false, "gone");
                break;
            }
            if (!bugs_.staleEpoch && ev.epoch < t->epoch) {
                rec(LogApplyKind::Owner, false, "stale epoch");
                break;
            }
            t->owner = ev.owner;
            t->epoch = ev.epoch;
            t->x = ev.x;
            t->y = ev.y;
            t->cell = ev.cell;

            coop::OwnMsg om{};
            om.netId = ev.id;
            om.epoch = ev.epoch;
            om.owner = (ev.owner < 0) ? coop::kNoPlayer : static_cast<coop::PlayerId>(ev.owner);
            om.kind = (ev.owner < 0) ? coop::OwnMsg::Release : coop::OwnMsg::Grant;
            ownership_view_.apply(om);

            if (bugs_.staleAssignmentEcho && ev.owner == id_) {
                const bool resurrected = t->dead && (ev.flag == 0);
                t->hp = ev.v;
                t->dead = (ev.flag != 0);
                if (resurrected) {
                    ClientIntent in{};
                    in.kind = I_Rediscover;
                    in.world_epoch = world_epoch_;
                    in.a = static_cast<int32_t>(ev.id);
                    intents_.push_back(EncodeClientIntent(in));
                    ++counters_["resurrections"];
                }
            }
            rec(LogApplyKind::Owner, true, "");
            break;
        }
        case E_GlobalFact: {
            ScopedFactApplyGuard guard(fact_filter_);
            facts_[ev.fact_key] = ev.fact_val;
            fact_filter_.RecordAppliedValue(ev.fact_key, ev.world_name, ev.fact_val);
            bucketed_story_.set(ev.fact_key, ev.fact_val.ValueHash32());
            rec(LogApplyKind::Door, true, "");
            break;
        }
        case E_QuestStage: {
            const int32_t cur = quests_.count(ev.id) ? quests_[ev.id] : 0;
            quests_[ev.id] = std::max(cur, ev.v);
            const uint64_t qkey = 0x5155455354000000ULL | ev.id;
            const int32_t st = quests_[ev.id];
            const uint32_t vhash = static_cast<uint32_t>(cofr::hash64(&st, sizeof(st)) & 0xFFFFFFFFu);
            bucketed_story_.set(qkey, vhash);
            rec(LogApplyKind::Door, true, "");
            break;
        }
        case E_LevelChange: {
            world_name_ = ev.world_name;
            episode_name_ = ev.episode_name;
            jump_point_ = ev.jump_point;
            world_epoch_ = std::max(world_epoch_, ev.world_epoch);
            barrier_active_ = true;
            pose_interpolators_.clear();
            rec(LogApplyKind::Reset, true, "");
            break;
        }
        case E_Reset: {
            const uint32_t selfId = kAvatarBase + static_cast<uint32_t>(id_);
            std::map<uint32_t, WorldEntity> keep;
            for (const auto& kv : world_) {
                if (kv.first == selfId ||
                    (ev.world_epoch == world_epoch_ && kv.second.type == kEntActor && kv.second.owner == id_)) {
                    keep[kv.first] = kv.second;
                }
            }
            const bool newerEpoch = ev.world_epoch > world_epoch_;
            keep.erase(selfId);

            world_.clear();
            ownership_view_.clear();
            for (const auto& ent : ev.entities) {
                world_[ent.net_id] = ent;
                if (ent.type == kEntActor) {
                    coop::OwnMsg om{};
                    om.netId = ent.net_id;
                    om.epoch = ent.epoch;
                    om.owner = (ent.owner < 0) ? coop::kNoPlayer : static_cast<coop::PlayerId>(ent.owner);
                    om.kind = (ent.owner < 0) ? coop::OwnMsg::Release : coop::OwnMsg::Grant;
                    ownership_view_.apply(om);
                }
                auto k = keep.find(ent.net_id);
                if (k != keep.end() &&
                    (ent.net_id == selfId || (k->second.owner == ent.owner && k->second.epoch == ent.epoch))) {
                    world_[ent.net_id].x = k->second.x;
                    world_[ent.net_id].y = k->second.y;
                    world_[ent.net_id].cell = k->second.cell;
                }
            }
            auto me = world_.find(selfId);
            if (me != world_.end()) {
                me->second.x = my_pos_[0];
                me->second.y = my_pos_[1];
                me->second.cell = my_pos_[2];
            }

            {
                ScopedFactApplyGuard guard(fact_filter_);
                facts_ = ev.facts_snapshot;
                fact_filter_.ClearValues();
                for (const auto& kv : facts_) {
                    auto nit = ev.fact_names_snapshot.find(kv.first);
                    const std::string& fname = (nit != ev.fact_names_snapshot.end()) ? nit->second : "";
                    fact_filter_.RecordAppliedValue(kv.first, fname, kv.second);
                }
            }
            quests_ = ev.quests_snapshot;
            if (!ev.world_name.empty()) world_name_ = ev.world_name;
            if (!ev.episode_name.empty()) episode_name_ = ev.episode_name;
            if (!ev.jump_point.empty()) jump_point_ = ev.jump_point;

            world_epoch_ = std::max(world_epoch_, ev.world_epoch);
            local_useq_.clear();
            RebuildBucketedStates();
            rec(LogApplyKind::Reset, true, "");
            if (newerEpoch) {
                ReassertOwnAvatar();
            }
            break;
        }
        default:
            break;
    }
}

void SyncNode::ReassertOwnAvatar() {
    if (IsHost() || world_.count(kAvatarBase + static_cast<uint32_t>(id_)) == 0) return;
    ClientIntent in{};
    in.kind = I_Move;
    in.world_epoch = world_epoch_;
    in.a = my_pos_[0];
    in.b = my_pos_[1];
    in.c = my_pos_[2];
    intents_.push_back(EncodeClientIntent(in));
    ++counters_["reasserts"];
}

void SyncNode::EmitFullReset() {
    StoryEvent e{};
    e.type = E_Reset;
    e.world_epoch = world_epoch_;
    e.world_name = world_name_;
    e.episode_name = episode_name_;
    e.jump_point = jump_point_;
    for (const auto& kv : world_) {
        e.entities.push_back(kv.second);
    }
    e.facts_snapshot = facts_;
    for (const auto& kv : facts_) {
        e.fact_names_snapshot[kv.first] = fact_filter_.LookupName(kv.first);
    }
    e.quests_snapshot = quests_;
    EmitHostEvent(e);
}

void SyncNode::AiTick(uint64_t nowMs, bool frozen) {
    now_ms_ = nowMs;
    const bool hb = (nowMs >= next_heartbeat_ms_);
    if (hb) next_heartbeat_ms_ = nowMs + 1000;

    std::vector<uint32_t> ownedActors;
    for (const auto& kv : world_) {
        if (kv.second.type == kEntActor && kv.second.owner == id_ && !kv.second.dead) {
            ownedActors.push_back(kv.first);
        }
    }

    for (uint32_t id : ownedActors) {
        WorldEntity& t = world_[id];
        bool moved = false;
        if (!frozen && rng_.chance(0.7)) {
            t.x = ClampI32(t.x + static_cast<int32_t>(rng_.range(0, 60)) - 30, 0, 1000);
            t.y = ClampI32(t.y + static_cast<int32_t>(rng_.range(0, 60)) - 30, 0, 1000);
            moved = true;
        }
        if (!moved && !hb) continue;

        auto& us = local_useq_[id];
        if (us.first != t.epoch) us = {t.epoch, 0};
        ++us.second;
        const uint32_t pktId = ++pkt_ctr_;
        upd_hist_.push_back({id, t.epoch, us.second,
                             static_cast<uint32_t>(t.x), static_cast<uint32_t>(t.y), static_cast<uint32_t>(t.cell)});
        if (upd_hist_.size() > 32) upd_hist_.pop_front();

        if (IsHost()) {
            HostProcessActorUpdate(0, pktId, id, t.epoch, us.second, t.x, t.y, t.cell);
        } else {
            WireWriter w;
            w.u32(pktId);
            w.u32(id);
            w.u32(t.epoch);
            w.u32(us.second);
            w.i32(t.x);
            w.i32(t.y);
            w.i32(t.cell);
            SendFramed(0, kPktActorUpdate, w.b, 1 /*UnreliableState*/);
        }
    }
}

void SyncNode::SendDigests(uint64_t nowMs) {
    now_ms_ = nowMs;
    if (!IsHost()) return;
    for (int c = 1; c < num_players_; ++c) {
        if (!peer_up_[static_cast<size_t>(c)]) continue;
        WireWriter w;
        w.u32(static_cast<uint32_t>(ev_log_.size()));
        for (int cat = 0; cat < 4; ++cat) {
            w.u64(ComputeCategoryDigest(cat, c, false));
        }
        SendFramed(c, kPktDigest, w.b);
    }
}

uint64_t SyncNode::ComputeCategoryDigest(int cat, int skipMachine, bool clientSide) const {
    uint64_t h = 1469598103934665603ULL;
    auto mix = [&h](uint64_t v) {
        h ^= v + 0x9E3779B97F4A7C15ULL + (h << 6) + (h >> 2);
        h *= 1099511628211ULL;
    };

    if (cat == 0) {
        mix(world_epoch_);
        mix(HashString64(world_name_));
        mix(HashString64(episode_name_));
        mix(bucketed_story_.digest(0, world_epoch_, ev_log_.size()).hash);
        return h;
    }

    for (const auto& kv : world_) {
        const WorldEntity& t = kv.second;
        const bool inCat = (cat == 1 && (t.type == kEntPlayer || t.type == kEntActor)) ||
                           (cat == 2 && t.type == kEntItem) ||
                           (cat == 3 && t.type == kEntDoor);
        if (!inCat) continue;

        const bool skipPos = (skipMachine >= 0) &&
                             ((t.type == kEntActor && t.owner == skipMachine) ||
                              (t.type == kEntPlayer && t.net_id == kAvatarBase + static_cast<uint32_t>(skipMachine)));
        mix(t.net_id);
        mix(t.type);
        mix(t.ident);
        if (!skipPos) {
            mix(static_cast<uint64_t>(clientSide && bugs_.digestUnstable ? (t.x >> 1) : t.x));
            mix(static_cast<uint64_t>(t.y));
            mix(static_cast<uint64_t>(t.cell));
        }
        mix(static_cast<uint64_t>(t.hp));
        mix(static_cast<uint64_t>(t.darkness_shield));
        mix(t.dead ? 1 : 0);
        mix(t.essential_story_npc ? 1 : 0);
        mix(static_cast<uint64_t>(t.owner + 1));
        mix(t.epoch);
        mix(static_cast<uint64_t>(t.holder + 1));
        mix(t.open ? 1 : 0);
    }
    return h;
}

void SyncNode::WriteFlightDigestAndDetail(uint8_t category, uint64_t /*nowMs*/) {
    if (!recorder_) return;
    const uint64_t seq = IsHost() ? ev_log_.size() : (ev_expected_ - 1);
    if (category == 0) {
        const cofr::DigestEvent d = bucketed_story_.digest(0, world_epoch_, seq);
        recorder_->digest(d);
        const auto entries = bucketed_story_.entries();
        recorder_->digestDetail(0, world_epoch_, seq, entries);
        for (const auto& kv : facts_) {
            const std::string name = fact_filter_.LookupName(kv.first);
            recorder_->entryText(kv.first, kv.second.ValueHash32(), name + " = " + kv.second.ToReadableString());
        }
        for (const auto& kv : quests_) {
            const uint64_t qkey = 0x5155455354000000ULL | kv.first;
            const uint32_t vhash = static_cast<uint32_t>(cofr::hash64(&kv.second, sizeof(kv.second)) & 0xFFFFFFFFu);
            recorder_->entryText(qkey, vhash, "quest." + std::to_string(kv.first) + " = " + std::to_string(kv.second));
        }
    }
}

void SyncNode::DebugSilentOverwriteFact(const std::string& name, uint64_t keyHash, const FactValue& corruptVal) {
    if (keyHash == 0 && !name.empty()) keyHash = HashString64(name);
    fact_filter_.RegisterFactName(keyHash, name);
    facts_[keyHash] = corruptVal;
    bucketed_story_.set(keyHash, corruptVal.ValueHash32());
    if (recorder_) {
        recorder_->marker(cofr::kMarkNote, "ScriptWrite key=" + name + " value=" + corruptVal.ToReadableString());
    }
}

// ---- Actions ----
void SyncNode::ActionMove(int32_t x, int32_t y, int32_t cell) {
    if (!peer_up_[static_cast<size_t>(id_)]) return;
    ClientIntent in{};
    in.kind = I_Move;
    in.world_epoch = world_epoch_;
    in.a = ClampI32(x, 0, 1000);
    in.b = ClampI32(y, 0, 1000);
    in.c = ClampI32(cell, 0, 2);
    my_pos_ = {in.a, in.b, in.c};
    auto it = world_.find(kAvatarBase + static_cast<uint32_t>(id_));
    if (it != world_.end()) {
        it->second.x = in.a;
        it->second.y = in.b;
        it->second.cell = in.c;
    }
    SubmitIntent(in);
}

void SyncNode::ActionFlashlightBurn(uint32_t actorNetId, int32_t burnAmount) {
    if (!peer_up_[static_cast<size_t>(id_)]) return;
    ClientIntent in{};
    in.kind = I_FlashlightBurn;
    in.world_epoch = world_epoch_;
    in.a = static_cast<int32_t>(actorNetId);
    in.b = ClampI32(burnAmount, 1, 10000);
    SubmitIntent(in);
}

void SyncNode::ActionWeaponHit(uint32_t actorNetId, int32_t damage, int32_t optionalBurn) {
    if (!peer_up_[static_cast<size_t>(id_)]) return;
    ClientIntent in{};
    in.kind = I_Hit;
    in.world_epoch = world_epoch_;
    in.a = static_cast<int32_t>(actorNetId);
    in.b = ClampI32(damage, 1, 10000);
    in.c = std::max<int32_t>(0, optionalBurn);
    if (!IsHost()) {
        auto it = world_.find(actorNetId);
        if (it != world_.end() && it->second.darkness_shield == 0 && !it->second.essential_story_npc) {
            it->second.hp -= in.b;
            if (it->second.hp <= 0) {
                it->second.hp = 0;
                it->second.dead = true;
            }
        }
    }
    SubmitIntent(in);
}

void SyncNode::ActionPickup(uint32_t itemNetId) {
    if (!peer_up_[static_cast<size_t>(id_)]) return;
    ClientIntent in{};
    in.kind = I_Pickup;
    in.world_epoch = world_epoch_;
    in.a = static_cast<int32_t>(itemNetId);
    SubmitIntent(in);
}

void SyncNode::ActionDrop(uint32_t itemNetId, int32_t x, int32_t y, int32_t cell) {
    if (!peer_up_[static_cast<size_t>(id_)]) return;
    ClientIntent in{};
    in.kind = I_Drop;
    in.world_epoch = world_epoch_;
    in.a = static_cast<int32_t>(itemNetId);
    in.b = ClampI32(x, 0, 1000);
    in.c = ClampI32(y, 0, 1000);
    in.d = ClampI32(cell, 0, 2);
    SubmitIntent(in);
}

void SyncNode::ActionSpawnSite(int32_t siteId) {
    if (!peer_up_[static_cast<size_t>(id_)]) return;
    ClientIntent in{};
    in.kind = I_Spawn;
    in.world_epoch = world_epoch_;
    in.a = ((siteId % 5) + 5) % 5;
    SubmitIntent(in);
}

void SyncNode::ActionToggleDoor(uint32_t doorNetId) {
    if (!peer_up_[static_cast<size_t>(id_)]) return;
    ClientIntent in{};
    in.kind = I_Activate;
    in.world_epoch = world_epoch_;
    in.a = static_cast<int32_t>(doorNetId);
    SubmitIntent(in);
}

bool SyncNode::ActionSetGlobalFact(const std::string& factName, uint64_t factKey, const FactValue& val) {
    if (!peer_up_[static_cast<size_t>(id_)]) return false;
    if (factKey == 0 && !factName.empty()) {
        factKey = HashString64(factName);
    }
    if (fact_filter_.IsInRemoteApply() || fact_filter_.IsLocalOnlyFact(factName, factKey)) {
        // Still call ShouldCaptureWrite so filter counters increment accurately
        fact_filter_.ShouldCaptureWrite(factKey, factName, val);
        return false;
    }
    if (!IsHost()) {
        // Client checks deduplication before sending intent
        if (!fact_filter_.ShouldCaptureWrite(factKey, factName, val)) {
            return false;
        }
    }
    ClientIntent in{};
    in.kind = I_SetFact;
    in.world_epoch = world_epoch_;
    in.fact_key = factKey;
    in.fact_name = factName;
    in.fact_val = val;
    SubmitIntent(in);
    return true;
}

void SyncNode::ActionAdvanceQuest(uint32_t questId, int32_t stage) {
    if (!peer_up_[static_cast<size_t>(id_)]) return;
    ClientIntent in{};
    in.kind = I_QuestAdvance;
    in.world_epoch = world_epoch_;
    in.a = static_cast<int32_t>(questId);
    in.b = stage;
    SubmitIntent(in);
}

void SyncNode::ActionStoryKillActor(uint32_t actorNetId) {
    if (!IsHost()) return;
    auto it = world_.find(actorNetId);
    if (it == world_.end()) return;
    it->second.hp = 0;
    it->second.darkness_shield = 0;
    it->second.dead = true;
    ++counters_["story_kills"];
    StoryEvent e{};
    e.type = E_Hp;
    e.id = actorNetId;
    e.v = 0;
    e.shield = 0;
    e.flag = 1;
    e.world_epoch = world_epoch_;
    EmitHostEvent(e);
}

uint32_t SyncNode::HostSpawnTakenActor(int32_t x, int32_t y, int32_t cell, int32_t hp, int32_t darknessShield, bool essentialStoryNpc) {
    if (!IsHost()) return 0;
    WorldEntity t{};
    t.net_id = next_net_id_++;
    t.type = kEntActor;
    t.ident = t.net_id;
    t.x = x;
    t.y = y;
    t.cell = cell;
    t.hp = hp;
    t.darkness_shield = std::max<int32_t>(0, darknessShield);
    t.essential_story_npc = essentialStoryNpc;
    world_[t.net_id] = t;

    StoryEvent e{};
    e.type = E_Spawn;
    e.id = t.net_id;
    e.entity = t;
    e.world_epoch = world_epoch_;
    EmitHostEvent(e);
    return t.net_id;
}

uint32_t SyncNode::HostSpawnCombatActor(int32_t xDm, int32_t /*yDm*/, int32_t zDm, int32_t hp, int32_t darknessShield, bool essentialStoryNpc) {
    if (!IsHost()) return 0;
    WorldEntity t{};
    t.net_id = next_net_id_++;
    t.type = kEntActor;
    t.ident = 0xC000u | (t.net_id & 0x3FFFu);
    t.x = xDm;
    t.y = zDm;
    t.cell = 0;
    t.hp = hp;
    t.darkness_shield = std::max<int32_t>(0, darknessShield);
    t.essential_story_npc = essentialStoryNpc;
    world_[t.net_id] = t;

    StoryEvent e{};
    e.type = E_Spawn;
    e.id = t.net_id;
    e.entity = t;
    e.world_epoch = world_epoch_;
    EmitHostEvent(e);

    SetActorOwnerHost(world_[t.net_id], 0, 0 /*Grant*/, true);
    return t.net_id;
}

void SyncNode::PublishLocalPuppetPose(uint64_t nowMs, const PuppetPose& pose) {
    now_ms_ = nowMs;
    my_pos_ = {
        static_cast<int32_t>(std::lround(pose.x * 10.0f)),
        static_cast<int32_t>(std::lround(pose.z * 10.0f)),
        0
    };
    auto avIt = world_.find(kAvatarBase + static_cast<uint32_t>(id_));
    if (avIt != world_.end()) {
        avIt->second.x = my_pos_[0];
        avIt->second.y = my_pos_[1];
        avIt->second.cell = 0;
    }
    PuppetPose p = pose;
    p.pose_seq = ++local_pose_seq_;
    p.sender_time_ms = nowMs;
    const Bytes pkt = EncodePuppetPose(static_cast<uint8_t>(id_), world_epoch_, p);
    if (IsHost()) {
        for (int c = 1; c < num_players_; ++c) {
            if (peer_up_[static_cast<size_t>(c)]) {
                if (recorder_) recorder_->netOut(static_cast<uint32_t>(c), pkt.data(), pkt.size(), 1);
                if (send_cb_) send_cb_(0, c, pkt);
            }
        }
    } else {
        if (recorder_) recorder_->netOut(0, pkt.data(), pkt.size(), 1);
        if (send_cb_) send_cb_(id_, 0, pkt);
    }
}

bool SyncNode::SampleRemotePuppetPose(uint8_t remoteSlot, uint64_t renderNowMs, PuppetPose& outPose) const {
    auto it = pose_interpolators_.find(remoteSlot);
    if (it == pose_interpolators_.end()) return false;
    return it->second.Sample(renderNowMs, outPose);
}

const PoseInterpolator* SyncNode::GetInterpolator(uint8_t remoteSlot) const {
    auto it = pose_interpolators_.find(remoteSlot);
    return it == pose_interpolators_.end() ? nullptr : &it->second;
}

void SyncNode::ClearRemotePuppetPose(uint8_t remoteSlot) {
    pose_interpolators_.erase(remoteSlot);
}

void SyncNode::HostSetInitialWorldMetadata(const std::string& world, const std::string& episode, const std::string& jumpPoint) {
    if (!IsHost()) return;
    world_name_ = world;
    episode_name_ = episode;
    jump_point_ = jumpPoint;
}

void SyncNode::HostBeginLevelTransition(const std::string& world, const std::string& episode, const std::string& jumpPoint) {
    if (!IsHost()) return;
    world_name_ = world;
    episode_name_ = episode;
    jump_point_ = jumpPoint;
    ++world_epoch_;
    barrier_active_ = true;
    barrier_ready_peers_.clear();
    barrier_ready_peers_.insert(0);  // host marks ready when NotifyLocalLevelReady is called
    pose_interpolators_.clear();

    if (own_cb_) {
        own_cb_(3 /*WorldEpoch*/, -1, -1, -1, world_epoch_);
    }

    for (auto& kv : world_) {
        if (kv.second.type == kEntActor) {
            kv.second.owner = -1;
            kv.second.epoch = ++epoch_ctr_;
            if (own_cb_) {
                own_cb_(2 /*Release*/, static_cast<int>(kv.first), -1, -1, kv.second.epoch);
            }
        }
    }
    last_useq_at_host_.clear();

    StoryEvent e{};
    e.type = E_LevelChange;
    e.world_epoch = world_epoch_;
    e.world_name = world_name_;
    e.episode_name = episode_name_;
    e.jump_point = jump_point_;
    EmitHostEvent(e);
    EmitFullReset();
    ++counters_["level_transitions"];
}

void SyncNode::NotifyLocalLevelReady() {
    if (IsHost()) {
        barrier_ready_peers_.insert(0);
        bool allReady = true;
        for (int m = 0; m < num_players_; ++m) {
            if (peer_up_[static_cast<size_t>(m)] && barrier_ready_peers_.count(m) == 0) {
                allReady = false;
                break;
            }
        }
        if (allReady) {
            barrier_active_ = false;
            ++counters_["barriers_released"];
        }
    } else {
        barrier_active_ = false;
        WireWriter w;
        w.u32(world_epoch_);
        SendFramed(0, kPktBarrierReady, w.b);
    }
}

void SyncNode::HostSave() {
    if (!IsHost()) return;
    saved_.world = world_;
    saved_.facts = facts_;
    saved_.quests = quests_;
    saved_.spawned_sites = site_spawned_;
    saved_.world_name = world_name_;
    saved_.episode_name = episode_name_;
    saved_.jump_point = jump_point_;
    has_save_ = true;
    ++counters_["saves"];
}

bool SyncNode::HostLoad() {
    if (!IsHost() || !has_save_) return false;
    ++counters_["loads"];
    std::map<uint32_t, WorldEntity> nw = saved_.world;
    for (auto it = nw.begin(); it != nw.end();) {
        it = (it->second.type == kEntPlayer) ? nw.erase(it) : std::next(it);
    }
    for (const auto& kv : world_) {
        if (kv.second.type == kEntPlayer) {
            nw[kv.first] = kv.second;
        }
    }
    for (auto& kv : nw) {
        if (kv.second.type == kEntActor) {
            kv.second.owner = -1;
            kv.second.epoch = ++epoch_ctr_;
            if (own_cb_) {
                own_cb_(2 /*Release*/, static_cast<int>(kv.first), -1, -1, kv.second.epoch);
            }
        }
    }
    world_ = nw;
    facts_ = saved_.facts;
    quests_ = saved_.quests;
    site_spawned_ = saved_.spawned_sites;
    world_name_ = saved_.world_name;
    episode_name_ = saved_.episode_name;
    jump_point_ = saved_.jump_point;

    fact_filter_.ClearValues();
    for (const auto& kv : facts_) {
        fact_filter_.RecordAppliedValue(kv.first, "", kv.second);
    }
    RebuildBucketedStates();

    ++world_epoch_;
    if (own_cb_) {
        own_cb_(3 /*WorldEpoch*/, -1, -1, -1, world_epoch_);
    }
    last_useq_at_host_.clear();
    EmitFullReset();
    return true;
}

void SyncNode::HostHandlePeerJoin(int peerId) {
    if (peerId <= 0 || peerId >= num_players_) return;
    if (peer_up_[static_cast<size_t>(peerId)]) return;
    peer_up_[static_cast<size_t>(peerId)] = true;
    ownership_svc_.playerJoined(static_cast<coop::PlayerId>(peerId));
    ++counters_["joins"];

    WorldEntity t{};
    t.net_id = kAvatarBase + static_cast<uint32_t>(peerId);
    t.type = kEntPlayer;
    t.hp = 100;
    t.x = last_avatar_pos_[peerId][0];
    t.y = last_avatar_pos_[peerId][1];
    t.cell = last_avatar_pos_[peerId][2];
    world_[t.net_id] = t;

    StoryEvent e{};
    e.type = E_Spawn;
    e.id = t.net_id;
    e.entity = t;
    e.world_epoch = world_epoch_;
    EmitHostEvent(e);
}

void SyncNode::HostHandlePeerLeave(int peerId) {
    if (peerId <= 0 || peerId >= num_players_) return;
    authenticated_peers_.erase(peerId);
    if (!peer_up_[static_cast<size_t>(peerId)]) return;
    peer_up_[static_cast<size_t>(peerId)] = false;
    pose_interpolators_.erase(static_cast<uint8_t>(peerId));
    coop::OwnershipService::Out svcOut;
    ownership_svc_.playerLeft(static_cast<coop::PlayerId>(peerId), static_cast<uint32_t>(now_ms_), svcOut);
    ++counters_["leaves"];

    auto it = world_.find(kAvatarBase + static_cast<uint32_t>(peerId));
    if (it != world_.end()) {
        last_avatar_pos_[peerId] = {it->second.x, it->second.y, it->second.cell};
        world_.erase(it);
        StoryEvent e{};
        e.type = E_Remove;
        e.id = kAvatarBase + static_cast<uint32_t>(peerId);
        e.world_epoch = world_epoch_;
        EmitHostEvent(e);
    }
}

void SyncNode::SetPeerConnected(int peerId, bool connected) {
    if (peerId >= 0 && peerId < num_players_) {
        peer_up_[static_cast<size_t>(peerId)] = connected;
    }
}

bool SyncNode::IsPeerConnected(int peerId) const {
    return peerId >= 0 && peerId < num_players_ && peer_up_[static_cast<size_t>(peerId)];
}

bool SyncNode::IsCaughtUpWithHost(const SyncNode& host) const {
    if (IsHost()) return true;
    const size_t hostEvSize = host.EventLogSize();
    return ack_at_host_.find(id_) == ack_at_host_.end()
               ? (ev_expected_ == hostEvSize + 1 && intent_acked_ == intents_.size())
               : (ev_expected_ == hostEvSize + 1 && intent_acked_ == intents_.size());
}

uint32_t SyncNode::AckedEventAtHost(int clientSlot) const {
    auto it = ack_at_host_.find(clientSlot);
    return it == ack_at_host_.end() ? 0 : it->second;
}

uint32_t SyncNode::IntentExpectedAtHost(int clientSlot) const {
    auto it = intent_expected_at_host_.find(clientSlot);
    return it == intent_expected_at_host_.end() ? 1 : it->second;
}

bool SyncNode::ReplayRecordedPacket(int targetPeer, int whichIdx, bool rawDuplicate) {
    if (!rawDuplicate) {
        if (IsHost()) {
            if (ev_log_.empty()) return false;
            const uint32_t seq = static_cast<uint32_t>((static_cast<size_t>(std::abs(whichIdx)) % ev_log_.size()) + 1);
            const Bytes& e = ev_log_[seq - 1];
            WireWriter w;
            w.u32(1);
            w.u32(seq);
            w.u32(static_cast<uint32_t>(e.size()));
            w.b.insert(w.b.end(), e.begin(), e.end());
            SendFramed(targetPeer, kPktEventBatch, w.b);
            ++counters_["stale_injected"];
            return true;
        }
        if (!upd_hist_.empty() && (whichIdx & 1) == 0 && targetPeer == 0) {
            const auto& u = upd_hist_[static_cast<size_t>(std::abs(whichIdx)) % upd_hist_.size()];
            WireWriter w;
            w.u32(++pkt_ctr_);
            w.u32(u[0]);
            w.u32(u[1]);
            w.u32(u[2]);
            w.i32(static_cast<int32_t>(u[3]));
            w.i32(static_cast<int32_t>(u[4]));
            w.i32(static_cast<int32_t>(u[5]));
            SendFramed(0, kPktActorUpdate, w.b, 1);
            ++counters_["stale_injected"];
            return true;
        }
        if (intents_.empty() || targetPeer != 0) return false;
        const uint32_t seq = static_cast<uint32_t>((static_cast<size_t>(std::abs(whichIdx)) % intents_.size()) + 1);
        const Bytes& e = intents_[seq - 1];
        WireWriter w;
        w.u32(1);
        w.u32(seq);
        w.u32(static_cast<uint32_t>(e.size()));
        w.b.insert(w.b.end(), e.begin(), e.end());
        SendFramed(0, kPktIntentBatch, w.b);
        ++counters_["stale_injected"];
        return true;
    }

    auto it = sent_ring_.find(targetPeer);
    if (it == sent_ring_.end() || it->second.empty()) return false;
    const Bytes& raw = it->second[static_cast<size_t>(std::abs(whichIdx)) % it->second.size()];
    if (send_cb_) {
        send_cb_(id_, targetPeer, raw);
    }
    ++counters_["stale_injected"];
    return true;
}

void SyncNode::ExportReloadState(Bytes& out) const {
    WireWriter w;
    w.u8(static_cast<uint8_t>(id_));
    w.u32(world_epoch_);
    w.str(world_name_);
    w.str(episode_name_);
    w.str(jump_point_);
    w.u32(next_net_id_);
    w.u32(epoch_ctr_);
    w.u32(static_cast<uint32_t>(world_.size()));
    for (const auto& kv : world_) {
        PutEntity(w, kv.second);
    }
    w.u32(static_cast<uint32_t>(facts_.size()));
    for (const auto& kv : facts_) {
        w.u64(kv.first);
        PutFactValue(w, kv.second);
    }
    w.u32(static_cast<uint32_t>(quests_.size()));
    for (const auto& kv : quests_) {
        w.u32(kv.first);
        w.i32(kv.second);
    }
    w.u32(static_cast<uint32_t>(ev_log_.size()));
    for (const auto& ev : ev_log_) {
        w.u32(static_cast<uint32_t>(ev.size()));
        w.b.insert(w.b.end(), ev.begin(), ev.end());
    }
    w.u32(static_cast<uint32_t>(num_players_));
    for (int m = 0; m < num_players_; ++m) {
        w.u8(peer_up_[static_cast<size_t>(m)] ? 1 : 0);
        w.u32(ack_at_host_.count(m) ? ack_at_host_.at(m) : 0);
        w.u32(intent_expected_at_host_.count(m) ? intent_expected_at_host_.at(m) : 1);
    }
    out = std::move(w.b);
}

bool SyncNode::ImportReloadState(const uint8_t* data, size_t size) {
    WireReader r(data, size);
    const uint8_t savedId = r.u8();
    const uint32_t savedEpoch = r.u32();
    const std::string wName = r.str(128);
    const std::string epName = r.str(128);
    const std::string jpName = r.str(128);
    const uint32_t savedNextNetId = r.u32();
    const uint32_t savedEpochCtr = r.u32();
    const uint32_t nEnts = r.u32();
    if (!r.ok || nEnts > 4096) return false;
    std::map<uint32_t, WorldEntity> newWorld;
    for (uint32_t i = 0; i < nEnts && r.ok; ++i) {
        WorldEntity ent = GetEntity(r);
        if (r.ok) newWorld[ent.net_id] = ent;
    }
    const uint32_t nFacts = r.u32();
    if (!r.ok || nFacts > 16384) return false;
    std::map<uint64_t, FactValue> newFacts;
    for (uint32_t i = 0; i < nFacts && r.ok; ++i) {
        const uint64_t k = r.u64();
        const FactValue fv = GetFactValue(r);
        if (r.ok) newFacts[k] = fv;
    }
    const uint32_t nQuests = r.u32();
    if (!r.ok || nQuests > 4096) return false;
    std::map<uint32_t, int32_t> newQuests;
    for (uint32_t i = 0; i < nQuests && r.ok; ++i) {
        const uint32_t qid = r.u32();
        const int32_t st = r.i32();
        if (r.ok) newQuests[qid] = st;
    }
    const uint32_t nEvs = r.u32();
    if (!r.ok || nEvs > 65536) return false;
    std::vector<Bytes> newEvLog;
    newEvLog.reserve(nEvs);
    for (uint32_t i = 0; i < nEvs && r.ok; ++i) {
        const uint32_t len = r.u32();
        if (!r.ok || len > 1048576 || r.i + len > r.n) {
            r.ok = false;
            break;
        }
        newEvLog.emplace_back(r.p + r.i, r.p + r.i + len);
        r.i += len;
    }
    const uint32_t savedNumPlayers = r.u32();
    if (!r.ok || savedNumPlayers > 8) return false;
    std::vector<bool> newPeerUp(static_cast<size_t>(num_players_), false);
    std::map<int, uint32_t> newAck;
    std::map<int, uint32_t> newIntentExp;
    for (uint32_t m = 0; m < savedNumPlayers && r.ok; ++m) {
        const bool up = (r.u8() != 0);
        const uint32_t ack = r.u32();
        const uint32_t iexp = r.u32();
        if (static_cast<int>(m) < num_players_) {
            newPeerUp[m] = up;
            newAck[static_cast<int>(m)] = ack;
            newIntentExp[static_cast<int>(m)] = iexp;
        }
    }
    if (!r.ok) return false;

    id_ = savedId;
    world_epoch_ = savedEpoch;
    world_name_ = wName;
    episode_name_ = epName;
    jump_point_ = jpName;
    next_net_id_ = savedNextNetId;
    epoch_ctr_ = savedEpochCtr;
    world_ = std::move(newWorld);
    facts_ = std::move(newFacts);
    quests_ = std::move(newQuests);
    ev_log_ = std::move(newEvLog);
    peer_up_ = std::move(newPeerUp);
    ack_at_host_ = std::move(newAck);
    intent_expected_at_host_ = std::move(newIntentExp);
    fact_filter_.ClearValues();
    for (const auto& kv : facts_) {
        fact_filter_.RecordAppliedValue(kv.first, "", kv.second);
    }
    RebuildBucketedStates();
    return true;
}

}  // namespace aw2::sync
