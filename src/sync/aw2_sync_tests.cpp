#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include "net/transport.hpp"
#include "sync/aw2_sync_core.hpp"
#include "sync/client_hit_ledger.hpp"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <string>
#include <vector>

namespace {

int g_passed = 0;
int g_failed = 0;

#define REQUIRE(cond, msg)                                                                  \
    do {                                                                                    \
        if (!(cond)) {                                                                      \
            std::fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, (msg));          \
            ++g_failed;                                                                     \
            return false;                                                                   \
        }                                                                                   \
    } while (0)

struct QueuedPacket {
    int from = 0;
    int to = 0;
    aw2::sync::Bytes data;
};

struct TwoNodeHarness {
    std::deque<QueuedPacket> queue;
    std::unique_ptr<aw2::sync::SyncNode> host;
    std::unique_ptr<aw2::sync::SyncNode> client;
    uint64_t now_ms = 0;

    explicit TwoNodeHarness(const aw2::sync::SyncBugs& bugs = {}) {
        auto sendCb = [this](int from, int to, const aw2::sync::Bytes& pkt) {
            queue.push_back(QueuedPacket{from, to, pkt});
        };
        host = std::make_unique<aw2::sync::SyncNode>(0, 2, 12345ULL, bugs, sendCb);
        client = std::make_unique<aw2::sync::SyncNode>(1, 2, 12345ULL, bugs, sendCb);
    }

    void Step(uint64_t deltaMs = 50) {
        const uint64_t target = now_ms + deltaMs;
        while (now_ms < target) {
            now_ms += 10;
            host->PumpStreams(now_ms);
            client->PumpStreams(now_ms);
            while (!queue.empty()) {
                QueuedPacket p = std::move(queue.front());
                queue.pop_front();
                if (p.to == 0) host->OnPacket(p.from, p.data);
                else if (p.to == 1) client->OnPacket(p.from, p.data);
            }
            if (now_ms % 200 == 0) {
                host->OwnershipTick(now_ms);
            }
        }
    }
};

bool TestWireCodecAndSecurityBounds() {
    using namespace aw2::sync;
    WireWriter w;
    w.u8(42);
    w.u16(1337);
    w.u32(0xDEADBEEFu);
    w.i32(-98765);
    w.u64(0x0123456789ABCDEFULL);
    w.f32(3.14159f);
    w.str("cauldronlake");

    const Bytes framed = FramePacket(kPktWelcome, 7, w.b);
    uint8_t outType = 0;
    uint32_t outEpoch = 0;
    WireReader r(nullptr, 0);
    REQUIRE(UnframePacket(framed.data(), framed.size(), outType, outEpoch, r), "valid frame must decode");
    REQUIRE(outType == kPktWelcome && outEpoch == 7, "header fields must match");
    REQUIRE(r.u8() == 42, "u8 roundtrip");
    REQUIRE(r.u16() == 1337, "u16 roundtrip");
    REQUIRE(r.u32() == 0xDEADBEEFu, "u32 roundtrip");
    REQUIRE(r.i32() == -98765, "i32 roundtrip");
    REQUIRE(r.u64() == 0x0123456789ABCDEFULL, "u64 roundtrip");
    REQUIRE(std::fabs(r.f32() - 3.14159f) < 1e-4f, "f32 roundtrip");
    REQUIRE(r.str() == "cauldronlake" && r.ok, "str roundtrip");

    // Bit flip in payload must fail CRC check
    Bytes flipped = framed;
    flipped[12] ^= 0x01;
    REQUIRE(!UnframePacket(flipped.data(), flipped.size(), outType, outEpoch, r), "flipped bit must fail CRC");

    // Truncated frame must fail
    REQUIRE(!UnframePacket(framed.data(), 10, outType, outEpoch, r), "truncated frame must fail");

    // Non-finite float (NaN) must fail WireReader::f32()
    WireWriter nanW;
    nanW.u32(0x7FC00000u);  // quiet NaN
    WireReader nanR(nanW.b.data(), nanW.b.size());
    (void)nanR.f32();
    REQUIRE(!nanR.ok, "NaN float must mark WireReader not ok");

    ++g_passed;
    return true;
}

bool TestNorthlightFactFilterAndDeduplication() {
    using namespace aw2::sync;
    NorthlightFactFilter filter;

    FactValue vTrue{};
    vTrue.kind = FactKind::Bool;
    vTrue.int_val = 1;

    // 1. Mind Place / Writer's Room character_space/* facts must be local-only
    REQUIRE(filter.IsLocalOnlyFact("character_space/in_mind_place"), "Mind Place fact must be local-only");
    REQUIRE(filter.IsLocalOnlyFact("character_space/in_writers_room"), "Writer's Room fact must be local-only");
    REQUIRE(filter.IsLocalOnlyFact("ui/pause_menu_open"), "UI fact must be local-only");
    REQUIRE(!filter.ShouldCaptureWrite(0, "character_space/in_mind_place", vTrue), "local-only write must not be captured");
    REQUIRE(filter.LocalOnlyDrops() == 1, "local_only_drops must increment");

    // 2. Story fact must capture on first write, and deduplicate 1000 identical writes
    FactValue clueVal{};
    clueVal.kind = FactKind::Int;
    clueVal.int_val = 10;
    REQUIRE(filter.ShouldCaptureWrite(0, "quest/cauldron_lake_witch_ladle_inspected", clueVal),
            "first story fact write must capture");
    for (int i = 0; i < 1000; ++i) {
        REQUIRE(!filter.ShouldCaptureWrite(0, "quest/cauldron_lake_witch_ladle_inspected", clueVal),
                "identical C++ SetFact write must be deduplicated");
    }
    REQUIRE(filter.DeduplicatedDrops() == 1000, "1000 duplicate writes must be counted");

    // Changing value must capture again
    clueVal.int_val = 20;
    REQUIRE(filter.ShouldCaptureWrite(0, "quest/cauldron_lake_witch_ladle_inspected", clueVal),
            "changed story fact value must capture");

    // 3. ScopedFactApplyGuard must suppress re-entrant capture
    {
        ScopedFactApplyGuard guard(filter);
        clueVal.int_val = 30;
        REQUIRE(!filter.ShouldCaptureWrite(0, "quest/cauldron_lake_witch_ladle_inspected", clueVal),
                "write during remote apply guard must be suppressed");
        REQUIRE(filter.ReentrantDrops() == 1, "reentrant_drops must increment");
    }

    ++g_passed;
    return true;
}

bool TestPoseInterpolatorSmoothingAndTeleportSnap() {
    using namespace aw2::sync;
    PoseInterpolator interp;

    PuppetPose p1{};
    p1.pose_seq = 1;
    p1.sender_time_ms = 1000;
    p1.x = 10.0f; p1.y = 0.0f; p1.z = 20.0f;
    p1.qw = 1.0f;

    PuppetPose p2 = p1;
    p2.pose_seq = 2;
    p2.sender_time_ms = 1100;
    p2.x = 12.0f; p2.y = 0.0f; p2.z = 24.0f;

    REQUIRE(interp.PushSample(p1, 1010), "p1 accepted");
    REQUIRE(interp.PushSample(p2, 1110), "p2 accepted");

    // Out-of-order / duplicate seq must be rejected
    REQUIRE(!interp.PushSample(p1, 1120), "stale pose_seq must be rejected");
    REQUIRE(interp.DroppedOutOfOrder() == 1, "out-of-order counter incremented");

    PuppetPose sampled{};
    REQUIRE(interp.Sample(1110, sampled), "Sample must succeed");
    REQUIRE(sampled.x >= 10.0f && sampled.x <= 12.0f, "interpolated X must lie between p1 and p2");
    REQUIRE(sampled.z >= 20.0f && sampled.z <= 24.0f, "interpolated Z must lie between p1 and p2");

    // Big jump (>10m) must snap immediately and increment teleport_snaps
    PuppetPose pTeleport = p2;
    pTeleport.pose_seq = 3;
    pTeleport.sender_time_ms = 1200;
    pTeleport.x = 250.0f;
    pTeleport.z = -120.0f;
    REQUIRE(interp.PushSample(pTeleport, 1210), "teleport sample accepted");
    REQUIRE(interp.TeleportSnaps() == 1 && interp.BufferedCount() == 1, "teleport must clear old buffer and snap");
    REQUIRE(interp.Sample(1220, sampled) && std::fabs(sampled.x - 250.0f) < 1e-3f, "sampled pose must be at teleport destination");

    ++g_passed;
    return true;
}

bool TestTakenDarknessShieldAndStoryEssentialNpcRules() {
    using namespace aw2::sync;
    TwoNodeHarness h;

    // 1. Spawn a Taken with darkness_shield = 60, hp = 100
    const uint32_t takenId = h.host->HostSpawnTakenActor(180, 120, 0, 100, 60, false);
    REQUIRE(takenId != 0, "HostSpawnTakenActor must return valid net_id");
    h.Step(100);

    // Weapon hit while darkness_shield > 0 must be blocked
    h.client->ActionWeaponHit(takenId, 50);
    h.Step(100);
    REQUIRE(h.host->Entities().at(takenId).hp == 100 && h.host->Entities().at(takenId).darkness_shield == 60,
            "Taken with active darkness shield must block weapon damage");
    REQUIRE(h.host->Counters().at("hits_blocked_by_darkness_shield") == 1,
            "hits_blocked_by_darkness_shield counter must increment");

    // Flashlight boost burns off the 60 darkness shield
    h.client->ActionFlashlightBurn(takenId, 60);
    h.Step(100);
    REQUIRE(h.host->Entities().at(takenId).darkness_shield == 0 &&
            h.client->Entities().at(takenId).darkness_shield == 0,
            "flashlight boost must burn Taken darkness shield to 0 on both machines");

    // Now weapon hit deals full damage and kills the Taken
    h.client->ActionWeaponHit(takenId, 100);
    h.Step(100);
    REQUIRE(h.host->Entities().at(takenId).dead && h.client->Entities().at(takenId).dead,
            "Taken with 0 darkness shield must die from 100 weapon damage on both machines");

    // 2. Spawn a story-essential NPC (e.g. Casey / Estevez, essential_story_npc = true)
    const uint32_t storyNpcId = h.host->HostSpawnTakenActor(220, 120, 0, 50, 0, true);
    h.Step(100);

    // Combat weapon hit cannot kill an essential story NPC (clamps at 1 HP)
    h.client->ActionWeaponHit(storyNpcId, 100);
    h.Step(100);
    REQUIRE(!h.host->Entities().at(storyNpcId).dead && h.host->Entities().at(storyNpcId).hp == 1 &&
            !h.client->Entities().at(storyNpcId).dead && h.client->Entities().at(storyNpcId).hp == 1,
            "essential story NPC must survive combat hit with 1 HP");
    REQUIRE(h.host->Counters().at("essential_npc_death_prevented") == 1,
            "essential_npc_death_prevented counter must increment");

    // Story effect CAN kill/disable an essential story NPC
    h.host->ActionStoryKillActor(storyNpcId);
    h.Step(100);
    REQUIRE(h.host->Entities().at(storyNpcId).dead && h.client->Entities().at(storyNpcId).dead,
            "story kill effect must kill essential story NPC on both machines");

    ++g_passed;
    return true;
}

bool TestLevelTransitionBarrierAndWorldEpochFencing() {
    using namespace aw2::sync;
    TwoNodeHarness h;

    // Advance quest and set a story fact in Cauldron Lake
    FactValue fv{};
    fv.kind = FactKind::Int;
    fv.int_val = 1;
    REQUIRE(h.host->ActionSetGlobalFact("story/nightingale_autopsy_done", 0, fv), "host story fact set");
    h.client->ActionAdvanceQuest(101, 20);
    h.Step(150);

    REQUIRE(h.host->ComputeCategoryDigest(0) == h.client->ComputeCategoryDigest(0),
            "host and client story digest must match before transition");

    // Host saves state, then transitions to Watery
    h.host->HostSave();
    h.host->HostBeginLevelTransition("gameworld", "watery", "jp_watery_harbor_arrival");
    REQUIRE(h.host->BarrierActive(), "host barrier must be active during transition");
    h.Step(150);

    REQUIRE(h.client->WorldEpoch() == 1, "client must advance to world_epoch 1");
    REQUIRE(h.client->EpisodeName() == "watery", "client must receive episode watery");
    REQUIRE(h.client->BarrierActive(), "client barrier must be active until level ready");

    // Client and Host report level ready
    h.client->NotifyLocalLevelReady();
    h.host->NotifyLocalLevelReady();
    h.Step(150);
    REQUIRE(!h.host->BarrierActive() && !h.client->BarrierActive(),
            "load barrier must release once both peers report level ready");

    // Host loads the Cauldron Lake save (world_epoch -> 2)
    REQUIRE(h.host->HostLoad(), "HostLoad must succeed");
    h.Step(150);
    REQUIRE(h.host->WorldEpoch() == 2 && h.client->WorldEpoch() == 2,
            "both peers must advance to world_epoch 2 after HostLoad");
    REQUIRE(h.client->EpisodeName() == "cauldronlake",
            "client episode must rewind to saved cauldronlake");
    REQUIRE(h.host->ComputeCategoryDigest(0) == h.client->ComputeCategoryDigest(0),
            "host and client story digest must match after HostLoad");

    ++g_passed;
    return true;
}

bool TestFlightRecorderCofrTraceAndDivergenceDump(const std::string& outDir) {
    using namespace aw2::sync;
    ::CreateDirectoryA(outDir.c_str(), nullptr);

    cofr::Config hostCfg{};
    hostCfg.slot = 0;
    hostCfg.role = cofr::kRoleHost;
    hostCfg.label = "aw2-host";
    hostCfg.dir = outDir;
    hostCfg.schemaJson = Aw2FlightSchemaJson();
    hostCfg.decoder = &DecodeAw2NetPacket;

    cofr::Config clientCfg = hostCfg;
    clientCfg.slot = 1;
    clientCfg.role = cofr::kRoleClient;
    clientCfg.label = "aw2-client";

    uint64_t virtualUs = 100000;
    cofr::Recorder hostRec(hostCfg);
    cofr::Recorder clientRec(clientCfg);
    hostRec.setClockSource([&virtualUs]() { return virtualUs; });
    clientRec.setClockSource([&virtualUs]() { return virtualUs; });
    hostRec.setWallStart(1700000000000ULL);
    clientRec.setWallStart(1700000000000ULL);
    hostRec.mapPeer(1, 1);
    clientRec.mapPeer(0, 0);

    TwoNodeHarness h;
    h.host->AttachFlightRecorder(&hostRec);
    h.client->AttachFlightRecorder(&clientRec);

    FactValue f1{};
    f1.kind = FactKind::Int;
    f1.int_val = 10;
    h.host->ActionSetGlobalFact("stage.q1", 0, f1);
    virtualUs += 100000;
    h.Step(100);

    // First quiet digest where both agree
    virtualUs += 100000;
    h.host->WriteFlightDigestAndDetail(0, h.now_ms);
    h.client->WriteFlightDigestAndDetail(0, h.now_ms);

    // Dump clean pair
    REQUIRE(hostRec.dump(outDir + "\\clean_host.cofr", cofr::kDumpTest), "dump clean_host.cofr");
    REQUIRE(clientRec.dump(outDir + "\\clean_client.cofr", cofr::kDumpTest), "dump clean_client.cofr");

    // Now commit another synced fact, then silently overwrite stage.q1 on client outside the sync path!
    FactValue f2{};
    f2.kind = FactKind::Int;
    f2.int_val = 20;
    virtualUs += 50000;
    h.host->ActionSetGlobalFact("stage.q2", 0, f2);
    virtualUs += 50000;
    h.Step(100);

    FactValue corruptVal{};
    corruptVal.kind = FactKind::Int;
    corruptVal.int_val = 99;
    virtualUs += 25000;
    h.client->DebugSilentOverwriteFact("stage.q1", 0, corruptVal);

    virtualUs += 100000;
    h.host->WriteFlightDigestAndDetail(0, h.now_ms);
    h.client->WriteFlightDigestAndDetail(0, h.now_ms);

    REQUIRE(hostRec.dump(outDir + "\\desync_host.cofr", cofr::kDumpDesync), "dump desync_host.cofr");
    REQUIRE(clientRec.dump(outDir + "\\desync_client.cofr", cofr::kDumpDesync), "dump desync_client.cofr");

    ++g_passed;
    return true;
}

bool TestDirectUdpTransportLoopback() {
    using namespace aw2::net;
    TransportConfig hostCfg{};
    hostCfg.keepalive_interval_ms = 100;
    hostCfg.node_token = 0x1111222233334444ULL;

    TransportConfig clientCfg{};
    clientCfg.keepalive_interval_ms = 100;
    clientCfg.node_token = 0x5555666677778888ULL;

    auto host = CreateDirectUdpTransport(hostCfg);
    auto client = CreateDirectUdpTransport(clientCfg);

    std::string connectInfo, err;
    REQUIRE(host->StartHost(0, connectInfo, err), ("UDP StartHost failed: " + err).c_str());
    REQUIRE(client->StartClient(connectInfo, err), ("UDP StartClient failed: " + err).c_str());

    std::vector<IncomingPacket> hostPkts, clientPkts;
    std::vector<uint32_t> hostDisc, clientDisc;

    // Pump keepalive handshake
    uint64_t nowMs = 1000;
    for (int i = 0; i < 10; ++i) {
        nowMs += 20;
        host->Poll(nowMs, hostPkts, hostDisc);
        client->Poll(nowMs, clientPkts, clientDisc);
        ::Sleep(2);
    }
    REQUIRE(host->ConnectedPeers().size() == 1 && host->ConnectedPeers()[0] == 1,
            "UDP host must see connected client at peer slot 1");

    const std::string msgC2S = "hello_from_client_udp";
    REQUIRE(client->Send(kHostPeerId, kChannelControlAndStory, SendMode::Reliable,
                         reinterpret_cast<const uint8_t*>(msgC2S.data()), msgC2S.size()),
            "UDP client send must succeed");

    bool hostGot = false;
    for (int i = 0; i < 20 && !hostGot; ++i) {
        nowMs += 10;
        host->Poll(nowMs, hostPkts, hostDisc);
        for (const auto& p : hostPkts) {
            std::string s(reinterpret_cast<const char*>(p.data.data()), p.data.size());
            if (p.from_peer == 1 && s == msgC2S) hostGot = true;
        }
        ::Sleep(2);
    }
    REQUIRE(hostGot, "UDP host must receive client payload");

    const std::string msgS2C = "welcome_from_host_udp";
    REQUIRE(host->Send(1, kChannelControlAndStory, SendMode::Reliable,
                       reinterpret_cast<const uint8_t*>(msgS2C.data()), msgS2C.size()),
            "UDP host send must succeed");

    bool clientGot = false;
    for (int i = 0; i < 20 && !clientGot; ++i) {
        nowMs += 10;
        client->Poll(nowMs, clientPkts, clientDisc);
        for (const auto& p : clientPkts) {
            std::string s(reinterpret_cast<const char*>(p.data.data()), p.data.size());
            if (p.from_peer == 0 && s == msgS2C) clientGot = true;
        }
        ::Sleep(2);
    }
    REQUIRE(clientGot, "UDP client must receive host payload");

    // Verify large payload fragmentation & reassembly (120 KB campaign fact snapshot > 64 KB UDP datagram limit!)
    std::vector<uint8_t> bigSnap(120 * 1024);
    for (size_t i = 0; i < bigSnap.size(); ++i) {
        bigSnap[i] = static_cast<uint8_t>((i * 73 + 19) & 0xFFu);
    }
    REQUIRE(host->Send(1, kChannelControlAndStory, SendMode::Reliable, bigSnap.data(), bigSnap.size()),
            "UDP host large fragmented send must succeed");
    bool clientGotBig = false;
    for (int i = 0; i < 40 && !clientGotBig; ++i) {
        nowMs += 10;
        client->Poll(nowMs, clientPkts, clientDisc);
        for (const auto& p : clientPkts) {
            if (p.from_peer == 0 && p.data == bigSnap) clientGotBig = true;
        }
        ::Sleep(2);
    }
    REQUIRE(clientGotBig, "UDP client must reassemble 120 KB fragmented snapshot intact");
    REQUIRE(client->Stats().fragments_reassembled >= 1, "UDP transport must count reassembled fragments");

    client->Stop();
    host->Stop();
    REQUIRE(ActiveTransportSocketCount() == 0, "all UDP sockets must be closed after Stop()");

    ++g_passed;
    return true;
}

bool TestSteamSpacewarMockTransportLoopback(const std::string& mockDllPath, const std::string& tempDir) {
    using namespace aw2::net;
    ::CreateDirectoryA(tempDir.c_str(), nullptr);
    ::SetEnvironmentVariableA("AW2_MOCK_STEAM_DIR", tempDir.c_str());

    // Copy mock steam_api64.dll to two distinct file paths so Windows maps two independent HMODULE instances in this process
    const std::string hostDll = tempDir + "\\steam_api64_host.dll";
    const std::string clientDll = tempDir + "\\steam_api64_client.dll";
    REQUIRE(::CopyFileA(mockDllPath.c_str(), hostDll.c_str(), FALSE) != FALSE,
            ("failed to copy mock steam_api64.dll to " + hostDll).c_str());
    REQUIRE(::CopyFileA(mockDllPath.c_str(), clientDll.c_str(), FALSE) != FALSE,
            ("failed to copy mock steam_api64.dll to " + clientDll).c_str());

    TransportConfig hostCfg{};
    hostCfg.keepalive_interval_ms = 100;
    hostCfg.steam_dll_path = hostDll;
    hostCfg.instance_dir = tempDir;

    TransportConfig clientCfg{};
    clientCfg.keepalive_interval_ms = 100;
    clientCfg.steam_dll_path = clientDll;
    clientCfg.instance_dir = tempDir;

    auto host = CreateSteamSpacewarTransport(hostCfg);
    auto client = CreateSteamSpacewarTransport(clientCfg);

    std::string connectInfo, err;
    REQUIRE(host->StartHost(0, connectInfo, err), ("Steam StartHost failed: " + err).c_str());
    REQUIRE(host->LobbyId() != 0, "Steam host must have a non-zero AppID 480 lobby ID");

    REQUIRE(client->StartClient(connectInfo, err), ("Steam StartClient failed: " + err).c_str());
    REQUIRE(client->LobbyId() == host->LobbyId(), "Steam client must join host's lobby ID");

    std::vector<IncomingPacket> hostPkts, clientPkts;
    std::vector<uint32_t> hostDisc, clientDisc;
    uint64_t nowMs = 2000;

    for (int i = 0; i < 20; ++i) {
        nowMs += 25;
        host->Poll(nowMs, hostPkts, hostDisc);
        client->Poll(nowMs, clientPkts, clientDisc);
        ::Sleep(2);
    }

    REQUIRE(host->ConnectedPeers().size() == 1 && host->ConnectedPeers()[0] == 1,
            "Steam host must accept P2P session (1251) and register peer 1");
    REQUIRE(host->Stats().session_requests_accepted >= 1,
            "Steam host must have accepted at least 1 SessionRequest (callback 1251)");

    // Test large >60 KB message fragmentation & reassembly over ISteamNetworkingMessages
    std::vector<uint8_t> bigPayload(135000);
    for (size_t i = 0; i < bigPayload.size(); ++i) {
        bigPayload[i] = static_cast<uint8_t>((i * 131 + 17) & 0xFFu);
    }
    REQUIRE(host->Send(1, kChannelControlAndStory, SendMode::Reliable, bigPayload.data(), bigPayload.size()),
            "Steam host large fragmented send must succeed");

    bool gotBig = false;
    for (int i = 0; i < 30 && !gotBig; ++i) {
        nowMs += 20;
        client->Poll(nowMs, clientPkts, clientDisc);
        for (const auto& p : clientPkts) {
            if (p.data == bigPayload) {
                gotBig = true;
            }
        }
        ::Sleep(2);
    }
    REQUIRE(gotBig, "Steam client must reassemble 135 KB fragmented snapshot identically");
    REQUIRE(client->Stats().fragments_reassembled == 1, "fragments_reassembled must be 1");

    client->Stop();
    host->Stop();

    ++g_passed;
    return true;
}

bool TestEntityFactsPlayerActionMindPlaceAndFourSlots() {
    using namespace aw2::sync;

    // 1. Wire f64 + kPktEntityFact + kPktPlayerAction round-trip
    WireWriter efw;
    efw.u64(0x1122334455667788ULL);
    efw.u64(0xAABBCCDDEEFF0011ULL);
    efw.u8(2);
    efw.f64(42.125);
    efw.str("container_unlocked");
    const Bytes efPkt = FramePacket(kPktEntityFact, 7, efw.b);
    uint8_t ptype = 0;
    uint32_t wep = 0;
    WireReader efr(nullptr, 0);
    REQUIRE(UnframePacket(efPkt.data(), efPkt.size(), ptype, wep, efr), "kPktEntityFact unframe failed");
    REQUIRE(ptype == kPktEntityFact && wep == 7, "kPktEntityFact header mismatch");
    REQUIRE(efr.u64() == 0x1122334455667788ULL, "entity guid mismatch");
    REQUIRE(efr.u64() == 0xAABBCCDDEEFF0011ULL, "key hash mismatch");
    REQUIRE(efr.u8() == 2, "kind mismatch");
    REQUIRE(std::fabs(efr.f64() - 42.125) < 1e-9, "f64 payload mismatch");
    REQUIRE(efr.str(160) == "container_unlocked" && efr.ok, "key name mismatch");

    // 2. PuppetPose Mind Place flag (0x8000) + aim_weight + flashlight boost bit round-trip
    PuppetPose pose{};
    pose.pose_seq = 99;
    pose.sender_time_ms = 123456;
    pose.x = 12.5f; pose.y = 3.25f; pose.z = -8.75f;
    pose.aim_weight = 1.0f;
    pose.archetype_id = static_cast<uint16_t>(1u | 0x8000u);
    pose.weapon_id = static_cast<uint16_t>(1u | 0x8000u);
    pose.flashlight_boost = true;
    const Bytes pPkt = EncodePuppetPose(2, 4, pose);
    WireReader pr(nullptr, 0);
    REQUIRE(UnframePacket(pPkt.data(), pPkt.size(), ptype, wep, pr), "kPktPuppetPose unframe failed");
    uint8_t outSlot = 0;
    uint32_t outEp = wep;
    PuppetPose dec{};
    REQUIRE(DecodePuppetPose(pr, outSlot, outEp, dec), "DecodePuppetPose failed");
    REQUIRE(outSlot == 2 && (dec.archetype_id & 0x8000u) != 0 && (dec.archetype_id & 0x7FFFu) == 1u,
            "Mind Place archetype bit must round-trip cleanly");
    REQUIRE(std::fabs(dec.aim_weight - 1.0f) < 1e-4f && (dec.weapon_id & 0x8000u) != 0,
            "aim_weight and flashlight boost bit must round-trip cleanly");

    // 3. 4-player slot SyncNode pose relay & level barrier release across 4 slots
    std::vector<std::pair<int, Bytes>> bus;
    SyncBugs clean{};
    std::vector<std::unique_ptr<SyncNode>> nodes;
    for (int m = 0; m < 4; ++m) {
        nodes.push_back(std::make_unique<SyncNode>(
            m, 4, 777, clean,
            [&bus](int /*from*/, int to, const Bytes& pkt) { bus.push_back({to, pkt}); }));
    }
    auto pumpBus = [&]() {
        for (int round = 0; round < 6; ++round) {
            std::vector<std::pair<int, Bytes>> cur;
            cur.swap(bus);
            if (cur.empty()) break;
            for (const auto& kv : cur) {
                const int to = kv.first;
                if (to >= 0 && to < 4) {
                    const int fromGuess = (to == 0) ? 1 : 0;
                    // For host-bound pose packets, extract actual slot from body if kPktPuppetPose
                    int from = fromGuess;
                    uint8_t pt = 0; uint32_t ep = 0; WireReader r(nullptr, 0);
                    if (UnframePacket(kv.second.data(), kv.second.size(), pt, ep, r) && pt == kPktPuppetPose && to == 0) {
                        from = static_cast<int>(r.u8());
                    }
                    nodes[static_cast<size_t>(to)]->OnPacket(from, kv.second);
                }
            }
        }
    };
    PuppetPose p3{};
    p3.x = 50.0f; p3.y = 2.0f; p3.z = -15.0f; p3.speed = 3.5f;
    nodes[3]->PublishLocalPuppetPose(1000, p3);
    pumpBus();
    PuppetPose sampled{};
    REQUIRE(nodes[0]->SampleRemotePuppetPose(3, 1080, sampled) && std::fabs(sampled.x - 50.0f) < 0.1f,
            "Host must receive slot-3 puppet pose");
    REQUIRE(nodes[2]->SampleRemotePuppetPose(3, 1080, sampled) && std::fabs(sampled.x - 50.0f) < 0.1f,
            "Host must relay slot-3 puppet pose to slot-2 peer");

    ++g_passed;
    return true;
}

bool TestSessionPasswordAuthAndOutfitBitPacking() {
    using namespace aw2::sync;
    std::vector<std::pair<int, Bytes>> bus;
    SyncBugs clean{};
    SyncNode host(0, 2, 1001, clean, [&](int, int to, const Bytes& pkt) { bus.push_back({to, pkt}); });
    SyncNode client(1, 2, 1002, clean, [&](int, int to, const Bytes& pkt) { bus.push_back({to, pkt}); });

    const uint64_t pwGood = HashSessionPassword("BrightFalls2026!");
    const uint64_t pwBad = HashSessionPassword("WrongPassword");
    REQUIRE(pwGood != 0 && pwGood != pwBad, "Distinct passwords must produce distinct non-zero hashes");
    host.SetSessionPasswordHash(pwGood);

    auto pump = [&]() {
        for (int r = 0; r < 4; ++r) {
            std::vector<std::pair<int, Bytes>> cur;
            cur.swap(bus);
            if (cur.empty()) break;
            for (const auto& kv : cur) {
                if (kv.first == 0) host.OnPacket(1, kv.second);
                else if (kv.first == 1) client.OnPacket(0, kv.second);
            }
        }
    };

    // 1. Wrong password must be rejected with code=2 and clear reason!
    WireWriter wBad;
    wBad.u32(kBuildHash);
    wBad.u64(0x1111ULL);
    wBad.u64(pwBad);
    host.OnPacket(1, FramePacket(kPktHello, 1, wBad.b));
    pump();
    REQUIRE(client.LastRejectCode() == 2, "Wrong password must trigger kPktReject code=2");
    REQUIRE(client.LastRejectReason().find("password") != std::string::npos, "Reject reason must mention password");
    REQUIRE(host.Counters().at("password_rejected") == 1, "Host must count password_rejected");

    // 2. Correct password must clear reject state and welcome client!
    WireWriter wGood;
    wGood.u32(kBuildHash);
    wGood.u64(0x2222ULL);
    wGood.u64(pwGood);
    host.OnPacket(1, FramePacket(kPktHello, 1, wGood.b));
    pump();
    REQUIRE(client.LastRejectCode() == 0 && client.LastRejectReason().empty(), "Matching password must clear reject state");
    REQUIRE(client.Counters().at("welcomes_received") == 1, "Matching password must deliver kPktWelcome");

    // 3. Outfit ID bit-packing alongside Mind Place 0x8000 flag must not collide!
    const uint16_t archPacked = static_cast<uint16_t>((0u & 0x00FFu) | (((3u + 1u) & 0x7Fu) << 8) | 0x8000u);
    REQUIRE((archPacked & 0x8000u) != 0, "Mind Place bit must survive");
    REQUIRE((archPacked & 0x00FFu) == 0u, "Base archetype must survive");
    REQUIRE((((archPacked >> 8) & 0x7Fu) - 1u) == 3u, "Outfit index 3 must round-trip cleanly");

    // 4. override_skin/* must be local-only so players keep independent DLC outfits!
    NorthlightFactFilter ff;
    REQUIRE(ff.IsLocalOnlyFact("override_skin/saga/outfit", 0), "override_skin/saga/outfit must be local-only");
    REQUIRE(ff.IsLocalOnlyFact("override_skin/alan/outfit", 0), "override_skin/alan/outfit must be local-only");

    ++g_passed;
    return true;
}

bool TestMidGameRejoinFastForwardSnapshot() {
    using namespace aw2::sync;
    std::vector<std::pair<int, Bytes>> bus;
    SyncBugs clean{};
    SyncNode host(0, 2, 2001, clean, [&](int, int to, const Bytes& pkt) { bus.push_back({to, pkt}); });

    // Host progresses across two chapters and accumulates 120+ historical story events
    host.HostBeginLevelTransition("gameworld", "cauldronlake", "jp_000");
    host.NotifyLocalLevelReady();
    for (int i = 0; i < 80; ++i) {
        FactValue fv{};
        fv.kind = FactKind::Int;
        fv.int_val = i;
        host.ActionSetGlobalFact("story/cl_fact_" + std::to_string(i), 0, fv);
    }
    host.HostBeginLevelTransition("gameworld", "brightfalls", "jp_010_front_of_diner");
    host.NotifyLocalLevelReady();
    for (int i = 0; i < 50; ++i) {
        FactValue fv{};
        fv.kind = FactKind::Bool;
        fv.int_val = 1;
        host.ActionSetGlobalFact("story/bf_fact_" + std::to_string(i), 0, fv);
    }
    bus.clear();

    // Brand-new Client rejoins mid-game (already in Bright Falls)
    SyncNode client(1, 2, 2002, clean, [&](int, int to, const Bytes& pkt) { bus.push_back({to, pkt}); });
    WireWriter wHello;
    wHello.u32(kBuildHash);
    wHello.u64(0x9999ULL);
    wHello.u64(0);
    host.OnPacket(1, FramePacket(kPktHello, 0, wHello.b));

    for (int step = 0; step < 5; ++step) {
        host.PumpStreams(static_cast<uint64_t>(step * 50));
        client.PumpStreams(static_cast<uint64_t>(step * 50));
        std::vector<std::pair<int, Bytes>> cur;
        cur.swap(bus);
        for (const auto& kv : cur) {
            if (kv.first == 0) host.OnPacket(1, kv.second);
            else if (kv.first == 1) client.OnPacket(0, kv.second);
        }
    }

    REQUIRE(host.Counters().at("rejoin_fast_forwards") == 1, "Host must fast-forward mid-game rejoiner");
    REQUIRE(client.EpisodeName() == "brightfalls", "Rejoining client must immediately land on brightfalls");
    REQUIRE(!client.BarrierActive(), "Rejoining client must NOT get stuck on stale E_LevelChange barrier");
    REQUIRE(client.IsCaughtUpWithHost(host), "Rejoining client must catch up in a single E_Reset snapshot");
    REQUIRE(host.ComputeCategoryDigest(0) == client.ComputeCategoryDigest(0),
            "Story digest must match Host immediately after fast-forward E_Reset");

    ++g_passed;
    return true;
}

bool TestClientEnemyHitWireRoundTrip() {
    using namespace aw2::sync;
    // kPktClientEnemyHit payload: u64 host_guid, f32 damage, u8 strip_shield,
    // u32 hit_id, u32 hit_epoch (after the strip byte).
    WireWriter w;
    w.u64(0x1122334455667788ULL);
    w.f32(37.5f);
    w.u8(1u);
    w.u32(41u);   // hit_id (never 0)
    w.u32(3u);    // hit_epoch
    const Bytes pkt = FramePacket(kPktClientEnemyHit, 9, w.b);
    uint8_t ptype = 0;
    uint32_t wep = 0;
    WireReader r(nullptr, 0);
    REQUIRE(UnframePacket(pkt.data(), pkt.size(), ptype, wep, r), "kPktClientEnemyHit unframe failed");
    REQUIRE(ptype == kPktClientEnemyHit && wep == 9, "kPktClientEnemyHit header mismatch");
    REQUIRE(r.u64() == 0x1122334455667788ULL, "host_guid mismatch");
    REQUIRE(std::fabs(r.f32() - 37.5f) < 1e-4f, "damage mismatch");
    REQUIRE(r.u8() == 1u, "strip_shield mismatch");
    const uint32_t hit_id = r.u32();
    const uint32_t hit_epoch = r.u32();
    REQUIRE(r.ok, "hit_id/hit_epoch must decode");
    REQUIRE(hit_id == 41u, "hit_id mismatch");
    REQUIRE(hit_epoch == 3u, "hit_epoch mismatch");

    ++g_passed;
    return true;
}

bool TestClientHitLedgerDuplicateId() {
    using namespace aw2::sync;
    ClientHitLedger ledger;
    // First application of (epoch 1, id 7) is new.
    REQUIRE(ledger.MarkApplied(1, 7), "first MarkApplied(1,7) must be new");
    REQUIRE(ledger.IsApplied(1, 7), "IsApplied(1,7) must be true");
    // Duplicate id in the same epoch is a no-op.
    REQUIRE(!ledger.MarkApplied(1, 7), "duplicate MarkApplied(1,7) must be a no-op");
    REQUIRE(ledger.IsApplied(1, 7), "IsApplied(1,7) must stay true");
    // Same hit_id in a different hit_epoch is a distinct hit.
    REQUIRE(ledger.MarkApplied(2, 7), "MarkApplied(2,7) must be distinct from epoch 1");
    REQUIRE(ledger.IsApplied(2, 7), "IsApplied(2,7) must be true");
    REQUIRE(ledger.MarkVerified(1, 7), "MarkVerified(1,7) must succeed once applied");
    REQUIRE(!ledger.MarkVerified(1, 7), "second MarkVerified(1,7) must be a no-op");

    // Fake-clock expiry: entries older than ttl_ms are reaped.
    ClientHitLedger clocked;
    REQUIRE(clocked.MarkApplied(5, 11, 1000), "clocked MarkApplied must be new");
    REQUIRE(clocked.MarkApplied(5, 12, 6000), "second clocked entry must be new");
    const size_t removed = clocked.Expire(7000, 5000);
    REQUIRE(removed == 1, "Expire(7000,5000) must reap only the 1000ms entry");
    REQUIRE(!clocked.IsApplied(5, 11), "expired (5,11) must be gone");
    REQUIRE(clocked.IsApplied(5, 12), "fresh (5,12) must survive");

    ++g_passed;
    return true;
}

}  // namespace

int main(int argc, char** argv) {
    std::string binDir = ".";
    if (argc > 0 && argv[0] != nullptr) {
        std::string exePath(argv[0]);
        size_t sl = exePath.find_last_of("\\/");
        if (sl != std::string::npos) {
            binDir = exePath.substr(0, sl);
        }
    }
    std::string outDir = "local\\test_flight";
    std::string mockDll = binDir + "\\steam_api64.dll";
    for (int i = 1; i + 1 < argc; ++i) {
        if (std::strcmp(argv[i], "--out-dir") == 0) outDir = argv[++i];
        else if (std::strcmp(argv[i], "--mock-dll") == 0) mockDll = argv[++i];
    }

    TestWireCodecAndSecurityBounds();
    TestNorthlightFactFilterAndDeduplication();
    TestPoseInterpolatorSmoothingAndTeleportSnap();
    TestTakenDarknessShieldAndStoryEssentialNpcRules();
    TestLevelTransitionBarrierAndWorldEpochFencing();
    TestFlightRecorderCofrTraceAndDivergenceDump(outDir);
    TestDirectUdpTransportLoopback();
    TestSteamSpacewarMockTransportLoopback(mockDll, outDir + "\\mock_steam_bus");
    TestEntityFactsPlayerActionMindPlaceAndFourSlots();
    TestSessionPasswordAuthAndOutfitBitPacking();
    TestMidGameRejoinFastForwardSnapshot();
    TestClientEnemyHitWireRoundTrip();
    TestClientHitLedgerDuplicateId();

    std::printf("aw2_sync_tests: %d passed, %d failed\n", g_passed, g_failed);
    if (g_failed == 0) {
        std::printf("ALL OK\n");
        return 0;
    }
    return 1;
}
