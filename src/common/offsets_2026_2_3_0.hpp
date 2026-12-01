#pragma once

#include <cstdint>
#include <cstring>

namespace aw2::offsets {

// Verified statically against AlanWake2.exe:
//   FileVersion:    0.559.302.8
//   ProductVersion: 2026.2.3.0
//   Size:           62,304,768 bytes
//   SHA-256:        0E7A7B5FE05ADA30AC043D96EEB658E934DB96B4783479ADE64495ED428B5904
inline constexpr uint32_t kExeExpectedSizeOfImage = 0x3F45000;

// WinMain & MainLoop
inline constexpr uintptr_t kWinMainThunk          = 0x1856B10; // jmp WinMainBody
inline constexpr uintptr_t kWinMainBody           = 0x1856B20;
inline constexpr uintptr_t kMainLoopTick          = 0x183E9C0; // called once/frame at 0x18580AF inside WinMain

// Command-line predicate unlocker (praydog/alan-wake-2-cmdline-patcher)
// Single vtable for .?AV?$_Func_impl_no_alloc@P6A_NXZ_N$$V@std@@
inline constexpr uintptr_t kCmdLinePredVtable     = 0x3079708;
inline constexpr uintptr_t kCmdLinePredSlot2      = 0x3079718; // vtable[2]
inline constexpr uintptr_t kCmdLinePredOrigTarget = 0x01E6CF0; // jmp qword ptr [rcx + 8]
inline constexpr uintptr_t kRetTrueGadget         = 0x01DE981; // mov al, 1; ret (B0 01 C3)

// LooseFileHook targets (praydog/alan-wake-2-mod-loader)
inline constexpr uintptr_t kShouldUseLooseFile             = 0x18584F0;
inline constexpr uintptr_t kLoaderAdaptorFileSystemVtable  = 0x340CCB8; // slot[1] = 0x247BC80
inline constexpr uintptr_t kLoaderAdaptorPack2Vtable       = 0x340CB88; // slot[1] = 0x24772B0, slot[2] = 0x2476FC0
inline constexpr uintptr_t kLoaderAdaptorHotloadVtable     = 0x340CBD8; // slot[1] = 0x2479A20
inline constexpr uintptr_t kGlobalFsPack2Vtable            = 0x3409950;
inline constexpr uintptr_t kGlobalFsPack2Create            = 0x13A51E0;
inline constexpr uintptr_t kFilePrecacheFn                 = 0x1F712B0;

// Main EXE IAT slot RVAs
inline constexpr uintptr_t kIatCreateMutexW       = 0x2645298;
inline constexpr uintptr_t kIatGetCommandLineA    = 0x2645498;
inline constexpr uintptr_t kIatCreateMutexA       = 0x26455E8;
inline constexpr uintptr_t kIatSHGetFolderPathW   = 0x2646048;

// Phase 3 Northlight Luau VM, Global Facts, & Loading States (verified in 2026.2.3.0)
inline constexpr uintptr_t kCoreGameRegisterFn      = 0x1F0B5D0; // registers coregame nl_* onto gameplay lua_State*
inline constexpr uintptr_t kNlRegisterAllFn         = kCoreGameRegisterFn;
inline constexpr uintptr_t kLuaClose                = 0x2103F30;
inline constexpr uintptr_t kCompileAndLoadLuau      = 0x246C1C0;
inline constexpr uintptr_t kCreateScriptVM         = 0x246ED30;
inline constexpr uintptr_t kRegisterSystems       = 0x1EFCF00; // nl_register_systems binding // lua_State* CreateScriptVM(...) — one per ECS world ScriptSystem
inline constexpr uintptr_t kRStringDtor             = 0x240AB10;
inline constexpr uintptr_t kStringHash              = 0x24B16A0;

// Luau C API (TValue stride = 0x18, tt at +0x10; L->top +0x08, L->base +0x10, L->userdata +0x78)
inline constexpr uintptr_t kLuaPcall                = 0x21183B0;
inline constexpr uintptr_t kLuaGetTop               = 0x2119640;
inline constexpr uintptr_t kLuaSetTop               = 0x2119980;
inline constexpr uintptr_t kLuaType                 = 0x2118E10;
inline constexpr uintptr_t kLuaTypeName             = 0x2119760;
inline constexpr uintptr_t kLuaToBoolean            = 0x2119790;
inline constexpr uintptr_t kLuaToNumberX            = 0x2119580;
inline constexpr uintptr_t kLuaToLString            = 0x21191C0;
inline constexpr uintptr_t kLuaToVector             = 0x2119110;
inline constexpr uintptr_t kLuaToPointer            = 0x2116EB0;
inline constexpr uintptr_t kLuaToLightUserdata      = 0x2119010;
inline constexpr uintptr_t kLuaObjLen               = 0x21193D0;
inline constexpr uintptr_t kLuaGetField             = 0x2119670;
inline constexpr uintptr_t kLuaSetField             = 0x2118EA0;
inline constexpr uintptr_t kLuaPushLString          = 0x2118A60;
inline constexpr uintptr_t kLuaPushNil              = 0x21199F0;
inline constexpr uintptr_t kLuaPushValue            = 0x2118910;
inline constexpr uintptr_t kLuaNext                 = 0x2118070;
inline constexpr uintptr_t kLuaRawGetI              = 0x2119490;
inline constexpr uintptr_t kLuaCheckStack           = 0x2117650;

// Global Fact writes & LoadingLevel state observers
inline constexpr uintptr_t kLuaSetFact              = 0x1EFC610;
inline constexpr uintptr_t kSetFactBool             = 0x01EACD0;
inline constexpr uintptr_t kSetFactDouble           = 0x01F3A20;
inline constexpr uintptr_t kSetFactString           = 0x025E550;
inline constexpr uintptr_t kSetFactVector           = 0x0F640D0;
inline constexpr uintptr_t kLoadingLevelOnEnter     = 0x184A7A0;
inline constexpr uintptr_t kLoadingLevelOnExit      = 0x184A6E0;
inline constexpr uintptr_t kResolveGameHealthComp   = 0x0406740; // void*(void* out32, uintptr_t ecsWorld, uintptr_t r8, uint64_t entityHandle)
inline constexpr uintptr_t kBfAvatarId              = 0x19A8060; // bigfish.avatar_id(L)
inline constexpr uintptr_t kNlLayerLoadSU           = 0x1EF8D90; // coregame.nl_layer_load_streaming_unit(L)
inline constexpr uintptr_t kNlLayerPreloadSU        = 0x1EF88D0; // coregame.nl_layer_preload_streaming_unit(L)
inline constexpr uintptr_t kNlLayerUnloadSU         = 0x1EF82C0; // coregame.nl_layer_unload_streaming_unit(L)
inline constexpr uintptr_t kNlGameStartEpisode      = 0x1EF66E0; // coregame.nl_game_start_episode(L)
inline constexpr uintptr_t kLoadingContinueIdx      = 0x3C8CEDC; // uint16_t singleton index checked at [singleton + 0x8F0] in LoadingLevel::Update
inline constexpr uintptr_t kGuidMapFind             = 0x01FA730; // void(uintptr_t guidMap, uint64_t* outIdx, const uint64_t* pLuaGuid)
inline constexpr uintptr_t kResolveEntityFlagsLua   = 0x0405710; // uint32_t*(void* L, const uint64_t* pLuaGuid) -> EntityVisibilityFlagsComponent*
inline constexpr uintptr_t kGetEntityChildrenLua    = 0x1F0A900; // ChildGuidArray*(void* L, uint64_t luaGuid)
inline constexpr uintptr_t kHidePlayerMeshesImpl    = 0x1A3C1B0; // void(bool hide, uint64_t ecsHandle, uint32_t mask, uintptr_t ecsWorld, bool skipRoot)
inline constexpr uintptr_t kEcsFindCompIndex        = 0x2489EE0; // int32_t(const void* idsPtr, uint32_t count, uint32_t typeId)
inline constexpr uintptr_t kCompIdCharacterCtrl     = 0x3C917CC; // uint16_t TypeID for coregame::component::CharacterController (stride 24, proxy @ +8)
inline constexpr uintptr_t kCompIdWorldTransformRO  = 0x3C8D120; // uint16_t TypeID for coregame::component::WorldTransformReadOnly (stride 32)
inline constexpr uintptr_t kCompIdMovementPlane     = 0x3CA7420; // uint16_t TypeID for coregame::component::MovementPlane (stride 16)
inline constexpr uintptr_t kCompIdPlayerInput       = 0x3C8D508; // uint16_t TypeID for bigfish::component::PlayerInput (stride 0x1C0: +0x70 moveDirWS, +0x80 mag, +0x129 aim)
inline constexpr uintptr_t kCompIdWantedMovement    = 0x3C8E68C; // uint16_t TypeID for coregame::component::WantedMovement (stride 0x30: +0x00 velWS, +0x10 lookTargetPosWS, +0x20 strafe, +0x21 extOverride)
inline constexpr uintptr_t kCompIdTargetSelector    = 0x3C8E658; // uint16_t TypeID for bigfish::component::TargetSelector (stride 0x110: +0x70 lookTargetPosWS)
inline constexpr uintptr_t kCompIdSprintState       = 0x3C91F48; // uint16_t TypeID for bigfish::component::SprintState (stride 5: +0x00 isSprinting)
inline constexpr uintptr_t kCompIdAbilityCrouch     = 0x3C96DE4; // uint16_t TypeID for bigfish::component::AbilityCrouch (stride 5: +0x04 isCrouching)
inline constexpr uintptr_t kCompIdControlParameters = 0x3C8DE68; // uint16_t TypeID for coregame::component::ControlParameters (stride 24)
inline constexpr uintptr_t kCompIdMovementModel     = 0x3C97AD0; // uint16_t TypeID for coregame::component::MovementModel (stride 0x2C: +0x00 mode, +0x14 maxSpeed)
inline constexpr uintptr_t kCompIdPlayerMoveSys     = 0x3C977AC; // uint16_t TypeID for bigfish::component::PlayerMovementSystem (stride 12: +0x04 disableCooldown)
inline constexpr uintptr_t kCompIdMovementBlock     = 0x3C97A2C; // uint16_t TypeID for MovementBlock / speedScale (stride 0x90: +0x00 blocked, +0x50 speedMult)
inline constexpr uintptr_t kCompIdLocomotionOutputs = 0x3C97A60; // uint16_t TypeID for LocomotionOutputs (stride 12: +0x00 isSupported)
inline constexpr uintptr_t kCompIdTimelineAnimCtrl  = 0x3C973F4; // uint16_t TypeID for TimelineAnimationControl (stride 3: +0x00 active)
inline constexpr uintptr_t kCompIdTeleported        = 0x3C8D074; // uint16_t TypeID for Teleported (stride 1)
inline constexpr uintptr_t kCompIdPlayerMode        = 0x3C90198; // uint16_t TypeID for PlayerMode (stride 0x18: +0x00 mode)
inline constexpr uintptr_t kCompIdHealth            = 0x3C8E70C; // uint16_t TypeID for Health (stride 0x10: +0x00 hp)
inline constexpr uintptr_t kCompIdPlayerStatus      = 0x3C8EB90; // uint16_t TypeID for PlayerStatus (stride 0x160: +0x154 state)
inline constexpr uintptr_t kCompIdMovementModifiers = 0x3C8E840; // uint16_t TypeID for movement disable modifiers (stride 0x48)
inline constexpr uintptr_t kCompIdMovementRequest   = 0x3C91F1C; // uint16_t TypeID for MovementRequest (stride 0x40)
inline constexpr uintptr_t kCharCtrlSetTransform    = 0x217D2B0; // void(void* physicsProxy, const float* worldTransform8, const float* movementPlane4)

// World globals, ECS singletons & Lua execution context (verified from 0x1845c58, 0x184a705, 0x1ef40f0)
inline constexpr uintptr_t kGlobalMainWorldPtr       = 0x397DA68; // WorldWrapper* ('main world' / Bigfish)
inline constexpr uintptr_t kGlobalTimelineWorldPtr   = 0x397DA60; // WorldWrapper* ('timeline world')
inline constexpr uintptr_t kScriptSystemSingletonIdx = 0x3CD5658; // uint16_t index in [EcsWorld + 0x580E0]
inline constexpr uintptr_t kLuaCtxSingleton8Idx      = 0x3C8D08C; // uint16_t index bound to L->userdata + 0x08
inline constexpr uintptr_t kGlobalFactSingletonIdx   = 0x3C8CE88; // uint16_t index bound to L->userdata + 0x10
inline constexpr uintptr_t kLuaScriptUpdateScopeFn   = 0x1EF40F0; // binds/clears L->userdata[0..0x20]
inline constexpr uintptr_t kWorldWrapperEcsOff       = 0x08;
inline constexpr uintptr_t kEcsWorldSingletonsOff    = 0x580E0;
inline constexpr uintptr_t kScriptSystemLuaStateOff  = 0x08;

// ProgramFlowServer & MainMenuCommand (verified from 0x184be70, 0x1ef6586, 0x0260c70, 0x2409b50)
inline constexpr uintptr_t kProgramFlowServerPtr      = 0x3A342E8; // [ptr + 0x268] != 0 when in-game world controller is active
inline constexpr uintptr_t kInGameCtrlActiveOff       = 0x268;
inline constexpr uintptr_t kMainMenuCmdSingletonIdx   = 0x3C8CED0; // uint16_t index in [EcsWorld + 0x580E0]
inline constexpr uintptr_t kRStringAssign             = 0x2409B50; // void(r_String* self, const NativeStringSlice* slice, size_t off, size_t count)

inline constexpr int kLuaPseudoGlobalsIndex = -10002;
inline constexpr int kLuaRegistryIndex     = -10000;  // registry pseudo-index (see NOTES: -10000/-10001/-10002)

inline bool CheckBytes(uintptr_t addr, const uint8_t* expected, size_t len) {
    return std::memcmp(reinterpret_cast<const void*>(addr), expected, len) == 0;
}

inline bool VerifyBuild2026_2_3_0(uintptr_t exeBase) {
    static constexpr uint8_t kWinMainPrologue[10] = {
        0x40, 0x53, 0x56, 0x57, 0x41, 0x54, 0x41, 0x56, 0x41, 0x57
    };
    static constexpr uint8_t kMainTickPrologue[13] = {
        0x48, 0x89, 0x5C, 0x24, 0x08, 0x56, 0x57, 0x41, 0x56, 0x48, 0x83, 0xEC, 0x30
    };
    static constexpr uint8_t kLooseFilePrologue[9] = {
        0x40, 0x53, 0x48, 0x81, 0xEC, 0x80, 0x00, 0x00, 0x00
    };
    static constexpr uint8_t kRetTrueBytes[3] = { 0xB0, 0x01, 0xC3 };

    return CheckBytes(exeBase + kWinMainBody, kWinMainPrologue, sizeof(kWinMainPrologue)) &&
           CheckBytes(exeBase + kMainLoopTick, kMainTickPrologue, sizeof(kMainTickPrologue)) &&
           CheckBytes(exeBase + kShouldUseLooseFile, kLooseFilePrologue, sizeof(kLooseFilePrologue)) &&
           CheckBytes(exeBase + kRetTrueGadget, kRetTrueBytes, sizeof(kRetTrueBytes));
}

inline bool VerifyPhase3Offsets(uintptr_t exeBase) {
    static constexpr uint8_t kCoreGamePrologue[16] = {
        0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x74, 0x24, 0x10, 0x48, 0x89, 0x7C, 0x24, 0x18, 0x4C
    };
    static constexpr uint8_t kLuaClosePrologue[16] = {
        0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x6C, 0x24, 0x10, 0x48, 0x89, 0x74, 0x24, 0x18, 0x57
    };
    static constexpr uint8_t kCompileLoadPrologue[16] = {
        0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x74, 0x24, 0x10, 0x48, 0x89, 0x7C, 0x24, 0x18, 0x4C
    };
    static constexpr uint8_t kRStringDtorPrologue[8] = {
        0x48, 0x83, 0xEC, 0x28, 0x0F, 0xB6, 0x51, 0x03
    };
    static constexpr uint8_t kLuaPcallPrologue[15] = {
        0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x74, 0x24, 0x10, 0x57, 0x48, 0x83, 0xEC, 0x40
    };
    static constexpr uint8_t kLuaGetTopPrologue[14] = {
        0x48, 0x8B, 0x51, 0x08, 0x48, 0xB8, 0xAB, 0xAA, 0xAA, 0xAA, 0xAA, 0xAA, 0xAA, 0x2A
    };
    static constexpr uint8_t kLuaSetTopPrologue[10] = {
        0x48, 0x63, 0xC2, 0x4C, 0x8B, 0xC1, 0x85, 0xD2, 0x78, 0x4C
    };
    static constexpr uint8_t kLuaSetFactPrologue[16] = {
        0x48, 0x89, 0x6C, 0x24, 0x10, 0x48, 0x89, 0x74, 0x24, 0x18, 0x4C, 0x89, 0x4C, 0x24, 0x20, 0x57
    };
    static constexpr uint8_t kSetFactBoolPrologue[16] = {
        0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x74, 0x24, 0x10, 0x57, 0x48, 0x83, 0xEC, 0x40, 0x48
    };
    static constexpr uint8_t kSetFactDoublePrologue[16] = {
        0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x74, 0x24, 0x10, 0x57, 0x48, 0x83, 0xEC, 0x50, 0x48
    };
    static constexpr uint8_t kSetFactStringPrologue[16] = {
        0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x6C, 0x24, 0x10, 0x48, 0x89, 0x74, 0x24, 0x18, 0x57
    };
    static constexpr uint8_t kSetFactVectorPrologue[16] = {
        0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x74, 0x24, 0x10, 0x57, 0x48, 0x83, 0xEC, 0x50, 0x48
    };
    static constexpr uint8_t kLoadEnterPrologue[10] = {
        0x40, 0x53, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x8B, 0xD9, 0xE8
    };
    static constexpr uint8_t kLoadExitPrologue[10] = {
        0x40, 0x53, 0x48, 0x83, 0xEC, 0x30, 0x48, 0x8B, 0xD9, 0xE8
    };
    static constexpr uint8_t kLuaScopePrologue[12] = {
        0x48, 0x83, 0xEC, 0x20, 0x48, 0x8B, 0xD9, 0x33, 0xED, 0x0F, 0xB7, 0x0D
    };
    static constexpr uint8_t kRStringAssignPrologue[12] = {
        0x48, 0x89, 0x5C, 0x24, 0x18, 0x48, 0x89, 0x6C, 0x24, 0x20, 0x56, 0x48
    };

    return CheckBytes(exeBase + kCoreGameRegisterFn, kCoreGamePrologue, sizeof(kCoreGamePrologue)) &&
           CheckBytes(exeBase + kLuaClose, kLuaClosePrologue, sizeof(kLuaClosePrologue)) &&
           CheckBytes(exeBase + kCompileAndLoadLuau, kCompileLoadPrologue, sizeof(kCompileLoadPrologue)) &&
           CheckBytes(exeBase + kRStringDtor, kRStringDtorPrologue, sizeof(kRStringDtorPrologue)) &&
           CheckBytes(exeBase + kLuaPcall, kLuaPcallPrologue, sizeof(kLuaPcallPrologue)) &&
           CheckBytes(exeBase + kLuaGetTop, kLuaGetTopPrologue, sizeof(kLuaGetTopPrologue)) &&
           CheckBytes(exeBase + kLuaSetTop, kLuaSetTopPrologue, sizeof(kLuaSetTopPrologue)) &&
           CheckBytes(exeBase + kLuaSetFact, kLuaSetFactPrologue, sizeof(kLuaSetFactPrologue)) &&
           CheckBytes(exeBase + kSetFactBool, kSetFactBoolPrologue, sizeof(kSetFactBoolPrologue)) &&
           CheckBytes(exeBase + kSetFactDouble, kSetFactDoublePrologue, sizeof(kSetFactDoublePrologue)) &&
           CheckBytes(exeBase + kSetFactString, kSetFactStringPrologue, sizeof(kSetFactStringPrologue)) &&
           CheckBytes(exeBase + kSetFactVector, kSetFactVectorPrologue, sizeof(kSetFactVectorPrologue)) &&
           CheckBytes(exeBase + kLoadingLevelOnEnter, kLoadEnterPrologue, sizeof(kLoadEnterPrologue)) &&
           CheckBytes(exeBase + kLoadingLevelOnExit, kLoadExitPrologue, sizeof(kLoadExitPrologue)) &&
           CheckBytes(exeBase + kLuaScriptUpdateScopeFn, kLuaScopePrologue, sizeof(kLuaScopePrologue)) &&
           CheckBytes(exeBase + kRStringAssign, kRStringAssignPrologue, sizeof(kRStringAssignPrologue));
}

}  // namespace aw2::offsets
