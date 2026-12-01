#pragma once

#include <atomic>
#include <cstdint>
#include <utility>
#include <vector>

#include <safetyhook.hpp>

namespace aw2::core {

struct RemedyString {
    char* data;
    uint64_t length;
};

class LoaderAdaptor {
public:
    virtual ~LoaderAdaptor() = default;
    virtual bool ShouldLoadFile(RemedyString* filepath, uint64_t unk_val, void* r9) = 0;
    virtual bool LoadFile(RemedyString* filepath, uint64_t* r8, void* r9) = 0;
};

class LooseFileHook {
public:
    bool Install(uintptr_t exeBase, void (*logFn)(const char*) = nullptr);
    void Uninstall();

    int Suspend();
    void Resume();
    void CollectTrampolineRanges(std::vector<std::pair<uintptr_t, uintptr_t>>& out) const;
    int ActiveHookCount() const;

    bool IsInstalled() const { return installed_.load(); }
    uint64_t LooseFilesServed() const { return loose_files_served_.load(); }
    uint64_t Pack2Checks() const { return pack2_checks_.load(); }
    uint32_t InFlight() const { return in_flight_.load(); }

private:
    static uint64_t __fastcall HookShouldUseLooseFile(RemedyString* path, void* rdx, void* r8, void* r9);
    static bool __fastcall HookPack2ShouldLoadFile(LoaderAdaptor* self, RemedyString* filepath, uint64_t r8, void* r9);
    static void* __fastcall HookPack2LoadFile(LoaderAdaptor* self, RemedyString* filepath, uint64_t* r8, void* r9);
    static bool __fastcall HookFsShouldLoadFile(LoaderAdaptor* self, RemedyString* filepath, uint64_t r8, void* r9);
    static bool __fastcall HookHotloadShouldLoadFile(LoaderAdaptor* self, RemedyString* filepath, void* r8, void* r9);

    bool ShouldUseLoose(RemedyString* path);

    uintptr_t exe_base_ = 0;
    void (*log_fn_)(const char*) = nullptr;
    std::atomic<bool> installed_{false};
    std::atomic<bool> active_{false};
    std::atomic<uint32_t> in_flight_{0};
    std::atomic<uint64_t> loose_files_served_{0};
    std::atomic<uint64_t> pack2_checks_{0};

    safetyhook::InlineHook should_use_loose_hook_{};

    using ShouldLoadFn = bool(__fastcall*)(LoaderAdaptor*, RemedyString*, uint64_t, void*);
    using LoadFileFn = void*(__fastcall*)(LoaderAdaptor*, RemedyString*, uint64_t*, void*);
    using HotloadShouldLoadFn = bool(__fastcall*)(LoaderAdaptor*, RemedyString*, void*, void*);

    ShouldLoadFn orig_pack2_should_load_ = nullptr;
    LoadFileFn orig_pack2_load_ = nullptr;
    ShouldLoadFn orig_fs_should_load_ = nullptr;
    HotloadShouldLoadFn orig_hotload_should_load_ = nullptr;

    uintptr_t* vt_pack2_should_load_ = nullptr;
    uintptr_t* vt_pack2_load_ = nullptr;
    uintptr_t* vt_fs_should_load_ = nullptr;
    uintptr_t* vt_hotload_should_load_ = nullptr;

    std::atomic<LoaderAdaptor*> last_pack2_{nullptr};
    std::atomic<LoaderAdaptor*> last_fs_{nullptr};
    std::atomic<uint64_t> last_pack2_r8_{1};
};

LooseFileHook& GetLooseFileHook();

}  // namespace aw2::core
