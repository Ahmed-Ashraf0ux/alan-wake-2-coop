#pragma once

#include <atomic>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include <windows.h>

#include <safetyhook.hpp>

namespace aw2::core {

struct TrackedLuaVm {
    uintptr_t lua_state = 0;
    uint32_t thread_id = 0;
    uint32_t seq = 0;
    uint8_t alive = 0;
};

struct alignas(8) FactWriteRecord {
    uint64_t seq = 0;
    uint64_t key_hash = 0;
    uint64_t frame = 0;
    uint32_t tid = 0;
    uint8_t value_kind = 0; // 1=bool, 2=number, 3=string, 4=vector, 5=entity
    uint8_t from_lua = 0;
    char key[128]{};
    char value[96]{};
};

struct LevelLoadEventRecord {
    uint64_t seq = 0;
    uint64_t frame = 0;
    uint32_t tid = 0;
    uint8_t kind = 0; // 1=enter_loading, 2=exit_loading
    uint32_t state_val = 0;
};

struct HarvestedFact {
    uint64_t entity_guid = 0; // 0 = GlobalFact, non-zero = EntityFact
    uint64_t key_hash = 0;
    uint8_t kind = 0;         // 1=bool, 2=number(double), 3=string
    uint8_t bool_val = 0;
    double double_val = 0.0;
    std::string key_name;
    std::string str_val;
};

class NorthlightLua {
public:
    using FactCaptureCallback = void (*)(const char* key, uint64_t keyHash, uint8_t valueKind, const char* valueText, uint8_t fromLua);
    using EntityFactCaptureCallback = void (*)(uint64_t entityGuid, const char* optKey, uint64_t keyHash, uint8_t valueKind, const char* valueText, uint8_t fromLua);

    static constexpr size_t kMaxTrackedVms = 8;
    static constexpr size_t kFactRingCap = 128;
    static constexpr size_t kLevelRingCap = 32;
    static constexpr size_t kHashTableCap = 16384; // power of 2

    bool Install(uintptr_t exeBase, uint32_t mainThreadId, void (*logFn)(const char*) = nullptr);
    void Uninstall();

    int Suspend();
    void Resume();
    void CollectTrampolineRanges(std::vector<std::pair<uintptr_t, uintptr_t>>& out) const;
    int ActiveHookCount() const;

    void SetCurrentFrame(uint64_t frame) { current_frame_.store(frame, std::memory_order_relaxed); }
    void SetMainThreadId(uint32_t tid) {
        if (tid != 0) main_thread_id_.store(tid, std::memory_order_relaxed);
    }
    void SetFactCaptureCallback(FactCaptureCallback cb) {
        fact_capture_cb_.store(cb, std::memory_order_release);
    }
    void SetEntityFactCaptureCallback(EntityFactCaptureCallback cb) {
        entity_fact_capture_cb_.store(cb, std::memory_order_release);
    }
    bool ApplyEntityFactDirect(uint64_t entityGuid, uint64_t keyHash, uint8_t valueKind, uint8_t boolVal, double doubleVal, const std::string& strVal);
    size_t HarvestContainerFacts(std::vector<HarvestedFact>& outFacts, size_t maxEntries = 8192) const;

    bool IsOnMainThread() const;
    bool InGameControllerActive() const;
    bool IsLoadingLevel() const { return is_loading_level_.load(std::memory_order_acquire); }
    bool DismissLoadingContinuePrompt();
    bool ForceShowCharacter(uint64_t luaEntityGuid, uint32_t* outClearedNodes = nullptr, uint32_t* outRootFlagsBefore = nullptr);
    bool ForceHideCharacter(uint64_t luaEntityGuid);
    bool SyncCharacterControllerTeleport(uint64_t luaEntityGuid, float x, float y, float z);
    bool SyncCharacterControllerTransform(uint64_t luaEntityGuid, float x, float y, float z, float qx, float qy, float qz, float qw);
    struct MovementComponentsSnapshot {
        bool valid = false;
        uint16_t arch_id = 0;
        uint32_t row = 0;
        bool has_player_input = false;
        bool has_wanted_movement = false;
        bool has_target_selector = false;
        bool has_sprint_state = false;
        bool has_ability_crouch = false;
        bool has_char_ctrl = false;
        bool has_ctrl_params = false;
        bool has_movement_model = false;
        bool has_player_move_sys = false;
        bool has_movement_block = false;
        bool has_loco_outputs = false;
        bool has_timeline_ctrl = false;
        bool has_teleported = false;
        bool has_player_mode = false;
        bool has_health = false;
        bool has_player_status = false;
        bool has_move_modifiers = false;
        bool has_move_request = false;
        float pos[3] = {0.0f, 0.0f, 0.0f};
        float pi_dir[3] = {0.0f, 0.0f, 0.0f};
        float pi_mag = 0.0f;
        uint8_t pi_aim = 0;
        float wm_vel[3] = {0.0f, 0.0f, 0.0f};
        float wm_face[3] = {0.0f, 0.0f, 0.0f};
        uint8_t wm_strafe = 0;
        uint8_t wm_ext_override = 0;
        float ts_face[3] = {0.0f, 0.0f, 0.0f};
        uint8_t sprint = 0;
        uint8_t crouch = 0;
        uint8_t mm_mode = 0;
        float mm_max_speed = 0.0f;
        float pms_cooldown = 0.0f;
        uint8_t mb_blocked = 0;
        float mb_speed_mult = 0.0f;
        uint8_t loco_supported = 0;
        uint8_t timeline_active = 0;
        uint8_t teleported = 0;
        int32_t player_mode = -1;
        float health_hp = -1.0f;
        int32_t player_status_state = -1;
        uint32_t comp_count = 0;
        uint16_t comp_ids[256]{};
    };
    bool InspectMovementComponents(uint64_t luaEntityGuid, MovementComponentsSnapshot& out) const;
    bool DrivePuppetMovement(uint64_t luaEntityGuid, float dirX, float dirZ, float mag, float faceX, float faceZ, bool sprint, bool aim, bool crouch, bool strafeMode, bool forceWanted = false);
    struct CharacterSpaceHomeTransform {
        bool valid = false;
        bool moved_out = false;
        uint64_t guid = 0;
        float x = 0.0f, y = 0.0f, z = 0.0f;
        float qx = 0.0f, qy = 0.0f, qz = 0.0f, qw = 1.0f;
    };
    void RecordCharacterSpaceHome(bool isWake, uint64_t guid, float x, float y, float z, float qx, float qy, float qz, float qw);
    void MarkCharacterSpaceMovedOut(bool isWake, bool movedOut);
    bool GetCharacterSpaceHome(bool isWake, CharacterSpaceHomeTransform& out) const;
    void ClearCharacterSpaceHomes();
    bool RestoreCharacterSpaceEntityEcs(bool isWake);
    uint64_t AvatarUnloadsRedirected() const { return avatar_unloads_redirected_.load(std::memory_order_relaxed); }
    uint64_t ComputeEngineStringHash(const char* str, size_t len) const;
    bool SetEntityHealthNormalized(uint64_t entityHandle, float normHp);
    bool LookupFactNameByHash(uint64_t hash, char* outBuf, size_t cap) const {
        return LookupKeyHash(hash, outBuf, cap);
    }

    bool EvalLuau(const std::string& code, std::string& outJson, std::string& outErr);
    // Evaluate Luau on one explicit engine lua_State (a LiveVmStates() entry).
    // EvalLuau() targets the main-world state only; this variant lets the
    // Mind Place hook probe every live VM (main + timeline + tracked states).
    bool EvalLuauOnVm(uintptr_t luaStateAddr, const std::string& code, std::string& outJson, std::string& outErr);
    std::vector<uintptr_t> LiveVmStates() const;
    // Reload the last observed character-space streaming unit (the unit the
    // mind_place_streamer/room_controller preloads when the player is outside).
    // Publishes a per-VM report; returns true when at least one VM loaded it.
    // The unit pointer is only used when it was captured in this process from
    // the engine's own preload/unload call; no name or fact guess is involved.
    bool RearmMindPlace(std::string& outDetail);
    // One-shot engine clean-exit for the character-space controller. Scans every
    // live Lua VM for the real controller entry points
    // (manual_switch_to_real_world / request_transition, global or on a
    // controller table) and pcalls the first one found with (false, true,
    // false). Never falls back to fact/teleport guesses: when no controller
    // function exists on any VM it returns false with a per-VM no_path detail.
    // Must run on the main thread. Safe to call when out of the Mind Place
    // (then it simply reports no candidates invoked).
    bool TryMindPlaceCleanExit(std::string& outMethod, std::string& outDetail);
    // Report-only deep scan of every live Lua VM: all nl_*/bf_* global function
    // names plus every _G table exposing function fields with controller-ish
    // names (switch/transit/character/mind/space/avatar/stack/...). Never calls
    // anything; used as evidence for whether the controller is renamed or
    // absent. Returns true when at least one VM evaluated the scan.
    bool ScanControllerSurface(std::string& outDetail);
    // Read-only: report the real global table (Luau pseudo-index -10002) of
    // every live VM -- candidate names by type plus a pattern-filtered sweep.
    // No chunk is compiled or run, so it is safe on menu/audio VMs too.
    bool ProbeGlobalNames(std::string& outDetail);
    bool RequestStartWorld(const std::string& world, const std::string& episode, const std::string& jumpPoint, bool debugFlow, std::string& outMethod, std::string& outErr);
    std::string LastRequestedEpisode() const;
    std::string LastRequestedJumpPoint() const;
    std::string ProbeBindingsJson();
    std::string StatusJson();
    std::string RecentFactsJson(size_t limit);
    std::string CompactStateSummaryJson();

    bool HasLiveVm() const;
    uintptr_t ActiveLuaState() const;
    uint32_t ActiveVmTid() const;
    uint32_t LiveVmCount() const;
    uint64_t EvalCount() const { return eval_count_.load(std::memory_order_relaxed); }
    uint64_t FactWritesTotal() const { return fact_writes_total_.load(std::memory_order_relaxed); }
    uint64_t LevelEventsTotal() const { return level_events_total_.load(std::memory_order_relaxed); }
    uint32_t SeededFactKeyCount() const { return seeded_fact_keys_; }
    bool IsInstalled() const { return installed_.load(std::memory_order_relaxed); }
    bool Phase3OffsetsVerified() const { return offsets_verified_; }

    // Used by hot-reload state participant
    void ExportReloadState(std::vector<TrackedLuaVm>& outVms, uintptr_t& outGlobalFactContainer, uint64_t& outEvalCount, uint64_t& outFactWrites, uint64_t& outLevelEvents) const;
    void ImportReloadState(const std::vector<TrackedLuaVm>& vms, uintptr_t globalFactContainer, uint64_t evalCount, uint64_t factWrites, uint64_t levelEvents);
    void ResetReloadState();

private:
    static void __fastcall HookCoreGameRegister(void* luaState);
    static void __fastcall HookLuaClose(void* luaState);
    static void* __fastcall HookCreateScriptVM(void* a, void* b, void* c, void* d);
    static int __fastcall HookRegisterSystems(void* luaState);
    static void __fastcall HookLuaSetFact(void* luaState, uintptr_t storage, const uint64_t* factKeyPair, uint64_t unkR9, int argIdx);
    static void __fastcall HookSetFactBool(uintptr_t container, const uint64_t* keyPair, uint64_t r8, const uint8_t* pVal, uint32_t flags);
    static void __fastcall HookSetFactDouble(uintptr_t container, const uint64_t* keyPair, uint64_t r8, const double* pVal, uint32_t flags);
    static void __fastcall HookSetFactString(uintptr_t container, const uint64_t* keyPair, uint64_t r8, const void* pSlice, uint32_t flags);
    static void __fastcall HookSetFactVector(uintptr_t container, const uint64_t* keyPair, uint64_t r8, const float* pVec4, uint32_t flags);
    static void __fastcall HookLoadingLevelEnter(uintptr_t stateObj);
    static void __fastcall HookLoadingLevelExit(uintptr_t stateObj);
    static int __fastcall HookBfAvatarId(void* luaState);
    static int __fastcall HookLayerPreloadStreamingUnit(void* luaState);
    static int __fastcall HookLayerLoadStreamingUnit(void* luaState);
    static int __fastcall HookLayerUnloadStreamingUnit(void* luaState);
    static int __fastcall HookGameStartEpisode(void* luaState);

    void RecordVm(uintptr_t luaState, uint32_t tid);
    void MarkVmClosed(uintptr_t luaState);
    void TryRefreshGlobalFactContainer(void* luaState);
    void SeedKnownFactDictionary();
    void RememberKeyHash(uint64_t hash, const char* key, size_t len);
    bool LookupKeyHash(uint64_t hash, char* outBuf, size_t cap) const;
    void RecordFactWrite(uint64_t hash, const char* optKey, uint8_t kind, const char* valText, uint8_t fromLua);
    void RecordEntityFactWrite(uint64_t entityGuid, uint64_t hash, const char* optKey, uint8_t kind, const char* valText, uint8_t fromLua);
    void RecordLevelEvent(uint8_t kind, uint32_t stateVal);

    struct WorldHandles {
        uintptr_t ecs_world = 0;
        uintptr_t lua_state = 0;
        uintptr_t ctx_singleton8 = 0;
        uintptr_t global_fact_container = 0;
    };
    bool ResolveWorldHandles(uintptr_t worldGlobalRva, WorldHandles& out) const;

    bool IsGlobalFactContainer(uintptr_t container);

    uintptr_t exe_base_ = 0;
    std::atomic<uint32_t> main_thread_id_{0};
    std::atomic<FactCaptureCallback> fact_capture_cb_{nullptr};
    std::atomic<EntityFactCaptureCallback> entity_fact_capture_cb_{nullptr};
    void (*log_fn_)(const char*) = nullptr;
    bool offsets_verified_ = false;
    uint32_t seeded_fact_keys_ = 0;

    std::atomic<bool> installed_{false};
    std::atomic<bool> active_{false};
    std::atomic<bool> is_loading_level_{false};
    std::atomic<uint32_t> in_flight_{0};
    std::atomic<uint32_t> in_lua_set_fact_{0};
    std::atomic<uint64_t> current_frame_{0};
    std::atomic<uint64_t> eval_count_{0};
    std::atomic<uint64_t> fact_writes_total_{0};
    std::atomic<uint64_t> level_events_total_{0};
    std::atomic<uintptr_t> global_fact_container_{0};

    mutable SRWLOCK lock_ = SRWLOCK_INIT;
    TrackedLuaVm vms_[kMaxTrackedVms]{};
    uint32_t next_vm_seq_ = 1;

    FactWriteRecord fact_ring_[kFactRingCap]{};
    uint64_t fact_write_seq_ = 0;

    LevelLoadEventRecord level_ring_[kLevelRingCap]{};
    uint64_t level_write_seq_ = 0;

    struct HashNameSlot {
        uint64_t hash = 0;
        char key[128]{};
    };
    HashNameSlot hash_names_[kHashTableCap]{};

    safetyhook::InlineHook coregame_hook_{};
    safetyhook::InlineHook lua_close_hook_{};
    safetyhook::InlineHook create_vm_hook_{};
    safetyhook::InlineHook register_systems_hook_{};
    safetyhook::InlineHook lua_set_fact_hook_{};
    safetyhook::InlineHook set_fact_bool_hook_{};
    safetyhook::InlineHook set_fact_double_hook_{};
    safetyhook::InlineHook set_fact_string_hook_{};
    safetyhook::InlineHook set_fact_vector_hook_{};
    safetyhook::InlineHook load_enter_hook_{};
    safetyhook::InlineHook load_exit_hook_{};
    safetyhook::InlineHook avatar_id_hook_{};
    safetyhook::InlineHook layer_preload_su_hook_{};
    safetyhook::InlineHook layer_load_su_hook_{};
    safetyhook::InlineHook layer_unload_su_hook_{};
    safetyhook::InlineHook start_episode_hook_{};

    std::atomic<int32_t> avatar_unload_skip_count_{0};
    std::atomic<int32_t> avatar_unload_redirect_budget_{0};
    std::atomic<uint64_t> avatar_switch_frame_{0};
    std::atomic<uint64_t> avatar_unloads_redirected_{0};
    std::atomic<uint64_t> preload_su_redirected_{0};
    // Character-space streaming-unit observation (mind_place_streamer /
    // room_controller self preload/unload calls). The unit is also published
    // into the calling Lua VM as the global `__aw2_coop_mp_unit`, so a later
    // level change can reload it without re-finding the streamer entity.
    std::atomic<uint64_t> preload_self_seen_{0};
    std::atomic<uint64_t> preload_other_seen_{0};
    std::atomic<uint64_t> load_self_seen_{0};
    std::atomic<uint64_t> load_other_seen_{0};
    std::atomic<uint64_t> unload_self_seen_{0};
    std::atomic<uint64_t> mp_unit_global_sets_{0};
    std::atomic<uintptr_t> last_mp_unit_{0};
    std::atomic<uintptr_t> last_mp_unit_vm_{0};
    std::atomic<uintptr_t> last_mp_load_unit_{0};
    std::atomic<uintptr_t> last_mp_unload_unit_{0};
    std::string last_requested_episode_;
    std::string last_requested_jp_;
    CharacterSpaceHomeTransform cs_home_[2]{}; // 0 = cs_saga (Mind Place), 1 = cs_wake (Writer's Room)
};

NorthlightLua& GetNorthlightLua();

}  // namespace aw2::core
