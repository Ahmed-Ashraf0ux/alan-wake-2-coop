#include "core/loose_file_hook.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <string>
#include <string_view>

#include "common/offsets_2026_2_3_0.hpp"

namespace aw2::core {

namespace {
struct InFlightGuard {
    std::atomic<uint32_t>& counter;
    explicit InFlightGuard(std::atomic<uint32_t>& c) : counter(c) { counter.fetch_add(1, std::memory_order_acq_rel); }
    ~InFlightGuard() { counter.fetch_sub(1, std::memory_order_acq_rel); }
};

bool WritePtrProtected(uintptr_t* slot, uintptr_t value) {
    DWORD oldProt = 0;
    if (!VirtualProtect(slot, sizeof(uintptr_t), PAGE_READWRITE, &oldProt)) {
        return false;
    }
    *slot = value;
    VirtualProtect(slot, sizeof(uintptr_t), oldProt, &oldProt);
    return true;
}

bool LooseFileExists(const RemedyString* path, std::string_view& outView) {
    if (!path || !path->data || path->length == 0 || path->length >= 512) return false;
    outView = std::string_view(path->data, static_cast<size_t>(path->length));
    char buf[512];
    std::memcpy(buf, path->data, static_cast<size_t>(path->length));
    buf[path->length] = '\0';
    DWORD attr = GetFileAttributesA(buf);
    return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) == 0;
}
LooseFileHook* g_loose_file_hook = new LooseFileHook();
}  // namespace

LooseFileHook& GetLooseFileHook() {
    if (!g_loose_file_hook) {
        g_loose_file_hook = new LooseFileHook();
    }
    return *g_loose_file_hook;
}

bool LooseFileHook::Install(uintptr_t exeBase, void (*logFn)(const char*)) {
    auto logf = [&](const char* fmt, ...) {
        if (!logFn) return;
        char buf[512];
        va_list ap;
        va_start(ap, fmt);
        std::vsnprintf(buf, sizeof(buf), fmt, ap);
        va_end(ap);
        logFn(buf);
    };
    if (installed_.load()) return true;
    exe_base_ = exeBase;
    log_fn_ = logFn;

    void* target = reinterpret_cast<void*>(exeBase + aw2::offsets::kShouldUseLooseFile);
    auto created = safetyhook::InlineHook::create(
        target, reinterpret_cast<void*>(&HookShouldUseLooseFile), safetyhook::InlineHook::StartDisabled);
    if (!created) {
        logf("LooseFileHook: SafetyHook::create(ShouldUseLooseFile @ 0x%llX) failed (type=%d)",
             static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(target)),
             static_cast<int>(created.error().type));
        return false;
    }
    should_use_loose_hook_ = std::move(*created);

    auto* vtPack2 = reinterpret_cast<uintptr_t*>(exeBase + aw2::offsets::kLoaderAdaptorPack2Vtable);
    auto* vtFs = reinterpret_cast<uintptr_t*>(exeBase + aw2::offsets::kLoaderAdaptorFileSystemVtable);
    auto* vtHotload = reinterpret_cast<uintptr_t*>(exeBase + aw2::offsets::kLoaderAdaptorHotloadVtable);

    vt_pack2_should_load_ = &vtPack2[1];
    vt_pack2_load_ = &vtPack2[2];
    vt_fs_should_load_ = &vtFs[1];
    vt_hotload_should_load_ = &vtHotload[1];

    orig_pack2_should_load_ = reinterpret_cast<ShouldLoadFn>(*vt_pack2_should_load_);
    orig_pack2_load_ = reinterpret_cast<LoadFileFn>(*vt_pack2_load_);
    orig_fs_should_load_ = reinterpret_cast<ShouldLoadFn>(*vt_fs_should_load_);
    orig_hotload_should_load_ = reinterpret_cast<HotloadShouldLoadFn>(*vt_hotload_should_load_);

    installed_.store(true);
    Resume();
    if (!active_.load()) {
        logf("LooseFileHook: Resume() failed! active=0");
    }
    return active_.load();
}

void LooseFileHook::Uninstall() {
    if (!installed_.load()) return;
    Suspend();

    for (int i = 0; i < 100 && in_flight_.load() > 0; ++i) {
        Sleep(1);
    }

    should_use_loose_hook_.reset();

    vt_pack2_should_load_ = nullptr;
    vt_pack2_load_ = nullptr;
    vt_fs_should_load_ = nullptr;
    vt_hotload_should_load_ = nullptr;
    installed_.store(false);
}

int LooseFileHook::Suspend() {
    if (!installed_.load() || !active_.load()) return 0;
    int fails = 0;
    if (should_use_loose_hook_ && should_use_loose_hook_.enabled()) {
        if (!should_use_loose_hook_.disable()) {
            ++fails;
        }
    }
    if (vt_pack2_should_load_ && orig_pack2_should_load_) {
        if (!WritePtrProtected(vt_pack2_should_load_, reinterpret_cast<uintptr_t>(orig_pack2_should_load_))) ++fails;
    }
    if (vt_pack2_load_ && orig_pack2_load_) {
        if (!WritePtrProtected(vt_pack2_load_, reinterpret_cast<uintptr_t>(orig_pack2_load_))) ++fails;
    }
    if (vt_fs_should_load_ && orig_fs_should_load_) {
        if (!WritePtrProtected(vt_fs_should_load_, reinterpret_cast<uintptr_t>(orig_fs_should_load_))) ++fails;
    }
    if (vt_hotload_should_load_ && orig_hotload_should_load_) {
        if (!WritePtrProtected(vt_hotload_should_load_, reinterpret_cast<uintptr_t>(orig_hotload_should_load_))) ++fails;
    }
    if (fails == 0) active_.store(false);
    return fails;
}

void LooseFileHook::Resume() {
    if (!installed_.load() || active_.load()) return;
    bool ok = true;
    if (should_use_loose_hook_ && !should_use_loose_hook_.enabled()) {
        auto res = should_use_loose_hook_.enable();
        if (!res) {
            if (log_fn_) {
                char b[128];
                std::snprintf(b, sizeof(b), "LooseFileHook::Resume SafetyHook::enable failed (%d)",
                              static_cast<int>(res.error().type));
                log_fn_(b);
            }
            ok = false;
        }
    }
    bool vp1 = vt_pack2_should_load_ && WritePtrProtected(vt_pack2_should_load_, reinterpret_cast<uintptr_t>(&HookPack2ShouldLoadFile));
    bool vp2 = vt_pack2_load_ && WritePtrProtected(vt_pack2_load_, reinterpret_cast<uintptr_t>(&HookPack2LoadFile));
    bool vp3 = vt_fs_should_load_ && WritePtrProtected(vt_fs_should_load_, reinterpret_cast<uintptr_t>(&HookFsShouldLoadFile));
    bool vp4 = vt_hotload_should_load_ && WritePtrProtected(vt_hotload_should_load_, reinterpret_cast<uintptr_t>(&HookHotloadShouldLoadFile));
    if (!(vp1 && vp2 && vp3 && vp4)) {
        if (log_fn_) {
            char b[160];
            std::snprintf(b, sizeof(b), "LooseFileHook::Resume WritePtrProtected failed (%d %d %d %d err=%lu)",
                          vp1, vp2, vp3, vp4, GetLastError());
            log_fn_(b);
        }
        ok = false;
    }
    active_.store(ok);
}

void LooseFileHook::CollectTrampolineRanges(std::vector<std::pair<uintptr_t, uintptr_t>>& out) const {
    const auto& tr = should_use_loose_hook_.trampoline();
    if (tr) {
        out.emplace_back(tr.address(), tr.address() + tr.size());
    }
}

int LooseFileHook::ActiveHookCount() const {
    if (!installed_.load()) return 0;
    return active_.load() ? 5 : 0;
}

bool LooseFileHook::ShouldUseLoose(RemedyString* path) {
    std::string_view sv;
    if (!LooseFileExists(path, sv)) return false;
    LoaderAdaptor* fsAd = last_fs_.load(std::memory_order_acquire);
    if (fsAd != nullptr && fsAd->ShouldLoadFile(path, last_pack2_r8_.load(std::memory_order_acquire), nullptr)) {
        loose_files_served_.fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    return false;
}

uint64_t __fastcall LooseFileHook::HookShouldUseLooseFile(RemedyString* path, void* rdx, void* r8, void* r9) {
    auto& self = GetLooseFileHook();
    InFlightGuard g(self.in_flight_);
    uint64_t result = self.should_use_loose_hook_.unsafe_call<uint64_t>(path, rdx, r8, r9);
    if ((result & 1ull) != 0) return result;
    return result | static_cast<uint64_t>(self.ShouldUseLoose(path));
}

bool __fastcall LooseFileHook::HookPack2ShouldLoadFile(LoaderAdaptor* rcx, RemedyString* filepath, uint64_t r8, void* r9) {
    auto& self = GetLooseFileHook();
    InFlightGuard g(self.in_flight_);
    self.pack2_checks_.fetch_add(1, std::memory_order_relaxed);
    self.last_pack2_.store(rcx, std::memory_order_release);
    self.last_pack2_r8_.store(r8, std::memory_order_release);

    const bool result = self.orig_pack2_should_load_(rcx, filepath, r8, r9);
    std::string_view sv;
    if (LooseFileExists(filepath, sv)) {
        LoaderAdaptor* fsAd = self.last_fs_.load(std::memory_order_acquire);
        if (fsAd && fsAd->ShouldLoadFile(filepath, r8, nullptr)) {
            self.loose_files_served_.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
    }
    return result;
}

void* __fastcall LooseFileHook::HookPack2LoadFile(LoaderAdaptor* rcx, RemedyString* filepath, uint64_t* r8, void* r9) {
    auto& self = GetLooseFileHook();
    InFlightGuard g(self.in_flight_);
    self.last_pack2_.store(rcx, std::memory_order_release);
    return self.orig_pack2_load_(rcx, filepath, r8, r9);
}

bool __fastcall LooseFileHook::HookFsShouldLoadFile(LoaderAdaptor* rcx, RemedyString* filepath, uint64_t r8, void* r9) {
    auto& self = GetLooseFileHook();
    InFlightGuard g(self.in_flight_);
    self.last_fs_.store(rcx, std::memory_order_release);
    return self.orig_fs_should_load_(rcx, filepath, r8, r9);
}

bool __fastcall LooseFileHook::HookHotloadShouldLoadFile(LoaderAdaptor* rcx, RemedyString* filepath, void* r8, void* r9) {
    auto& self = GetLooseFileHook();
    InFlightGuard g(self.in_flight_);
    return self.orig_hotload_should_load_(rcx, filepath, r8, r9);
}

}  // namespace aw2::core
