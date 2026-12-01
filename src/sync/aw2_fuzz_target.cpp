#include "sync/aw2_sync_core.hpp"
#include "coopfuzz/fuzz.h"

#include <algorithm>
#include <memory>
#include <string>
#include <vector>

namespace coopfuzz {
namespace {

ApplyKind MapApplyKind(aw2::sync::LogApplyKind k) {
    switch (k) {
        case aw2::sync::LogApplyKind::Pos: return ApplyKind::Pos;
        case aw2::sync::LogApplyKind::PlayerPos: return ApplyKind::PlayerPos;
        case aw2::sync::LogApplyKind::Hp: return ApplyKind::Hp;
        case aw2::sync::LogApplyKind::Owner: return ApplyKind::Owner;
        case aw2::sync::LogApplyKind::Holder: return ApplyKind::Holder;
        case aw2::sync::LogApplyKind::Door: return ApplyKind::Door;
        case aw2::sync::LogApplyKind::Spawn: return ApplyKind::Spawn;
        case aw2::sync::LogApplyKind::Remove: return ApplyKind::Remove;
        case aw2::sync::LogApplyKind::Reset: return ApplyKind::Reset;
        case aw2::sync::LogApplyKind::Intent: return ApplyKind::Intent;
    }
    return ApplyKind::Pos;
}

OwnEvent::Kind MapOwnKind(uint8_t k) {
    switch (k) {
        case 0: return OwnEvent::Grant;
        case 1: return OwnEvent::Transfer;
        case 2: return OwnEvent::Release;
        case 3: return OwnEvent::WorldEpoch;
    }
    return OwnEvent::Grant;
}

class Aw2FuzzTarget final : public TargetBase {
public:
    Aw2FuzzTarget(const Scenario& s, const aw2::sync::SyncBugs& bugs)
        : net_(s.machines, s.seed * 31 + 7),
          n_(s.machines),
          link_(s.link) {
        if (!s.profile.empty()) {
            linkProfile(s.profile, link_);
            profile_owns_link_ = true;
        }
        net_.setLink(link_);

        auto sendCb = [this](int from, int to, const aw2::sync::Bytes& pkt) {
            net_.send(from, to, pkt);
        };
        auto applyCb = [this](int machine, uint64_t idem, int ref, uint32_t epoch, uint32_t seq,
                              int origin, aw2::sync::LogApplyKind kind, bool accepted,
                              uint32_t worldEpoch, const char* why) {
            logApply(machine, idem, ref, epoch, seq, origin, MapApplyKind(kind), accepted, worldEpoch, why ? why : "");
        };
        auto ownCb = [this](uint8_t opKind, int ref, int owner, int prevOwner, uint32_t epoch) {
            logOwn(MapOwnKind(opKind), ref, owner, prevOwner, epoch);
        };

        for (int m = 0; m < n_; ++m) {
            nodes_.push_back(std::make_unique<aw2::sync::SyncNode>(
                m, n_, s.seed, bugs, sendCb, applyCb, (m == 0) ? ownCb : aw2::sync::OwnershipCallback(nullptr)));
        }
    }

    uint64_t now() const override { return now_; }
    int machines() const override { return n_; }
    bool connected(int m) const override {
        return m >= 0 && m < n_ && nodes_[0]->IsPeerConnected(m);
    }
    uint64_t repairs(int m) const override {
        return nodes_[static_cast<size_t>(m)]->RepairsCount();
    }

    std::map<std::string, uint64_t> stats() const override {
        std::map<std::string, uint64_t> s = counters_;
        s["net_sent"] = net_.stats().sent;
        s["net_lost"] = net_.stats().lost;
        s["net_dup"] = net_.stats().duplicated;
        s["net_corrupt"] = net_.stats().corrupted;
        s["events"] = nodes_[0]->EventLogSize();
        for (const auto& node : nodes_) {
            for (const auto& kv : node->Counters()) {
                s[kv.first] += kv.second;
            }
        }
        return s;
    }

    std::vector<Thing> view(int m) const override {
        std::vector<Thing> v;
        for (const auto& kv : nodes_[static_cast<size_t>(m)]->Entities()) {
            const auto& e = kv.second;
            Thing t{};
            t.netId = e.net_id;
            t.type = e.type;
            t.ident = e.ident;
            t.x = e.x;
            t.y = e.y;
            t.cell = e.cell;
            t.hp = e.hp;
            t.dead = e.dead;
            t.owner = e.owner;
            t.epoch = e.epoch;
            t.holder = e.holder;
            t.open = e.open;
            v.push_back(t);
        }
        return v;
    }

    uint64_t digest(int m, int cat) const override {
        return nodes_[static_cast<size_t>(m)]->ComputeCategoryDigest(cat, -1, false);
    }

    bool quiescent() const override {
        if (!frozen_ || !net_.idle()) return false;
        const auto& host = *nodes_[0];
        for (int c = 1; c < n_; ++c) {
            if (!host.IsPeerConnected(c)) return false;
            const auto& client = *nodes_[static_cast<size_t>(c)];
            if (host.AckedEventAtHost(c) != host.EventLogSize() ||
                client.EventExpected() != host.EventLogSize() + 1) {
                return false;
            }
            if (client.IntentAcked() != client.IntentCount() ||
                host.IntentExpectedAtHost(c) != client.IntentCount() + 1) {
                return false;
            }
        }
        return true;
    }

    void heal() override {
        frozen_ = true;
        net_.setLink(LinkParams());
        for (int m = 1; m < n_; ++m) {
            if (!nodes_[0]->IsPeerConnected(m)) {
                DoJoin(m);
            }
        }
    }

    void advance(uint64_t toMs) override {
        while (now_ < toMs) {
            now_ = std::min<uint64_t>(now_ + 10, toMs);
            net_.advance(now_);
            for (int m = 0; m < n_; ++m) {
                int from = 0;
                Bytes data;
                while (net_.poll(m, from, data)) {
                    nodes_[static_cast<size_t>(m)]->OnPacket(from, data);
                }
            }
            while (now_ >= next50_) {
                next50_ += 50;
                for (auto& node : nodes_) node->PumpStreams(now_);
            }
            while (now_ >= next200_) {
                next200_ += 200;
                nodes_[0]->OwnershipTick(now_);
                for (auto& node : nodes_) node->AiTick(now_, frozen_);
            }
            while (now_ >= next2000_) {
                next2000_ += 2000;
                nodes_[0]->SendDigests(now_);
            }
        }
    }

    void apply(const Op& op) override {
        ++counters_[std::string("op_") + opName(op.kind)];
        int m = op.m;
        if (m < 0 || m >= n_) m = 0;
        auto& me = *nodes_[static_cast<size_t>(m)];

        switch (op.kind) {
            case OpKind::Join:
                if (m != 0) DoJoin(m);
                return;
            case OpKind::Leave:
                if (m != 0) DoLeave(m);
                return;
            case OpKind::Save:
                nodes_[0]->HostSave();
                return;
            case OpKind::Load:
                nodes_[0]->HostLoad();
                return;
            case OpKind::SetLink: {
                if (profile_owns_link_) return;
                link_.minLatencyMs = static_cast<uint32_t>(op.a);
                link_.maxLatencyMs = std::max<uint32_t>(static_cast<uint32_t>(op.b), link_.minLatencyMs);
                link_.loss = op.c / 1000.0;
                link_.duplicate = op.d / 1000.0;
                if (!frozen_) net_.setLink(link_);
                return;
            }
            case OpKind::Stale:
                DoStale(op);
                return;
            default:
                break;
        }

        if (!nodes_[0]->IsPeerConnected(m)) return;

        switch (op.kind) {
            case OpKind::Move:
                me.ActionMove(op.a, op.b, op.c);
                break;
            case OpKind::Hit: {
                std::vector<uint32_t> ids;
                for (const auto& kv : me.Entities()) {
                    if (kv.second.type == aw2::sync::kEntActor && !kv.second.dead) {
                        ids.push_back(kv.first);
                    }
                }
                if (ids.empty()) return;
                const uint32_t targetId = ids[static_cast<size_t>(op.a) % ids.size()];
                me.ActionWeaponHit(targetId, op.b);
                break;
            }
            case OpKind::Pickup: {
                std::vector<uint32_t> ids;
                for (const auto& kv : me.Entities()) {
                    if (kv.second.type == aw2::sync::kEntItem && kv.second.holder == -1) {
                        ids.push_back(kv.first);
                    }
                }
                if (ids.empty()) return;
                const uint32_t itemId = ids[static_cast<size_t>(op.a) % ids.size()];
                me.ActionPickup(itemId);
                break;
            }
            case OpKind::Drop: {
                std::vector<uint32_t> ids;
                for (const auto& kv : me.Entities()) {
                    if (kv.second.type == aw2::sync::kEntItem && kv.second.holder == m) {
                        ids.push_back(kv.first);
                    }
                }
                if (ids.empty()) return;
                const uint32_t itemId = ids[static_cast<size_t>(op.a) % ids.size()];
                me.ActionDrop(itemId, op.b, op.c, op.d);
                break;
            }
            case OpKind::Spawn:
                me.ActionSpawnSite(op.a);
                break;
            case OpKind::Activate: {
                const uint32_t doorId = aw2::sync::kDoorBase + static_cast<uint32_t>(((op.a % 4) + 4) % 4);
                me.ActionToggleDoor(doorId);
                break;
            }
            default:
                break;
        }
    }

private:
    void DoLeave(int m) {
        if (!nodes_[0]->IsPeerConnected(m)) return;
        nodes_[static_cast<size_t>(m)]->SetPeerConnected(m, false);
        net_.setConnected(m, false);
        nodes_[0]->HostHandlePeerLeave(m);
    }

    void DoJoin(int m) {
        if (nodes_[0]->IsPeerConnected(m)) return;
        nodes_[static_cast<size_t>(m)]->SetPeerConnected(m, true);
        net_.setConnected(m, true);
        nodes_[0]->HostHandlePeerJoin(m);
    }

    void DoStale(const Op& op) {
        const int to = ((op.m % n_) + n_) % n_;
        int from = ((op.a % n_) + n_) % n_;
        if (from == to) from = (to + 1) % n_;
        if (nodes_[static_cast<size_t>(from)]->ReplayRecordedPacket(to, op.b, op.c != 0)) {
            ++counters_["stale_injected"];
        }
    }

    LossyLink net_;
    int n_ = 3;
    LinkParams link_;
    bool profile_owns_link_ = false;
    bool frozen_ = false;
    uint64_t now_ = 0;
    uint64_t next50_ = 50;
    uint64_t next200_ = 200;
    uint64_t next2000_ = 2000;
    std::vector<std::unique_ptr<aw2::sync::SyncNode>> nodes_;
};

std::unique_ptr<ITarget> MakeAw2SyncTarget(const Scenario& s, std::string* err) {
    aw2::sync::SyncBugs bugs{};
    for (const auto& name : s.bugs) {
        if (!aw2::sync::SetSyncBugByName(bugs, name)) {
            if (err) *err = "unknown bug class for target aw2_sync: " + name;
            return nullptr;
        }
    }
    return std::make_unique<Aw2FuzzTarget>(s, bugs);
}

const TargetRegistrar kRegisterAw2Sync(TargetInfo{
    "aw2_sync",
    "Alan Wake 2 host-authoritative sync core with epoch actor ownership, darkness shield, global facts, and 12 mutation twins",
    aw2::sync::AllSyncBugNames(),
    MakeAw2SyncTarget,
});

}  // namespace
}  // namespace coopfuzz
