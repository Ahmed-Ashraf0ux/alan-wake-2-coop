#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <atomic>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include <hotreload/abi.h>
#include <hotreload/core_glue.h>
#include <hotreload/reload_state.h>
#include <nlohmann/json.hpp>
#include <safetyhook.hpp>

#include "common/loader_context.h"
#include "common/offsets_2026_2_3_0.hpp"
#include "core/loose_file_hook.hpp"
#include "core/network_session.hpp"
#include "core/northlight_lua.hpp"

#ifndef AW2_CORE_BUILD_TAG
#define AW2_CORE_BUILD_TAG "v1"
#endif

namespace {

const HrLoaderApi* g_api = nullptr;
Aw2LoaderContext* g_ctx = nullptr;

uint64_t g_core_frame_counter = 0;
uint32_t g_core_reload_count = 0;
std::atomic<uint64_t> g_heartbeat_ticks{0};
uint64_t g_restored_loose_served = 0;
bool g_hooks_installed = false;
bool g_nl_hooks_installed = false;
bool g_thread_calls_disabled = false;

void LogCore(const std::string& msg);

// In-process silent-window cursor guard: the game calls ClipCursor() every frame
// to trap the OS cursor inside its (off-monitor, invisible) window. A Python-side
// ClipCursor(None) polling loop can never win that race, so the user's mouse stays
// stuck. Swallow the trap inside the game process instead when AW2_COOP_SILENT_WINDOW=1.
safetyhook::InlineHook g_clipcursor_hook;
safetyhook::InlineHook g_setcursorpos_hook;
std::atomic<bool> g_silent_window{false};

BOOL WINAPI HookClipCursor(const RECT* lpRect) {
    if (g_silent_window.load(std::memory_order_relaxed)) {
        return TRUE; // pretend the clip succeeded; leave the real shared cursor alone
    }
    auto orig = g_clipcursor_hook.original<BOOL(WINAPI*)(const RECT*)>();
    return orig(lpRect);
}

BOOL WINAPI HookSetCursorPos(int X, int Y) {
    if (g_silent_window.load(std::memory_order_relaxed)) {
        return TRUE; // swallow the per-frame warp-to-window-center; QA drives input via bridge
    }
    auto orig = g_setcursorpos_hook.original<BOOL(WINAPI*)(int, int)>();
    return orig(X, Y);
}

void InstallSilentCursorGuard() {
    char v[8] = {};
    bool silent = false; // ONLY enable when QA harness sets AW2_COOP_SILENT_WINDOW=1 (never block real player mouse aim!)
    if (GetEnvironmentVariableA("AW2_COOP_SILENT_WINDOW", v, sizeof(v)) > 0) {
        silent = (v[0] == '1');
    }
    g_silent_window.store(silent, std::memory_order_relaxed);
    if (!silent) return;
    if (g_clipcursor_hook) return; // already installed (e.g. hot-reload)
    HMODULE u32 = GetModuleHandleA("user32.dll");
    if (!u32) return;
    void* clipFn = reinterpret_cast<void*>(GetProcAddress(u32, "ClipCursor"));
    void* posFn = reinterpret_cast<void*>(GetProcAddress(u32, "SetCursorPos"));
    if (clipFn) {
        auto created = safetyhook::InlineHook::create(clipFn, &HookClipCursor);
        if (!created) {
            LogCore("aw2_coop_core: ClipCursor guard install FAILED");
            return;
        }
        g_clipcursor_hook = std::move(*created);
    }
    if (posFn) {
        auto createdPos = safetyhook::InlineHook::create(posFn, &HookSetCursorPos);
        if (!createdPos) {
            LogCore("aw2_coop_core: SetCursorPos guard install FAILED");
            return;
        }
        g_setcursorpos_hook = std::move(*createdPos);
    }
    LogCore("aw2_coop_core: ClipCursor guard installed (silent window, cursor never trapped)");
}

void UninstallSilentCursorGuard() {
    g_silent_window.store(false, std::memory_order_relaxed);
    g_clipcursor_hook.reset();
    g_setcursorpos_hook.reset();
}

hotreload::ManagedThread* g_heartbeat_thread = new hotreload::ManagedThread();

void LogCore(const std::string& msg) {
    if (g_api && g_api->log) g_api->log(msg.c_str());
    if (g_ctx && g_ctx->log_msg) g_ctx->log_msg(msg.c_str());
}

void StartHeartbeatThread() {
    g_heartbeat_thread->start("aw2_core_heartbeat", [](const std::function<bool()>& stopRequested) {
        while (!stopRequested()) {
            g_heartbeat_ticks.fetch_add(1, std::memory_order_relaxed);
            Sleep(20);
        }
    });
}

// ---- hotreload state participant ----
bool SaveCoreState(hotreload::Writer& w) {
    if (g_ctx && g_ctx->mut_skip_state_save) {
        // Mutation twin: pretend to save while discarding counters
        w.u64(0);
        w.u32(0);
        w.u64(0);
        w.u64(0);
        return true;
    }
    w.u64(g_core_frame_counter);
    w.u32(g_core_reload_count);
    w.u64(g_heartbeat_ticks.load(std::memory_order_relaxed));
    w.u64(g_restored_loose_served + aw2::core::GetLooseFileHook().LooseFilesServed());
    return true;
}

bool RestoreCoreState(uint32_t savedVersion, hotreload::Reader& r) {
    if (savedVersion != 1) return false;
    uint64_t fc = r.u64();
    uint32_t rc = r.u32();
    uint64_t hb = r.u64();
    uint64_t ls = r.u64();
    if (!r.ok()) return false;
    g_core_frame_counter = fc;
    g_core_reload_count = rc + 1;
    g_heartbeat_ticks.store(hb, std::memory_order_relaxed);
    g_restored_loose_served = ls;
    return true;
}

void ShutdownCoreParticipant() {
    if (g_ctx && g_ctx->set_core_bridge) {
        g_ctx->set_core_bridge(nullptr);
    }
    g_heartbeat_thread->stopAndJoin();
    UninstallSilentCursorGuard();
    aw2::core::GetNorthlightLua().Uninstall();
    aw2::core::GetLooseFileHook().Uninstall();
    g_nl_hooks_installed = false;
    g_hooks_installed = false;
}

void FreshCoreState() {
    g_core_frame_counter = 0;
    g_core_reload_count = 0;
    g_heartbeat_ticks.store(0, std::memory_order_relaxed);
    g_restored_loose_served = 0;
}

COOP_RELOAD_STATE(aw2_core, "aw2_core", 1, 50, nullptr, SaveCoreState, RestoreCoreState, nullptr, ShutdownCoreParticipant, FreshCoreState);

bool SaveNetState(hotreload::Writer& w) {
    return aw2::core::GetNetworkSession().SaveReloadState(w);
}

bool RestoreNetState(uint32_t savedVersion, hotreload::Reader& r) {
    if (savedVersion != 1) return false;
    return aw2::core::GetNetworkSession().RestoreReloadState(r);
}

void ShutdownNetParticipant() {
    aw2::core::GetNetworkSession().Stop();
}

void FreshNetState() {
    aw2::core::GetNetworkSession().Stop();
}

COOP_RELOAD_STATE(aw2_net_session, "aw2_net_session", 1, 60, nullptr, SaveNetState, RestoreNetState, nullptr, ShutdownNetParticipant, FreshNetState);

std::vector<std::string> SplitArgs(const std::string& line, size_t startPos) {
    std::vector<std::string> args;
    size_t pos = startPos;
    while (pos < line.size()) {
        while (pos < line.size() && line[pos] == ' ') ++pos;
        if (pos >= line.size()) break;
        size_t end = pos;
        while (end < line.size() && line[end] != ' ') ++end;
        args.push_back(line.substr(pos, end - pos));
        pos = end;
    }
    return args;
}

aw2::net::TransportKind ParseTransportKind(const std::string& s) {
    if (s == "udp" || s == "direct" || s == "direct_udp") return aw2::net::TransportKind::DirectUdp;
    if (s == "steam" || s == "spacewar") return aw2::net::TransportKind::SteamSpacewar;
    return aw2::net::TransportKind::None;
}

// ---- RPC bridge callbacks ----
int CopyOutStr(const std::string& s, char* out, uint32_t cap, char* err, uint32_t errCap) {
    if (s.size() + 1 > cap) {
        std::snprintf(err, errCap, "output buffer too small (%zu > %u)", s.size() + 1, cap);
        return 0;
    }
    std::memcpy(out, s.data(), s.size());
    out[s.size()] = '\0';
    return 1;
}

int BridgeExec(const char* cmd, const char* /*ref*/, int* out_ok, char* out_buf, uint32_t out_cap, char* err_buf, uint32_t err_cap) {
    const std::string line = cmd ? cmd : "";
    const uint32_t execTid = static_cast<uint32_t>(GetCurrentThreadId());
    const uint32_t mainTid = g_ctx ? g_ctx->main_thread_id : 0;
    const uint32_t reportedTid = (g_ctx && g_ctx->mut_wrong_thread_id) ? (execTid + 1) : execTid;
    auto& lf = aw2::core::GetLooseFileHook();

    if (line.rfind("diag.echo", 0) == 0) {
        std::string arg = line.size() > 10 ? line.substr(10) : "";
        nlohmann::json j = {
            {"cmd", "diag.echo"},
            {"echo", arg},
            {"build_tag", AW2_CORE_BUILD_TAG},
            {"exec_thread_id", reportedTid},
            {"main_thread_id", mainTid},
            {"on_main_thread", reportedTid == mainTid && mainTid != 0},
        };
        *out_ok = 1;
        return CopyOutStr(j.dump(), out_buf, out_cap, err_buf, err_cap);
    }

    if (line == "diag.hooks" || line == "diag.loose_probe") {
        nlohmann::json j = {
            {"cmd", line},
            {"build_tag", AW2_CORE_BUILD_TAG},
            {"hooks_active", lf.IsInstalled() && lf.ActiveHookCount() > 0},
            {"active_hook_count", lf.ActiveHookCount()},
            {"pack2_checks", lf.Pack2Checks()},
            {"loose_files_served", g_restored_loose_served + lf.LooseFilesServed()},
            {"exec_thread_id", reportedTid},
            {"main_thread_id", mainTid},
            {"on_main_thread", reportedTid == mainTid && mainTid != 0},
            {"frame_counter", g_core_frame_counter},
            {"reload_count", g_core_reload_count},
        };
        *out_ok = 1;
        return CopyOutStr(j.dump(), out_buf, out_cap, err_buf, err_cap);
    }

    if (line == "diag.reload_state") {
        *out_ok = 1;
        return CopyOutStr(hotreload::StatusJson(), out_buf, out_cap, err_buf, err_cap);
    }

    auto& nl = aw2::core::GetNorthlightLua();

    if (line == "lua.status") {
        *out_ok = 1;
        return CopyOutStr(nl.StatusJson(), out_buf, out_cap, err_buf, err_cap);
    }

    if (line == "nl.probe") {
        *out_ok = 1;
        return CopyOutStr(nl.ProbeBindingsJson(), out_buf, out_cap, err_buf, err_cap);
    }

    if (line == "nl.facts_recent" || line.rfind("nl.facts_recent ", 0) == 0) {
        size_t limit = 32;
        if (line.size() > 16) {
            limit = static_cast<size_t>(std::strtoull(line.c_str() + 16, nullptr, 10));
            if (limit == 0) limit = 32;
        }
        *out_ok = 1;
        return CopyOutStr(nl.RecentFactsJson(limit), out_buf, out_cap, err_buf, err_cap);
    }

    if (line.rfind("lua.eval ", 0) == 0 || line.rfind("lua.exec ", 0) == 0) {
        const std::string code = line.substr(9);
        const std::string cmdName = line.substr(0, 8);
        std::string outJson;
        std::string outErr;
        const bool ok = nl.EvalLuau(code, outJson, outErr);
        nlohmann::json j = {
            {"cmd", cmdName},
            {"ok", ok},
            {"build_tag", AW2_CORE_BUILD_TAG},
            {"exec_thread_id", reportedTid},
            {"main_thread_id", mainTid},
            {"on_main_thread", reportedTid == mainTid && mainTid != 0},
            {"lua_state", nullptr},
        };
        const uintptr_t lAddr = nl.ActiveLuaState();
        if (lAddr != 0) {
            char pbuf[32];
            std::snprintf(pbuf, sizeof(pbuf), "0x%llx", static_cast<unsigned long long>(lAddr));
            j["lua_state"] = pbuf;
        }
        if (ok) {
            j["result"] = nlohmann::json::parse(outJson, nullptr, false);
            *out_ok = 1;
        } else {
            j["error"] = outErr;
            *out_ok = 0;
        }
        return CopyOutStr(j.dump(), out_buf, out_cap, err_buf, err_cap);
    }

    if (line.rfind("game.start_world ", 0) == 0) {
        std::vector<std::string> args;
        size_t pos = 17;
        while (pos < line.size()) {
            while (pos < line.size() && line[pos] == ' ') ++pos;
            if (pos >= line.size()) break;
            size_t end = pos;
            while (end < line.size() && line[end] != ' ') ++end;
            args.push_back(line.substr(pos, end - pos));
            pos = end;
        }
        const std::string world = args.size() >= 1 ? args[0] : "";
        const std::string episode = args.size() >= 2 ? args[1] : "";
        const std::string jumpPoint = args.size() >= 3 ? args[2] : "";
        bool debugFlow = true;
        if (args.size() >= 4) {
            debugFlow = (args[3] == "1" || args[3] == "true");
        }
        std::string method;
        std::string err;
        const bool ok = nl.RequestStartWorld(world, episode, jumpPoint, debugFlow, method, err);
        nlohmann::json j = {
            {"cmd", "game.start_world"},
            {"ok", ok},
            {"method", method},
            {"world", world},
            {"episode", episode},
            {"jump_point", jumpPoint},
            {"debug_flow", debugFlow},
            {"error", err},
        };
        *out_ok = ok ? 1 : 0;
        return CopyOutStr(j.dump(), out_buf, out_cap, err_buf, err_cap);
    }

    if (line == "game.dismiss_loading") {
        const bool ok = nl.DismissLoadingContinuePrompt();
        nlohmann::json j = {
            {"cmd", "game.dismiss_loading"},
            {"ok", ok},
            {"is_loading_level", nl.IsLoadingLevel()},
        };
        *out_ok = ok ? 1 : 0;
        return CopyOutStr(j.dump(), out_buf, out_cap, err_buf, err_cap);
    }

    if (line.rfind("game.force_show ", 0) == 0) {
        const std::string arg = line.substr(16);
        const char* p = std::strstr(arg.c_str(), "0x");
        const uint64_t guid = std::strtoull(p ? p : arg.c_str(), nullptr, 16);
        uint32_t cleared = 0;
        uint32_t rootBefore = 0;
        const bool ok = nl.ForceShowCharacter(guid, &cleared, &rootBefore);
        nlohmann::json j = {
            {"cmd", "game.force_show"},
            {"ok", ok},
            {"guid", arg},
            {"cleared_nodes", cleared},
            {"root_flags_before", rootBefore},
        };
        *out_ok = ok ? 1 : 0;
        return CopyOutStr(j.dump(), out_buf, out_cap, err_buf, err_cap);
    }

    auto& netSess = aw2::core::GetNetworkSession();

    if (line == "net.status" || line == "sync.status") {
        *out_ok = 1;
        return CopyOutStr(netSess.StatusJson(), out_buf, out_cap, err_buf, err_cap);
    }

    if (line.rfind("net.host", 0) == 0) {
        const auto args = SplitArgs(line, 8);
        const std::string kindStr = args.size() >= 1 ? args[0] : "udp";
        const uint16_t port = args.size() >= 2 ? static_cast<uint16_t>(std::strtoul(args[1].c_str(), nullptr, 10)) : 0;
        const auto kind = ParseTransportKind(kindStr);
        std::string connectInfo;
        std::string err;
        const bool ok = netSess.StartHost(kind, port, connectInfo, err);
        nlohmann::json j = {
            {"cmd", "net.host"},
            {"ok", ok},
            {"transport", kindStr},
            {"connect_info", connectInfo},
            {"error", err},
        };
        *out_ok = ok ? 1 : 0;
        return CopyOutStr(j.dump(), out_buf, out_cap, err_buf, err_cap);
    }

    if (line.rfind("net.join ", 0) == 0) {
        const auto args = SplitArgs(line, 9);
        const std::string kindStr = args.size() >= 1 ? args[0] : "udp";
        const std::string target = args.size() >= 2 ? args[1] : "";
        const auto kind = ParseTransportKind(kindStr);
        std::string err;
        const bool ok = netSess.StartClient(kind, target, err);
        nlohmann::json j = {
            {"cmd", "net.join"},
            {"ok", ok},
            {"transport", kindStr},
            {"target", target},
            {"error", err},
        };
        *out_ok = ok ? 1 : 0;
        return CopyOutStr(j.dump(), out_buf, out_cap, err_buf, err_cap);
    }

    if (line == "net.disconnect") {
        netSess.Stop();
        nlohmann::json j = {
            {"cmd", "net.disconnect"},
            {"ok", true},
        };
        *out_ok = 1;
        return CopyOutStr(j.dump(), out_buf, out_cap, err_buf, err_cap);
    }

    if (line.rfind("sync.set_fact ", 0) == 0) {
        const auto args = SplitArgs(line, 14);
        const std::string name = args.size() >= 1 ? args[0] : "";
        const std::string typeStr = args.size() >= 2 ? args[1] : "int";
        const std::string valStr = args.size() >= 3 ? args[2] : "0";
        aw2::sync::FactValue fv{};
        if (typeStr == "bool") {
            fv.kind = aw2::sync::FactKind::Bool;
            fv.int_val = (valStr == "1" || valStr == "true") ? 1 : 0;
        } else if (typeStr == "float") {
            fv.kind = aw2::sync::FactKind::Float;
            fv.float_val = std::strtod(valStr.c_str(), nullptr);
        } else if (typeStr == "str" || typeStr == "string") {
            fv.kind = aw2::sync::FactKind::String;
            fv.str_val = valStr;
        } else {
            fv.kind = aw2::sync::FactKind::Int;
            fv.int_val = std::strtoll(valStr.c_str(), nullptr, 10);
        }
        std::string reason;
        const bool committed = netSess.SetGlobalFact(name, fv, reason);
        nlohmann::json j = {
            {"cmd", "sync.set_fact"},
            {"ok", true},
            {"committed", committed},
            {"reason", reason},
            {"fact_name", name},
            {"value", fv.ToReadableString()},
        };
        *out_ok = 1;
        return CopyOutStr(j.dump(), out_buf, out_cap, err_buf, err_cap);
    }

    if (line.rfind("sync.advance_quest ", 0) == 0) {
        const auto args = SplitArgs(line, 19);
        const uint32_t qid = args.size() >= 1 ? static_cast<uint32_t>(std::strtoul(args[0].c_str(), nullptr, 10)) : 1;
        const int32_t stage = args.size() >= 2 ? static_cast<int32_t>(std::strtol(args[1].c_str(), nullptr, 10)) : 10;
        netSess.AdvanceQuest(qid, stage);
        nlohmann::json j = {
            {"cmd", "sync.advance_quest"},
            {"ok", true},
            {"quest_id", qid},
            {"stage", stage},
        };
        *out_ok = 1;
        return CopyOutStr(j.dump(), out_buf, out_cap, err_buf, err_cap);
    }

    if (line.rfind("sync.pose ", 0) == 0) {
        const auto args = SplitArgs(line, 10);
        aw2::sync::PuppetPose pose{};
        if (args.size() >= 1) pose.x = std::strtof(args[0].c_str(), nullptr);
        if (args.size() >= 2) pose.y = std::strtof(args[1].c_str(), nullptr);
        if (args.size() >= 3) pose.z = std::strtof(args[2].c_str(), nullptr);
        if (args.size() >= 4) pose.archetype_id = static_cast<uint16_t>(std::strtoul(args[3].c_str(), nullptr, 10));
        if (args.size() >= 5) pose.weapon_id = static_cast<uint16_t>(std::strtoul(args[4].c_str(), nullptr, 10));
        if (args.size() >= 6) pose.flashlight_boost = (args[5] == "1" || args[5] == "true");
        netSess.PublishPose(pose);
        nlohmann::json j = {
            {"cmd", "sync.pose"},
            {"ok", true},
            {"x", pose.x},
            {"y", pose.y},
            {"z", pose.z},
        };
        *out_ok = 1;
        return CopyOutStr(j.dump(), out_buf, out_cap, err_buf, err_cap);
    }

    if (line.rfind("sync.sample_pose ", 0) == 0) {
        const auto args = SplitArgs(line, 17);
        const uint8_t slot = args.size() >= 1 ? static_cast<uint8_t>(std::strtoul(args[0].c_str(), nullptr, 10)) : 0;
        aw2::sync::PuppetPose pose{};
        const bool ok = netSess.SampleRemotePose(slot, pose);
        nlohmann::json j = {
            {"cmd", "sync.sample_pose"},
            {"ok", ok},
            {"slot", slot},
            {"pose_seq", pose.pose_seq},
            {"x", pose.x},
            {"y", pose.y},
            {"z", pose.z},
            {"archetype_id", pose.archetype_id},
            {"weapon_id", pose.weapon_id},
            {"flashlight_boost", pose.flashlight_boost},
        };
        *out_ok = 1;
        return CopyOutStr(j.dump(), out_buf, out_cap, err_buf, err_cap);
    }

    if (line.rfind("sync.transition ", 0) == 0) {
        const auto args = SplitArgs(line, 16);
        const std::string w = args.size() >= 1 ? args[0] : "gameworld";
        const std::string ep = args.size() >= 2 ? args[1] : "cauldronlake";
        const std::string jp = args.size() >= 3 ? args[2] : "";
        netSess.BeginLevelTransition(w, ep, jp);
        nlohmann::json j = {
            {"cmd", "sync.transition"},
            {"ok", true},
            {"world", w},
            {"episode", ep},
            {"jump_point", jp},
        };
        *out_ok = 1;
        return CopyOutStr(j.dump(), out_buf, out_cap, err_buf, err_cap);
    }

    if (line == "sync.level_ready") {
        netSess.NotifyLevelReady();
        nlohmann::json j = {
            {"cmd", "sync.level_ready"},
            {"ok", true},
        };
        *out_ok = 1;
        return CopyOutStr(j.dump(), out_buf, out_cap, err_buf, err_cap);
    }

    if (line == "sync.dump_flight" || line.rfind("sync.dump_flight ", 0) == 0) {
        const std::string explicitPath = line.size() > 17 ? line.substr(17) : "";
        const std::string dumpedPath = netSess.DumpFlightRecord(explicitPath);
        nlohmann::json j = {
            {"cmd", "sync.dump_flight"},
            {"ok", !dumpedPath.empty()},
            {"path", dumpedPath},
        };
        *out_ok = dumpedPath.empty() ? 0 : 1;
        return CopyOutStr(j.dump(), out_buf, out_cap, err_buf, err_cap);
    }

    // ---- Phase 5B Stage 1-2: Remote Player Puppet MVP ----
    if (line == "puppet.status") {
        *out_ok = 1;
        return CopyOutStr(netSess.PuppetStatusJson(), out_buf, out_cap, err_buf, err_cap);
    }

    // Task 14: one-shot C++ engine clean-exit for the Mind Place void.
    if (line == "mindplace.clean_exit") {
        *out_ok = 1;
        return CopyOutStr(netSess.RequestMindPlaceCleanExit(), out_buf, out_cap, err_buf, err_cap);
    }

    // Task 14: read-only global-table probe of every live Luau VM.
    if (line == "mindplace.probe_globals") {
        *out_ok = 1;
        return CopyOutStr(netSess.RequestMindPlaceProbeGlobals(), out_buf, out_cap, err_buf, err_cap);
    }

    // Task 14: report-only controller surface scan (never calls engine fns).
    if (line == "mindplace.scan_controllers") {
        *out_ok = 1;
        return CopyOutStr(netSess.RequestMindPlaceScan(), out_buf, out_cap, err_buf, err_cap);
    }

    // Item 35: reload the character-space streaming unit the engine itself
    // preloaded/unloaded, using the handle captured by the streaming hooks.
    if (line == "mindplace.rearm") {
        std::string detail;
        const bool ok = nl.RearmMindPlace(detail);
        nlohmann::json j = {{"cmd", "mindplace.rearm"}, {"ok", ok}};
        const nlohmann::json parsed = nlohmann::json::parse(detail, nullptr, false);
        j["detail"] = parsed.is_discarded() ? nlohmann::json(detail) : parsed;
        *out_ok = ok ? 1 : 0;
        return CopyOutStr(j.dump(), out_buf, out_cap, err_buf, err_cap);
    }

    if (line.rfind("puppet.teleport_local ", 0) == 0) {
        const auto args = SplitArgs(line, 22);
        const float x = args.size() >= 1 ? std::strtof(args[0].c_str(), nullptr) : 0.0f;
        const float y = args.size() >= 2 ? std::strtof(args[1].c_str(), nullptr) : 0.0f;
        const float z = args.size() >= 3 ? std::strtof(args[2].c_str(), nullptr) : 0.0f;
        std::string err;
        const bool ok = netSess.TeleportLocalPlayer(x, y, z, err);
        nlohmann::json j = {
            {"cmd", "puppet.teleport_local"},
            {"ok", ok},
            {"x", x},
            {"y", y},
            {"z", z},
            {"error", err},
        };
        *out_ok = ok ? 1 : 0;
        return CopyOutStr(j.dump(), out_buf, out_cap, err_buf, err_cap);
    }

    if (line.rfind("puppet.set_mutation ", 0) == 0) {
        const auto args = SplitArgs(line, 20);
        const bool en = args.size() >= 1 && (args[0] == "1" || args[0] == "true");
        netSess.SetPuppetMutation(en);
        nlohmann::json j = {
            {"cmd", "puppet.set_mutation"},
            {"ok", true},
            {"mut_skip_puppet_transform", en},
        };
        *out_ok = 1;
        return CopyOutStr(j.dump(), out_buf, out_cap, err_buf, err_cap);
    }

    // ---- Phase 5B Stage 3: Host-Authoritative Combat & Enemy/AI Authority ----
    if (line == "combat.status") {
        *out_ok = 1;
        return CopyOutStr(netSess.CombatStatusJson(), out_buf, out_cap, err_buf, err_cap);
    }

    if (line.rfind("combat.spawn_enemy ", 0) == 0) {
        const auto args = SplitArgs(line, 19);
        const float dx = args.size() >= 1 ? std::strtof(args[0].c_str(), nullptr) : 2.0f;
        const float dz = args.size() >= 2 ? std::strtof(args[1].c_str(), nullptr) : 2.0f;
        const int32_t hp = args.size() >= 3 ? static_cast<int32_t>(std::strtol(args[2].c_str(), nullptr, 10)) : 500;
        const int32_t shield = args.size() >= 4 ? static_cast<int32_t>(std::strtol(args[3].c_str(), nullptr, 10)) : 60;
        const bool essential = args.size() >= 5 && (args[4] == "1" || args[4] == "true");
        std::string err;
        const uint32_t netId = netSess.SpawnCombatEnemy(dx, dz, hp, shield, essential, err);
        nlohmann::json j = {
            {"cmd", "combat.spawn_enemy"},
            {"ok", netId != 0},
            {"net_id", netId},
            {"hp", hp},
            {"darkness_shield", shield},
            {"essential_story_npc", essential},
            {"error", err},
        };
        *out_ok = (netId != 0) ? 1 : 0;
        return CopyOutStr(j.dump(), out_buf, out_cap, err_buf, err_cap);
    }

    if (line.rfind("combat.flashlight_burn ", 0) == 0) {
        const auto args = SplitArgs(line, 23);
        const uint32_t netId = args.size() >= 1 ? static_cast<uint32_t>(std::strtoul(args[0].c_str(), nullptr, 10)) : 0;
        const int32_t burn = args.size() >= 2 ? static_cast<int32_t>(std::strtol(args[1].c_str(), nullptr, 10)) : 60;
        const bool ok = netSess.CombatFlashlightBurn(netId, burn);
        nlohmann::json j = {
            {"cmd", "combat.flashlight_burn"},
            {"ok", ok},
            {"net_id", netId},
            {"burn", burn},
        };
        *out_ok = ok ? 1 : 0;
        return CopyOutStr(j.dump(), out_buf, out_cap, err_buf, err_cap);
    }

    if (line.rfind("combat.weapon_hit ", 0) == 0) {
        const auto args = SplitArgs(line, 18);
        const uint32_t netId = args.size() >= 1 ? static_cast<uint32_t>(std::strtoul(args[0].c_str(), nullptr, 10)) : 0;
        const int32_t dmg = args.size() >= 2 ? static_cast<int32_t>(std::strtol(args[1].c_str(), nullptr, 10)) : 100;
        const bool ok = netSess.CombatWeaponHit(netId, dmg);
        nlohmann::json j = {
            {"cmd", "combat.weapon_hit"},
            {"ok", ok},
            {"net_id", netId},
            {"damage", dmg},
        };
        *out_ok = ok ? 1 : 0;
        return CopyOutStr(j.dump(), out_buf, out_cap, err_buf, err_cap);
    }

    if (line.rfind("combat.story_kill ", 0) == 0) {
        const auto args = SplitArgs(line, 18);
        const uint32_t netId = args.size() >= 1 ? static_cast<uint32_t>(std::strtoul(args[0].c_str(), nullptr, 10)) : 0;
        const bool ok = netSess.CombatStoryKill(netId);
        nlohmann::json j = {
            {"cmd", "combat.story_kill"},
            {"ok", ok},
            {"net_id", netId},
        };
        *out_ok = ok ? 1 : 0;
        return CopyOutStr(j.dump(), out_buf, out_cap, err_buf, err_cap);
    }

    if (line.rfind("combat.set_mutation ", 0) == 0) {
        const auto args = SplitArgs(line, 20);
        const bool en = args.size() >= 1 && (args[0] == "1" || args[0] == "true");
        netSess.SetCombatMutation(en);
        nlohmann::json j = {
            {"cmd", "combat.set_mutation"},
            {"ok", true},
            {"mut_skip_combat_apply", en},
        };
        *out_ok = 1;
        return CopyOutStr(j.dump(), out_buf, out_cap, err_buf, err_cap);
    }

    // ---- Phase 5B Stage 4: Effect-Capture Story & GlobalFact Sync ----
    if (line == "story.status") {
        *out_ok = 1;
        return CopyOutStr(netSess.StoryStatusJson(), out_buf, out_cap, err_buf, err_cap);
    }

    if (line.rfind("story.set_mutation ", 0) == 0) {
        const auto args = SplitArgs(line, 19);
        const bool en = args.size() >= 1 && (args[0] == "1" || args[0] == "true");
        netSess.SetStoryMutation(en);
        nlohmann::json j = {
            {"cmd", "story.set_mutation"},
            {"ok", true},
            {"mut_skip_fact_capture", en},
        };
        *out_ok = 1;
        return CopyOutStr(j.dump(), out_buf, out_cap, err_buf, err_cap);
    }

    if (line.rfind("story.set_entity_fact ", 0) == 0) {
        const auto args = SplitArgs(line, 22);
        const uint64_t guid = args.size() >= 1 ? std::strtoull(args[0].c_str(), nullptr, 16) : 0;
        const std::string keyName = args.size() >= 2 ? args[1] : "";
        const std::string typeStr = args.size() >= 3 ? args[2] : "bool";
        const std::string valStr = args.size() >= 4 ? args[3] : "true";
        uint8_t vkind = 1;
        uint8_t bval = 0;
        double dval = 0.0;
        std::string sval;
        if (typeStr == "bool") {
            vkind = 1;
            bval = (valStr == "1" || valStr == "true") ? 1u : 0u;
        } else if (typeStr == "int" || typeStr == "float" || typeStr == "double" || typeStr == "number") {
            vkind = 2;
            dval = std::strtod(valStr.c_str(), nullptr);
        } else {
            vkind = 3;
            sval = valStr;
        }
        std::string err;
        const bool ok = netSess.SetEntityFactDirect(guid, keyName, vkind, bval, dval, sval, err);
        nlohmann::json j = {
            {"cmd", "story.set_entity_fact"},
            {"ok", ok},
            {"guid", args.size() >= 1 ? args[0] : ""},
            {"key", keyName},
            {"error", err},
        };
        *out_ok = ok ? 1 : 0;
        return CopyOutStr(j.dump(), out_buf, out_cap, err_buf, err_cap);
    }

    if (line == "coop.harvest_facts") {
        *out_ok = 1;
        return CopyOutStr(netSess.HarvestWorldFactsJson(), out_buf, out_cap, err_buf, err_cap);
    }

    // ---- Phase 5B Stage 5: Level Transitions, Load Barriers & Canonical Host Saves ----
    if (line == "coop.status") {
        *out_ok = 1;
        return CopyOutStr(netSess.CoopStatusJson(), out_buf, out_cap, err_buf, err_cap);
    }

    if (line == "coop.save") {
        std::string savePath, err;
        const bool ok = netSess.CoopSaveHost(savePath, err);
        nlohmann::json j = {
            {"cmd", "coop.save"},
            {"ok", ok},
            {"path", savePath},
            {"error", err},
        };
        *out_ok = ok ? 1 : 0;
        return CopyOutStr(j.dump(), out_buf, out_cap, err_buf, err_cap);
    }

    if (line == "coop.load") {
        std::string err;
        const bool ok = netSess.CoopLoadHost(err);
        nlohmann::json j = {
            {"cmd", "coop.load"},
            {"ok", ok},
            {"error", err},
        };
        *out_ok = ok ? 1 : 0;
        return CopyOutStr(j.dump(), out_buf, out_cap, err_buf, err_cap);
    }

    if (line.rfind("coop.set_mutation ", 0) == 0) {
        const auto args = SplitArgs(line, 18);
        const bool en = args.size() >= 1 && (args[0] == "1" || args[0] == "true");
        netSess.SetBarrierMutation(en);
        nlohmann::json j = {
            {"cmd", "coop.set_mutation"},
            {"ok", true},
            {"mut_skip_barrier_ready", en},
        };
        *out_ok = 1;
        return CopyOutStr(j.dump(), out_buf, out_cap, err_buf, err_cap);
    }

    if (line.rfind("coop.hotkey_bg ", 0) == 0) {
        const auto args = SplitArgs(line, 15);
        const bool en = args.size() >= 1 && (args[0] == "1" || args[0] == "true");
        netSess.SetAllowBackgroundHotkeys(en);
        nlohmann::json j = {
            {"cmd", "coop.hotkey_bg"},
            {"ok", true},
            {"allow_bg_hotkeys", en},
        };
        *out_ok = 1;
        return CopyOutStr(j.dump(), out_buf, out_cap, err_buf, err_cap);
    }

    if (line.rfind("coop.hotkey ", 0) == 0) {
        const auto args = SplitArgs(line, 12);
        const std::string key = args.size() >= 1 ? args[0] : "";
        int vk = 0;
        if (key == "f6" || key == "F6") vk = VK_F6;
        else if (key == "f7" || key == "F7") vk = VK_F7;
        else if (key == "f8" || key == "F8") vk = VK_F8;
        else if (key == "f9" || key == "F9") vk = VK_F9;
        else if (key == "f10" || key == "F10") vk = VK_F10;
        const bool ok = (vk != 0) && netSess.TriggerHotkey(vk);
        nlohmann::json j = {
            {"cmd", "coop.hotkey"},
            {"ok", ok},
            {"key", key},
        };
        *out_ok = ok ? 1 : 0;
        return CopyOutStr(j.dump(), out_buf, out_cap, err_buf, err_cap);
    }

    if (line.rfind("puppet.inspect_move ", 0) == 0) {
        const auto args = SplitArgs(line, 20);
        uint64_t guid = 0;
        if (!args.empty()) {
            const std::string& s = (args[0] == "userdata:" && args.size() > 1) ? args[1] : args[0];
            size_t pos = s.rfind("0x");
            if (pos != std::string::npos) {
                guid = std::strtoull(s.c_str() + pos + 2, nullptr, 16);
            } else {
                guid = std::strtoull(s.c_str(), nullptr, 16);
            }
        }
        aw2::core::NorthlightLua::MovementComponentsSnapshot snap{};
        const bool ok = nl.InspectMovementComponents(guid, snap);
        nlohmann::json compIdsArr = nlohmann::json::array();
        for (uint32_t i = 0; i < snap.comp_count && i < 256u; ++i) {
            compIdsArr.push_back(snap.comp_ids[i]);
        }
        nlohmann::json j = {
            {"cmd", "puppet.inspect_move"},
            {"ok", ok},
            {"guid", guid},
            {"valid", snap.valid},
            {"arch_id", snap.arch_id},
            {"row", snap.row},
            {"pos", {snap.pos[0], snap.pos[1], snap.pos[2]}},
            {"has_player_input", snap.has_player_input},
            {"has_wanted_movement", snap.has_wanted_movement},
            {"has_target_selector", snap.has_target_selector},
            {"has_sprint_state", snap.has_sprint_state},
            {"has_ability_crouch", snap.has_ability_crouch},
            {"has_char_ctrl", snap.has_char_ctrl},
            {"has_ctrl_params", snap.has_ctrl_params},
            {"has_movement_model", snap.has_movement_model},
            {"has_player_move_sys", snap.has_player_move_sys},
            {"has_movement_block", snap.has_movement_block},
            {"has_loco_outputs", snap.has_loco_outputs},
            {"has_timeline_ctrl", snap.has_timeline_ctrl},
            {"has_teleported", snap.has_teleported},
            {"has_player_mode", snap.has_player_mode},
            {"has_health", snap.has_health},
            {"has_player_status", snap.has_player_status},
            {"has_move_modifiers", snap.has_move_modifiers},
            {"has_move_request", snap.has_move_request},
            {"pi_dir", {snap.pi_dir[0], snap.pi_dir[1], snap.pi_dir[2]}},
            {"pi_mag", snap.pi_mag},
            {"pi_aim", snap.pi_aim},
            {"wm_vel", {snap.wm_vel[0], snap.wm_vel[1], snap.wm_vel[2]}},
            {"wm_face", {snap.wm_face[0], snap.wm_face[1], snap.wm_face[2]}},
            {"wm_strafe", snap.wm_strafe},
            {"wm_ext_override", snap.wm_ext_override},
            {"ts_face", {snap.ts_face[0], snap.ts_face[1], snap.ts_face[2]}},
            {"sprint", snap.sprint},
            {"crouch", snap.crouch},
            {"mm_mode", snap.mm_mode},
            {"mm_max_speed", snap.mm_max_speed},
            {"pms_cooldown", snap.pms_cooldown},
            {"mb_blocked", snap.mb_blocked},
            {"mb_speed_mult", snap.mb_speed_mult},
            {"loco_supported", snap.loco_supported},
            {"timeline_active", snap.timeline_active},
            {"teleported", snap.teleported},
            {"player_mode", snap.player_mode},
            {"health_hp", snap.health_hp},
            {"player_status_state", snap.player_status_state},
            {"comp_ids", compIdsArr},
        };
        *out_ok = ok ? 1 : 0;
        return CopyOutStr(j.dump(), out_buf, out_cap, err_buf, err_cap);
    }

    if (line.rfind("puppet.force_show ", 0) == 0) {
        const auto args = SplitArgs(line, 18);
        uint64_t guid = 0;
        if (!args.empty()) {
            const std::string& s = (args[0] == "userdata:" && args.size() > 1) ? args[1] : args[0];
            size_t pos = s.rfind("0x");
            guid = (pos != std::string::npos) ? std::strtoull(s.c_str() + pos + 2, nullptr, 16)
                                              : std::strtoull(s.c_str(), nullptr, 16);
        }
        uint32_t cleared = 0, rootBefore = 0;
        const bool ok = nl.ForceShowCharacter(guid, &cleared, &rootBefore);
        nlohmann::json j = {{"cmd", "puppet.force_show"}, {"ok", ok}, {"guid", guid}, {"cleared", cleared}, {"root_before", rootBefore}};
        *out_ok = ok ? 1 : 0;
        return CopyOutStr(j.dump(), out_buf, out_cap, err_buf, err_cap);
    }

    if (line.rfind("puppet.drive_move ", 0) == 0) {
        const auto args = SplitArgs(line, 18);
        size_t off = 0;
        uint64_t guid = 0;
        if (!args.empty()) {
            if (args[0] == "userdata:" && args.size() > 1) off = 1;
            const std::string& s = args[off];
            size_t pos = s.rfind("0x");
            guid = (pos != std::string::npos) ? std::strtoull(s.c_str() + pos + 2, nullptr, 16)
                                              : std::strtoull(s.c_str(), nullptr, 16);
        }
        const float dx = args.size() > off + 1 ? std::strtof(args[off + 1].c_str(), nullptr) : 0.0f;
        const float dz = args.size() > off + 2 ? std::strtof(args[off + 2].c_str(), nullptr) : 0.0f;
        const float mag = args.size() > off + 3 ? std::strtof(args[off + 3].c_str(), nullptr) : 0.0f;
        const float fx = args.size() > off + 4 ? std::strtof(args[off + 4].c_str(), nullptr) : dx;
        const float fz = args.size() > off + 5 ? std::strtof(args[off + 5].c_str(), nullptr) : dz;
        const bool spr = args.size() > off + 6 && (args[off + 6] == "1" || args[off + 6] == "true");
        const bool aim = args.size() > off + 7 && (args[off + 7] == "1" || args[off + 7] == "true");
        const bool cr = args.size() > off + 8 && (args[off + 8] == "1" || args[off + 8] == "true");
        const bool strf = args.size() > off + 9 && (args[off + 9] == "1" || args[off + 9] == "true");
        const bool fw = args.size() > off + 10 && (args[off + 10] == "1" || args[off + 10] == "true");
        const bool ok = nl.DrivePuppetMovement(guid, dx, dz, mag, fx, fz, spr, aim, cr, strf, fw);
        nlohmann::json j = {{"cmd", "puppet.drive_move"}, {"ok", ok}, {"guid", guid}};
        *out_ok = ok ? 1 : 0;
        return CopyOutStr(j.dump(), out_buf, out_cap, err_buf, err_cap);
    }

    if (line == "net.rejoin") {
        std::string err;
        const bool ok = netSess.RejoinSession(err);
        nlohmann::json j = {{"cmd", "net.rejoin"}, {"ok", ok}, {"error", err}};
        *out_ok = ok ? 1 : 0;
        return CopyOutStr(j.dump(), out_buf, out_cap, err_buf, err_cap);
    }

    if (line.rfind("coop.config ", 0) == 0) {
        const auto args = SplitArgs(line, 12);
        std::string partnerModel;
        int sagaOutfit = -2;
        int alanOutfit = -2;
        for (const auto& a : args) {
            const size_t eq = a.find('=');
            if (eq == std::string::npos) continue;
            const std::string k = a.substr(0, eq);
            const std::string v = a.substr(eq + 1);
            if (k == "password") netSess.SetSessionPassword(v);
            else if (k == "auto_reconnect") netSess.SetAutoReconnect(v != "0" && v != "false");
            else if (k == "partner_model") partnerModel = v;
            else if (k == "saga_outfit") sagaOutfit = std::atoi(v.c_str());
            else if (k == "alan_outfit") alanOutfit = std::atoi(v.c_str());
        }
        if (!partnerModel.empty() || sagaOutfit >= -1 || alanOutfit >= -1) {
            netSess.SetCosmeticConfig(partnerModel, sagaOutfit, alanOutfit);
        }
        nlohmann::json j = {{"cmd", "coop.config"}, {"ok", true}};
        *out_ok = 1;
        return CopyOutStr(j.dump(), out_buf, out_cap, err_buf, err_cap);
    }

    std::snprintf(err_buf, err_cap, "unknown core diag command: %s", line.c_str());
    return 0;
}

int BridgeEval(const char* expr, const char* /*ref*/, char* out_json_buf, uint32_t out_cap, char* err_buf, uint32_t err_cap) {
    const std::string e = expr ? expr : "";
    auto& lf = aw2::core::GetLooseFileHook();
    nlohmann::json val;
    if (e == "frame_count") val = g_core_frame_counter;
    else if (e == "reload_count") val = g_core_reload_count;
    else if (e == "hooks_active") val = (lf.IsInstalled() && lf.ActiveHookCount() > 0);
    else if (e == "loose_files_loaded") val = (g_restored_loose_served + lf.LooseFilesServed());
    else if (e == "pack2_checks") val = lf.Pack2Checks();
    else if (e == "heartbeat_ticks") val = g_heartbeat_ticks.load(std::memory_order_relaxed);
    else if (e == "build_tag") val = AW2_CORE_BUILD_TAG;
    else {
        std::string outJson;
        std::string outErr;
        if (!aw2::core::GetNorthlightLua().EvalLuau(e, outJson, outErr)) {
            std::snprintf(err_buf, err_cap, "%s", outErr.c_str());
            return 0;
        }
        return CopyOutStr(outJson, out_json_buf, out_cap, err_buf, err_cap);
    }
    return CopyOutStr(val.dump(), out_json_buf, out_cap, err_buf, err_cap);
}

int BridgeState(const char* /*sections_csv*/, char* out_json_buf, uint32_t out_cap, char* err_buf, uint32_t err_cap) {
    auto& lf = aw2::core::GetLooseFileHook();
    auto& nl = aw2::core::GetNorthlightLua();
    auto& netSess = aw2::core::GetNetworkSession();
    nlohmann::json luaSummary = nlohmann::json::parse(nl.CompactStateSummaryJson(), nullptr, false);
    nlohmann::json netSummary = nlohmann::json::parse(netSess.CompactSummaryJson(), nullptr, false);
    nlohmann::json j = {
        {"build_tag", AW2_CORE_BUILD_TAG},
        {"generation", g_api ? g_api->generation : 0u},
        {"is_reload", g_api ? (g_api->is_reload != 0) : false},
        {"frame_counter", g_core_frame_counter},
        {"reload_count", g_core_reload_count},
        {"heartbeat_ticks", g_heartbeat_ticks.load(std::memory_order_relaxed)},
        {"heartbeat_running", g_heartbeat_thread->running()},
        {"hooks_active", lf.IsInstalled() && lf.ActiveHookCount() > 0},
        {"active_hook_count", lf.ActiveHookCount()},
        {"pack2_checks", lf.Pack2Checks()},
        {"loose_files_served", g_restored_loose_served + lf.LooseFilesServed()},
        {"thread_calls_disabled", g_thread_calls_disabled},
        {"lua", std::move(luaSummary)},
        {"net", std::move(netSummary)},
    };
    return CopyOutStr(j.dump(), out_json_buf, out_cap, err_buf, err_cap);
}

const Aw2CoreBridgeCallbacks kBridgeCallbacks = {
    sizeof(Aw2CoreBridgeCallbacks),
    &BridgeExec,
    &BridgeEval,
    &BridgeState,
};

// ---- hotreload core entry points ----
int CoreInit() {
    g_ctx = static_cast<Aw2LoaderContext*>(g_api->user_context);
    if (!g_ctx || g_ctx->abi_version != AW2_LOADER_CTX_ABI_VERSION || g_ctx->size < sizeof(Aw2LoaderContext)) {
        LogCore("aw2_coop_core: invalid Aw2LoaderContext");
        return 0;
    }

    hotreload::SetDrainHooks({
        []() -> int {
            int n = aw2::core::GetLooseFileHook().Suspend();
            n += aw2::core::GetNorthlightLua().Suspend();
            if (g_clipcursor_hook && g_clipcursor_hook.enabled()) {
                auto res = g_clipcursor_hook.disable();
                n += res.has_value() ? 1 : 0;
            }
            if (g_setcursorpos_hook && g_setcursorpos_hook.enabled()) {
                auto res = g_setcursorpos_hook.disable();
                n += res.has_value() ? 1 : 0;
            }
            return n;
        },
        []() {
            aw2::core::GetLooseFileHook().Resume();
            aw2::core::GetNorthlightLua().Resume();
            if (g_clipcursor_hook && !g_clipcursor_hook.enabled()) {
                (void)g_clipcursor_hook.enable();
            }
            if (g_setcursorpos_hook && !g_setcursorpos_hook.enabled()) {
                (void)g_setcursorpos_hook.enable();
            }
        },
        [](std::vector<hotreload::CodeRange>& ranges) {
            std::vector<std::pair<uintptr_t, uintptr_t>> tr;
            aw2::core::GetLooseFileHook().CollectTrampolineRanges(tr);
            aw2::core::GetNorthlightLua().CollectTrampolineRanges(tr);
            if (g_clipcursor_hook) {
                const auto& t = g_clipcursor_hook.trampoline();
                if (t && t.address() != 0 && t.size() > 0) {
                    tr.emplace_back(t.address(), t.address() + t.size());
                }
            }
            if (g_setcursorpos_hook) {
                const auto& t = g_setcursorpos_hook.trampoline();
                if (t && t.address() != 0 && t.size() > 0) {
                    tr.emplace_back(t.address(), t.address() + t.size());
                }
            }
            for (const auto& r : tr) {
                ranges.push_back(hotreload::CodeRange{r.first, r.second, "hook trampoline"});
            }
        },
    });

    hotreload::global().addLeakProbe({
        "loose_hooks",
        []() -> int { return aw2::core::GetLooseFileHook().ActiveHookCount(); },
        0,
    });

    hotreload::global().addLeakProbe({
        "northlight_lua_hooks",
        []() -> int { return aw2::core::GetNorthlightLua().ActiveHookCount(); },
        0,
    });

    hotreload::global().addLeakProbe({
        "transport_sockets",
        []() -> int { return aw2::net::ActiveTransportSocketCount(); },
        0,
    });

    hotreload::global().addLeakProbe({
        "clipcursor_guard",
        []() -> int {
            int n = 0;
            if (g_clipcursor_hook && g_clipcursor_hook.enabled()) ++n;
            if (g_setcursorpos_hook && g_setcursorpos_hook.enabled()) ++n;
            return n;
        },
        0,
    });

    aw2::core::GetNetworkSession().ConfigureInstance(g_ctx->slot_index, g_ctx->instance_dir);

    InstallSilentCursorGuard();

    if (g_ctx->build_verified) {
        g_hooks_installed = aw2::core::GetLooseFileHook().Install(g_ctx->exe_base, g_ctx->log_msg);
        LogCore(std::string("aw2_coop_core [") + AW2_CORE_BUILD_TAG + "] LooseFileHook install=" +
                (g_hooks_installed ? "ok" : "FAIL"));
        g_nl_hooks_installed = aw2::core::GetNorthlightLua().Install(g_ctx->exe_base, g_ctx->main_thread_id, g_ctx->log_msg);
        LogCore(std::string("aw2_coop_core [") + AW2_CORE_BUILD_TAG + "] NorthlightLua install=" +
                (g_nl_hooks_installed ? "ok" : "FAIL"));
    } else {
        LogCore("aw2_coop_core: AlanWake2.exe build mismatch — hooks safely disabled to prevent crash");
        if (!g_silent_window.load(std::memory_order_relaxed)) {
            ::MessageBoxW(
                nullptr,
                L"Alan Wake 2 Co-op detected a different game executable build than Build 2026.2.3.0.\n\n"
                L"Co-op hooks have been safely disabled so your game will launch normally without crashing.",
                L"Alan Wake 2 Co-op — Unsupported Game Build",
                MB_OK | MB_ICONWARNING);
        }
    }

    (void)hotreload::managedThreadIds();
    LogCore(std::string("aw2_coop_core DisableThreadLibraryCalls=") + (g_thread_calls_disabled ? "1" : "0"));

    StartHeartbeatThread();

    if (!hotreload::AfterLoad(g_api)) {
        LogCore("aw2_coop_core: AfterLoad failed");
        ShutdownCoreParticipant();
        ShutdownNetParticipant();
        return 0;
    }

    aw2::core::GetNetworkSession().ApplyRestoredTransport();
    if (!g_api->is_reload) {
        if (aw2::core::GetNetworkSession().ApplyAutoConfigFromIni()) {
            LogCore("aw2_coop_core: auto-configured network session from aw2_coop.ini");
        }
    }

    if (g_ctx->set_core_bridge) {
        g_ctx->set_core_bridge(&kBridgeCallbacks);
    }
    if (g_ctx->push_event) {
        nlohmann::json ev = {
            {"build_tag", AW2_CORE_BUILD_TAG},
            {"generation", g_api->generation},
            {"reload_count", g_core_reload_count},
            {"is_reload", g_api->is_reload != 0},
        };
        g_ctx->push_event(g_api->is_reload ? "core.reloaded" : "core.loaded", ev.dump().c_str());
    }
    return 1;
}

void CoreOnFrame() {
    ++g_core_frame_counter;
    auto& nl = aw2::core::GetNorthlightLua();
    nl.SetCurrentFrame(g_core_frame_counter);
    if (g_ctx && g_ctx->main_thread_id != 0) {
        nl.SetMainThreadId(g_ctx->main_thread_id);
    }
    aw2::core::GetNetworkSession().Tick(::GetTickCount64(), g_core_frame_counter);
}

void CoreOnMessage(uint32_t, void*, uint32_t) {}

int CoreBeforeUnload() {
    return hotreload::BeforeUnload(g_api) ? 1 : 0;
}

}  // namespace

extern "C" __declspec(dllexport) int HotCore_Init(const HrLoaderApi* api, HrCoreApi* out) {
    if (!api || !out || api->abi_version != HR_ABI_VERSION) return 0;
    g_api = api;
    out->abi_version = HR_ABI_VERSION;
    out->size = sizeof(HrCoreApi);
    out->init = &CoreInit;
    out->on_message = &CoreOnMessage;
    out->on_frame = &CoreOnFrame;
    out->before_unload = &CoreBeforeUnload;
    return 1;
}

BOOL APIENTRY DllMain(HMODULE hModule, DWORD ul_reason_for_call, LPVOID) {
    if (ul_reason_for_call == DLL_PROCESS_ATTACH) {
        g_thread_calls_disabled = (DisableThreadLibraryCalls(hModule) != FALSE);
    }
    return TRUE;
}
