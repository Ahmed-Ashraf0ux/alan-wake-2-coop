#pragma once

#include <cstdint>
#include <map>
#include <utility>
#include <vector>

namespace aw2::sync {

// Exactly-once client hit identity, unit-testable without the engine.
// Keyed by (hit_epoch, hit_id): the same hit_id in a different epoch is a distinct hit.
struct PendingClientHit {
    uint32_t hit_id = 0;
    uint32_t hit_epoch = 0;
    bool applied = false;
    bool verified = false;
    uint64_t first_seen_ms = 0;
    uint64_t applied_ms = 0;
    float bhp = 0.0f;
    float ahp = 0.0f;
};

class ClientHitLedger {
public:
    using Key = std::pair<uint32_t, uint32_t>;  // (hit_epoch, hit_id)

    static Key MakeKey(uint32_t hit_epoch, uint32_t hit_id) { return {hit_epoch, hit_id}; }

    // Returns true when this call newly marks the hit applied; false when it was
    // already applied (duplicate id in the same epoch is a no-op).
    bool MarkApplied(uint32_t hit_epoch, uint32_t hit_id) { return MarkApplied(hit_epoch, hit_id, 0); }

    bool MarkApplied(uint32_t hit_epoch, uint32_t hit_id, uint64_t now_ms) {
        const Key k = MakeKey(hit_epoch, hit_id);
        auto it = hits_.find(k);
        if (it != hits_.end()) {
            if (it->second.applied) return false;
            it->second.applied = true;
            it->second.applied_ms = now_ms;
            if (it->second.first_seen_ms == 0) it->second.first_seen_ms = now_ms;
            return true;
        }
        PendingClientHit e;
        e.hit_id = hit_id;
        e.hit_epoch = hit_epoch;
        e.applied = true;
        e.first_seen_ms = now_ms;
        e.applied_ms = now_ms;
        hits_.emplace(k, e);
        return true;
    }

    bool IsApplied(uint32_t hit_epoch, uint32_t hit_id) const {
        const auto it = hits_.find(MakeKey(hit_epoch, hit_id));
        return it != hits_.end() && it->second.applied;
    }

    // Returns true when this call newly marks the hit verified; false when unknown,
    // not yet applied, or already verified.
    bool MarkVerified(uint32_t hit_epoch, uint32_t hit_id) {
        const auto it = hits_.find(MakeKey(hit_epoch, hit_id));
        if (it == hits_.end() || !it->second.applied || it->second.verified) return false;
        it->second.verified = true;
        return true;
    }

    bool IsVerified(uint32_t hit_epoch, uint32_t hit_id) const {
        const auto it = hits_.find(MakeKey(hit_epoch, hit_id));
        return it != hits_.end() && it->second.verified;
    }

    const PendingClientHit* Find(uint32_t hit_epoch, uint32_t hit_id) const {
        const auto it = hits_.find(MakeKey(hit_epoch, hit_id));
        return it != hits_.end() ? &it->second : nullptr;
    }

    // Erases entries whose first_seen_ms is older than ttl_ms. Entries with
    // first_seen_ms == 0 carry no clock and are kept. Returns the removed count.
    size_t Expire(uint64_t now_ms, uint64_t ttl_ms) {
        size_t removed = 0;
        for (auto it = hits_.begin(); it != hits_.end();) {
            if (it->second.first_seen_ms != 0 && now_ms >= it->second.first_seen_ms + ttl_ms) {
                it = hits_.erase(it);
                ++removed;
            } else {
                ++it;
            }
        }
        return removed;
    }

    // Collects keys eligible for expiry without erasing (host collects them to
    // attribute expired vs applied_unverified disjointly before erasing).
    std::vector<Key> ExpiredKeys(uint64_t now_ms, uint64_t ttl_ms) const {
        std::vector<Key> out;
        for (const auto& kv : hits_) {
            if (kv.second.first_seen_ms != 0 && now_ms >= kv.second.first_seen_ms + ttl_ms) {
                out.push_back(kv.first);
            }
        }
        return out;
    }

    void Clear() { hits_.clear(); }
    size_t Size() const { return hits_.size(); }

private:
    std::map<Key, PendingClientHit> hits_;
};

}  // namespace aw2::sync
