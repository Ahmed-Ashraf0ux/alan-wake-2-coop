#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <windows.h>
#include <shlobj.h>
#include <knownfolders.h>
#include <objbase.h>

#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include <MinHook.h>
#include <coopbridge/server.h>
#include <hotreload/loader_host.h>
#include <nlohmann/json.hpp>

#include "common/loader_context.h"
#include "common/offsets_2026_2_3_0.hpp"

namespace fs = std::filesystem;

extern "C" {
void* g_real_xinput_fns[14] = {};
}

static const char* kXInputNamedExports[7] = {
    "XInputGetState",
    "XInputSetState",
    "XInputGetCapabilities",
    "XInputEnable",
    "XInputGetBatteryInformation",
    "XInputGetKeystroke",
    "XInputGetAudioDeviceIds",
};

static const WORD kXInputOrdinalExports[7] = {
    100, 101, 102, 103, 104, 108, 109,
};

static INIT_ONCE g_xinput_once = INIT_ONCE_STATIC_INIT;
static HMODULE g_real_xinput_mod = nullptr;

static BOOL CALLBACK InitRealXInputCallback(PINIT_ONCE, PVOID, PVOID*) {
    wchar_t sysdir[MAX_PATH]{};
    UINT n = GetSystemDirectoryW(sysdir, MAX_PATH);
    if (n > 0 && n < MAX_PATH - 20) {
        wcscat_s(sysdir, L"\\XInput1_4.dll");
        g_real_xinput_mod = LoadLibraryW(sysdir);
        if (g_real_xinput_mod) {
            for (int i = 0; i < 7; ++i) {
                g_real_xinput_fns[i] = reinterpret_cast<void*>(
                    GetProcAddress(g_real_xinput_mod, kXInputNamedExports[i]));
            }
            for (int i = 0; i < 7; ++i) {
                g_real_xinput_fns[7 + i] = reinterpret_cast<void*>(
                    GetProcAddress(g_real_xinput_mod, MAKEINTRESOURCEA(kXInputOrdinalExports[i])));
            }
        }
    }
    return TRUE;
}

extern "C" void EnsureRealXInputDll() {
    InitOnceExecuteOnce(&g_xinput_once, InitRealXInputCallback, nullptr, nullptr);
}

namespace {

HMODULE g_self_mod = nullptr;
uintptr_t g_exe_base = 0;
bool g_is_target_process = false;

Aw2LoaderContext g_ctx{};
std::mutex g_log_mu;
FILE* g_log_file = nullptr;
std::string g_log_path;

std::mutex g_bridge_cb_mu;
Aw2CoreBridgeCallbacks g_core_cb{};
bool g_has_core_cb = false;

// Heap-allocated and intentionally never deleted at process exit so static destructors never join threads under loader lock.
coopbridge::Server* g_bridge_server = nullptr;
hotreload::CoreHost* g_core_host = nullptr;

std::atomic<bool> g_early_init_done{false};

// Originals for hooks
using CreateMutexAFn = HANDLE(WINAPI*)(LPSECURITY_ATTRIBUTES, BOOL, LPCSTR);
using CreateMutexWFn = HANDLE(WINAPI*)(LPSECURITY_ATTRIBUTES, BOOL, LPCWSTR);
using SHGetFolderPathWFn = HRESULT(WINAPI*)(HWND, int, HANDLE, DWORD, LPWSTR);
using SHGetKnownFolderPathFn = HRESULT(WINAPI*)(REFKNOWNFOLDERID, DWORD, HANDLE, PWSTR*);
using GetCommandLineAFn = LPSTR(WINAPI*)();
using MainLoopTickFn = void(__fastcall*)(void*);

CreateMutexAFn g_orig_CreateMutexA = nullptr;
CreateMutexWFn g_orig_CreateMutexW = nullptr;
SHGetFolderPathWFn g_orig_SHGetFolderPathW = nullptr;
SHGetKnownFolderPathFn g_orig_SHGetKnownFolderPath = nullptr;
GetCommandLineAFn g_orig_GetCommandLineA = nullptr;
MainLoopTickFn g_orig_MainLoopTick = nullptr;

// Buffer early messages produced before FILE* logging opens outside loader lock
std::vector<std::string> g_early_logs;

void LogMsg(const char* msg) {
    if (!msg) return;
    std::lock_guard<std::mutex> lk(g_log_mu);
    if (!g_log_file) {
        if (g_early_logs.size() < 256) g_early_logs.emplace_back(msg);
        OutputDebugStringA("[aw2-loader] ");
        OutputDebugStringA(msg);
        OutputDebugStringA("\n");
        return;
    }
    std::fprintf(g_log_file, "[tid=%lu] %s\n", static_cast<unsigned long>(GetCurrentThreadId()), msg);
    std::fflush(g_log_file);
}

void LogFmt(const char* fmt, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    LogMsg(buf);
}

void OpenLogFile() {
    std::lock_guard<std::mutex> lk(g_log_mu);
    if (g_log_file || g_log_path.empty()) return;
    fs::create_directories(fs::path(g_log_path).parent_path());
    g_log_file = std::fopen(g_log_path.c_str(), "w");
    if (g_log_file) {
        for (const auto& s : g_early_logs) {
            std::fprintf(g_log_file, "[early] %s\n", s.c_str());
        }
        g_early_logs.clear();
        std::fflush(g_log_file);
    }
}

void PushBridgeEvent(const char* event_type, const char* json_data_or_null) {
    if (!g_bridge_server || !event_type) return;
    coopbridge::json::Value data;
    if (json_data_or_null && json_data_or_null[0]) {
        std::string err;
        coopbridge::json::Value parsed;
        if (coopbridge::json::parse(json_data_or_null, parsed, err)) {
            data = std::move(parsed);
        } else {
            data = coopbridge::json::Value(json_data_or_null);
        }
    }
    g_bridge_server->PushEvent(event_type, data);
}

void SetCoreBridgeCallbacks(const Aw2CoreBridgeCallbacks* cb) {
    std::lock_guard<std::mutex> lk(g_bridge_cb_mu);
    if (!cb || cb->size < sizeof(Aw2CoreBridgeCallbacks)) {
        std::memset(&g_core_cb, 0, sizeof(g_core_cb));
        g_has_core_cb = false;
        return;
    }
    g_core_cb = *cb;
    g_has_core_cb = true;
}

std::string WideToUtf8(const wchar_t* ws) {
    if (!ws || !ws[0]) return {};
    int len = WideCharToMultiByte(CP_UTF8, 0, ws, -1, nullptr, 0, nullptr, nullptr);
    if (len <= 1) return {};
    std::string out(static_cast<size_t>(len - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, ws, -1, out.data(), len, nullptr, nullptr);
    return out;
}

std::wstring Utf8ToWide(const char* s) {
    if (!s || !s[0]) return {};
    int len = MultiByteToWideChar(CP_UTF8, 0, s, -1, nullptr, 0);
    if (len <= 1) return {};
    std::wstring out(static_cast<size_t>(len - 1), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s, -1, out.data(), len);
    return out;
}

bool EnsureDirRecursiveW(const std::wstring& dir) {
    if (dir.empty()) return false;
    int rc = SHCreateDirectoryExW(nullptr, dir.c_str(), nullptr);
    return rc == ERROR_SUCCESS || rc == ERROR_ALREADY_EXISTS || rc == ERROR_FILE_EXISTS;
}

bool MapCsidlToInstanceDir(int csidl, std::wstring& outPath, bool& outCreate) {
    if (!g_ctx.appdata_isolated || g_ctx.instance_dir[0] == '\0') return false;
    outCreate = (csidl & CSIDL_FLAG_CREATE) != 0;
    const int baseId = csidl & 0xFF;
    const char* sub = nullptr;
    switch (baseId) {
        case CSIDL_LOCAL_APPDATA:    sub = "appdata_local"; break;
        case CSIDL_APPDATA:          sub = "appdata_roaming"; break;
        case CSIDL_PERSONAL:         sub = "documents"; break;
        case CSIDL_COMMON_DOCUMENTS: sub = "public_docs"; break;
        default: return false;
    }
    std::string combined = std::string(g_ctx.instance_dir) + "\\" + sub;
    outPath = Utf8ToWide(combined.c_str());
    return !outPath.empty();
}

std::string RewriteMutexNameA(const char* name) {
    if (!name || !name[0]) return {};
    std::string s(name);
    const std::string suffix = "_aw2slot_" + std::to_string(g_ctx.slot_index);
    if (s.size() >= suffix.size() && s.compare(s.size() - suffix.size(), suffix.size(), suffix) == 0) {
        return s;
    }
    if (_strnicmp(name, "Global\\", 7) == 0) {
        return "Global\\" + s.substr(7) + suffix;
    }
    if (_strnicmp(name, "Local\\", 6) == 0) {
        return "Local\\" + s.substr(6) + suffix;
    }
    return s + suffix;
}

std::wstring RewriteMutexNameW(const wchar_t* name) {
    if (!name || !name[0]) return {};
    std::wstring s(name);
    const std::wstring suffix = L"_aw2slot_" + std::to_wstring(g_ctx.slot_index);
    if (s.size() >= suffix.size() && s.compare(s.size() - suffix.size(), suffix.size(), suffix) == 0) {
        return s;
    }
    if (_wcsnicmp(name, L"Global\\", 7) == 0) {
        return L"Global\\" + s.substr(7) + suffix;
    }
    if (_wcsnicmp(name, L"Local\\", 6) == 0) {
        return L"Local\\" + s.substr(6) + suffix;
    }
    return s + suffix;
}

HANDLE WINAPI HookCreateMutexA(LPSECURITY_ATTRIBUTES attrs, BOOL initialOwner, LPCSTR lpName) {
    CreateMutexAFn orig = g_orig_CreateMutexA ? g_orig_CreateMutexA : &::CreateMutexA;
    if (g_ctx.mutex_isolated && lpName && lpName[0]) {
        std::string renamed = RewriteMutexNameA(lpName);
        ++g_ctx.mutex_redirect_count;
        LogFmt("CreateMutexA redirected: '%s' -> '%s'", lpName, renamed.c_str());
        return orig(attrs, initialOwner, renamed.c_str());
    }
    return orig(attrs, initialOwner, lpName);
}

HANDLE WINAPI HookCreateMutexW(LPSECURITY_ATTRIBUTES attrs, BOOL initialOwner, LPCWSTR lpName) {
    CreateMutexWFn orig = g_orig_CreateMutexW ? g_orig_CreateMutexW : &::CreateMutexW;
    if (g_ctx.mutex_isolated && lpName && lpName[0]) {
        std::wstring renamed = RewriteMutexNameW(lpName);
        ++g_ctx.mutex_redirect_count;
        LogFmt("CreateMutexW redirected: '%s' -> '%s'", WideToUtf8(lpName).c_str(), WideToUtf8(renamed.c_str()).c_str());
        return orig(attrs, initialOwner, renamed.c_str());
    }
    return orig(attrs, initialOwner, lpName);
}

HRESULT WINAPI HookSHGetFolderPathW(HWND hwnd, int csidl, HANDLE hToken, DWORD dwFlags, LPWSTR pszPath) {
    std::wstring redir;
    bool createFlag = false;
    if (pszPath && MapCsidlToInstanceDir(csidl, redir, createFlag)) {
        if (redir.size() < MAX_PATH) {
            EnsureDirRecursiveW(redir);
            wcsncpy_s(pszPath, MAX_PATH, redir.c_str(), _TRUNCATE);
            ++g_ctx.appdata_redirect_count;
            LogFmt("SHGetFolderPathW(csidl=0x%X) -> %s", csidl, WideToUtf8(redir.c_str()).c_str());
            return S_OK;
        }
    }
    SHGetFolderPathWFn orig = g_orig_SHGetFolderPathW ? g_orig_SHGetFolderPathW : &::SHGetFolderPathW;
    return orig(hwnd, csidl, hToken, dwFlags, pszPath);
}

HRESULT WINAPI HookSHGetKnownFolderPath(REFKNOWNFOLDERID rfid, DWORD dwFlags, HANDLE hToken, PWSTR* ppszPath) {
    if (g_ctx.appdata_isolated && ppszPath && g_ctx.instance_dir[0] != '\0') {
        const char* sub = nullptr;
        if (IsEqualGUID(rfid, FOLDERID_LocalAppData)) sub = "appdata_local";
        else if (IsEqualGUID(rfid, FOLDERID_RoamingAppData)) sub = "appdata_roaming";
        else if (IsEqualGUID(rfid, FOLDERID_Documents)) sub = "documents";
        else if (IsEqualGUID(rfid, FOLDERID_PublicDocuments)) sub = "public_docs";

        if (sub) {
            std::wstring wpath = Utf8ToWide((std::string(g_ctx.instance_dir) + "\\" + sub).c_str());
            EnsureDirRecursiveW(wpath);
            size_t bytes = (wpath.size() + 1) * sizeof(wchar_t);
            PWSTR mem = static_cast<PWSTR>(CoTaskMemAlloc(bytes));
            if (!mem) return E_OUTOFMEMORY;
            std::memcpy(mem, wpath.c_str(), bytes);
            *ppszPath = mem;
            ++g_ctx.appdata_redirect_count;
            LogFmt("SHGetKnownFolderPath -> %s", WideToUtf8(wpath.c_str()).c_str());
            return S_OK;
        }
    }
    SHGetKnownFolderPathFn orig = g_orig_SHGetKnownFolderPath ? g_orig_SHGetKnownFolderPath : &::SHGetKnownFolderPath;
    return orig(rfid, dwFlags, hToken, ppszPath);
}

// Safely overwrite an IAT slot in an already-loaded module (loader-lock safe).
bool PatchModuleIat(HMODULE mod, const char* importDll, const char* funcName, void* hookFn, void** outOrig) {
    if (!mod) return false;
    auto base = reinterpret_cast<uintptr_t>(mod);
    auto* dos = reinterpret_cast<IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return false;
    auto* nt = reinterpret_cast<IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return false;
    auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!dir.VirtualAddress || !dir.Size) return false;

    auto* desc = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR*>(base + dir.VirtualAddress);
    for (; desc->Name; ++desc) {
        const char* dll = reinterpret_cast<const char*>(base + desc->Name);
        if (_stricmp(dll, importDll) != 0) continue;
        auto* origThunk = reinterpret_cast<IMAGE_THUNK_DATA64*>(
            base + (desc->OriginalFirstThunk ? desc->OriginalFirstThunk : desc->FirstThunk));
        auto* iatThunk = reinterpret_cast<IMAGE_THUNK_DATA64*>(base + desc->FirstThunk);
        for (; origThunk->u1.AddressOfData; ++origThunk, ++iatThunk) {
            if (IMAGE_SNAP_BY_ORDINAL64(origThunk->u1.Ordinal)) continue;
            auto* ibn = reinterpret_cast<IMAGE_IMPORT_BY_NAME*>(base + origThunk->u1.AddressOfData);
            if (std::strcmp(ibn->Name, funcName) == 0) {
                if (outOrig && !*outOrig) {
                    *outOrig = reinterpret_cast<void*>(iatThunk->u1.Function);
                }
                DWORD oldProt = 0;
                if (VirtualProtect(&iatThunk->u1.Function, sizeof(void*), PAGE_READWRITE, &oldProt)) {
                    iatThunk->u1.Function = reinterpret_cast<ULONGLONG>(hookFn);
                    VirtualProtect(&iatThunk->u1.Function, sizeof(void*), oldProt, &oldProt);
                    return true;
                }
            }
        }
    }
    return false;
}

bool ApplyInMemoryCmdLinePatch(uintptr_t exeBase) {
    auto* slot2 = reinterpret_cast<uintptr_t*>(exeBase + aw2::offsets::kCmdLinePredSlot2);
    const uintptr_t expectedOrig = exeBase + aw2::offsets::kCmdLinePredOrigTarget;
    const uintptr_t retTrueAddr = exeBase + aw2::offsets::kRetTrueGadget;
    if (*slot2 == retTrueAddr) {
        return true;
    }
    if (*slot2 != expectedOrig) {
        LogFmt("CmdLine vtable[2] mismatch: got 0x%llX expected 0x%llX",
               static_cast<unsigned long long>(*slot2),
               static_cast<unsigned long long>(expectedOrig));
        return false;
    }
    DWORD oldProt = 0;
    if (!VirtualProtect(slot2, sizeof(uintptr_t), PAGE_READWRITE, &oldProt)) {
        LogFmt("VirtualProtect failed on CmdLine vtable[2] (err=%lu)", GetLastError());
        return false;
    }
    *slot2 = retTrueAddr;
    VirtualProtect(slot2, sizeof(uintptr_t), oldProt, &oldProt);
    LogFmt("Patched CmdLine vtable[2] @ 0x%llX -> 0x%llX (mov al,1; ret)",
           static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(slot2)),
           static_cast<unsigned long long>(retTrueAddr));
    return true;
}

class Aw2BridgeAdapter final : public coopbridge::Adapter {
public:
    coopbridge::Capabilities capabilities() const override {
        coopbridge::Capabilities c;
        c.exec = true;
        c.eval = true;
        c.state = true;
        return c;
    }

    coopbridge::ExecResult Exec(const std::string& line, const std::string& ref) override {
        const uint32_t curTid = static_cast<uint32_t>(GetCurrentThreadId());
        if (line.rfind("loader.", 0) == 0) {
            uint32_t reportedTid = g_ctx.mut_wrong_thread_id ? (curTid + 1) : curTid;
            nlohmann::json j = {
                {"cmd", line},
                {"exec_thread_id", reportedTid},
                {"main_thread_id", g_ctx.main_thread_id},
                {"on_main_thread", reportedTid == g_ctx.main_thread_id},
                {"loader_frame_count", g_ctx.loader_frame_count},
                {"cmdline_patched", g_ctx.cmdline_patched != 0},
                {"appdata_isolated", g_ctx.appdata_isolated != 0},
                {"mutex_isolated", g_ctx.mutex_isolated != 0},
                {"appdata_redirect_count", g_ctx.appdata_redirect_count},
                {"mutex_redirect_count", g_ctx.mutex_redirect_count},
            };
            return {true, j.dump()};
        }

        Aw2CoreBridgeCallbacks cb{};
        bool hasCb = false;
        {
            std::lock_guard<std::mutex> lk(g_bridge_cb_mu);
            if (g_has_core_cb) {
                cb = g_core_cb;
                hasCb = true;
            }
        }
        if (!hasCb || !cb.exec) {
            throw coopbridge::Error(-32010, "aw2_coop_core is not loaded yet");
        }
        int ok = 0;
        char outBuf[32768]{};
        char errBuf[1024]{};
        if (!cb.exec(line.c_str(), ref.c_str(), &ok, outBuf, sizeof(outBuf), errBuf, sizeof(errBuf))) {
            throw coopbridge::Error(-32011, errBuf[0] ? errBuf : "core exec failed");
        }
        return {ok != 0, std::string(outBuf)};
    }

    coopbridge::json::Value Eval(const std::string& expr, const std::string& ref) override {
        Aw2CoreBridgeCallbacks cb{};
        bool hasCb = false;
        {
            std::lock_guard<std::mutex> lk(g_bridge_cb_mu);
            if (g_has_core_cb) {
                cb = g_core_cb;
                hasCb = true;
            }
        }
        if (!hasCb || !cb.eval) {
            throw coopbridge::Error(-32010, "aw2_coop_core is not loaded yet");
        }
        char outBuf[8192]{};
        char errBuf[1024]{};
        if (!cb.eval(expr.c_str(), ref.c_str(), outBuf, sizeof(outBuf), errBuf, sizeof(errBuf))) {
            throw coopbridge::Error(-32011, errBuf[0] ? errBuf : "core eval failed");
        }
        coopbridge::json::Value parsed;
        std::string parseErr;
        if (!coopbridge::json::parse(outBuf, parsed, parseErr)) {
            throw coopbridge::Error(-32012, "invalid JSON from core eval: " + parseErr);
        }
        return parsed;
    }

    coopbridge::json::Value State(const std::vector<std::string>& sections) override {
        nlohmann::json root = {
            {"loader", {
                {"slot", g_ctx.slot_index},
                {"exe_base", g_ctx.exe_base},
                {"main_thread_id", g_ctx.main_thread_id},
                {"loader_frame_count", g_ctx.loader_frame_count},
                {"build_verified", g_ctx.build_verified != 0},
                {"cmdline_patched", g_ctx.cmdline_patched != 0},
                {"appdata_isolated", g_ctx.appdata_isolated != 0},
                {"mutex_isolated", g_ctx.mutex_isolated != 0},
                {"appdata_redirect_count", g_ctx.appdata_redirect_count},
                {"mutex_redirect_count", g_ctx.mutex_redirect_count},
                {"instance_dir", g_ctx.instance_dir},
                {"redirected_appdata_local", g_ctx.redirected_appdata_local},
                {"hotreload_generation", g_core_host ? g_core_host->generation() : 0},
                {"hotreload_count", g_core_host ? g_core_host->reloadCount() : 0},
                {"core_loaded", g_core_host ? g_core_host->loaded() : false},
                {"core_build_id", g_core_host ? g_core_host->coreBuildId() : ""},
            }},
        };

        std::string csv;
        for (size_t i = 0; i < sections.size(); ++i) {
            if (i) csv += ',';
            csv += sections[i];
        }

        Aw2CoreBridgeCallbacks cb{};
        bool hasCb = false;
        {
            std::lock_guard<std::mutex> lk(g_bridge_cb_mu);
            if (g_has_core_cb) {
                cb = g_core_cb;
                hasCb = true;
            }
        }
        if (hasCb && cb.state) {
            char outBuf[32768]{};
            char errBuf[1024]{};
            if (cb.state(csv.c_str(), outBuf, sizeof(outBuf), errBuf, sizeof(errBuf))) {
                try {
                    root["core"] = nlohmann::json::parse(outBuf);
                } catch (...) {
                    root["core_raw"] = std::string(outBuf);
                }
            } else {
                root["core_error"] = std::string(errBuf);
            }
        }

        coopbridge::json::Value parsed;
        std::string parseErr;
        const std::string dumped = root.dump();
        if (!coopbridge::json::parse(dumped, parsed, parseErr)) {
            throw coopbridge::Error(-32012, "state JSON parse error: " + parseErr);
        }
        return parsed;
    }
};

Aw2BridgeAdapter g_bridge_adapter;

void __fastcall HookMainLoopTick(void* rcx) {
    g_ctx.main_thread_id = static_cast<uint32_t>(GetCurrentThreadId());
    ++g_ctx.loader_frame_count;

    if (g_orig_MainLoopTick) {
        g_orig_MainLoopTick(rcx);
    }
    if (g_bridge_server) {
        if (g_ctx.loader_frame_count == 5) {
            g_bridge_server->SetReady(true);
            g_bridge_server->PushEvent("game.main_loop_ready");
        }
        g_bridge_server->Pump();
    }
    if (g_core_host) {
        g_core_host->OnFrame();
    }
}

void InitPostLoaderLockOnce() {
    if (g_early_init_done.exchange(true)) return;
    EnsureRealXInputDll();
    OpenLogFile();
    g_ctx.main_thread_id = static_cast<uint32_t>(GetCurrentThreadId());
    LogFmt("Post-loader-lock init starting on tid=%lu", static_cast<unsigned long>(g_ctx.main_thread_id));

    // Also patch IAT of EOSSDK / dxgi / d3d12 if loaded
    for (const wchar_t* modName : {L"EOSSDK-Win64-Shipping.dll", L"dxgi.dll", L"d3d12.dll"}) {
        HMODULE m = GetModuleHandleW(modName);
        if (m) {
            PatchModuleIat(m, "SHELL32.dll", "SHGetFolderPathW", reinterpret_cast<void*>(&HookSHGetFolderPathW), nullptr);
            PatchModuleIat(m, "KERNEL32.dll", "CreateMutexA", reinterpret_cast<void*>(&HookCreateMutexA), nullptr);
            PatchModuleIat(m, "KERNEL32.dll", "CreateMutexW", reinterpret_cast<void*>(&HookCreateMutexW), nullptr);
        }
    }

    MH_STATUS mhInit = MH_Initialize();
    LogFmt("MH_Initialize -> %d", static_cast<int>(mhInit));

    // Hook SHGetKnownFolderPath & CreateMutex* globally via MinHook as defense in depth
    HMODULE shell32 = GetModuleHandleW(L"SHELL32.dll");
    if (shell32) {
        if (auto pKnown = reinterpret_cast<void*>(GetProcAddress(shell32, "SHGetKnownFolderPath"))) {
            MH_CreateHook(pKnown, reinterpret_cast<void*>(&HookSHGetKnownFolderPath),
                          reinterpret_cast<void**>(&g_orig_SHGetKnownFolderPath));
            MH_EnableHook(pKnown);
        }
    }

    // Start RPC bridge server
    g_bridge_server = new coopbridge::Server();
    coopbridge::Options bopt;
    bopt.game = "AlanWake2";
    bopt.build = "2026.2.3.0-phase2";
    bopt.tcpHost = "127.0.0.1";
    char portEnv[32]{};
    if (GetEnvironmentVariableA("AW2_COOP_BRIDGE_PORT", portEnv, sizeof(portEnv)) > 0) {
        bopt.tcpPort = std::atoi(portEnv);
    } else {
        bopt.tcpPort = 0;  // ephemeral loopback port
    }
    if (g_ctx.instance_dir[0] != '\0') {
        bopt.endpointFile = std::string(g_ctx.instance_dir) + "\\bridge_endpoint.json";
    }
    if (!g_bridge_server->Start(bopt, g_bridge_adapter)) {
        LogFmt("ERROR: coopbridge::Server::Start failed: %s", g_bridge_server->lastError().c_str());
    } else {
        LogFmt("coopbridge listening on port %d (endpoint=%s)",
               g_bridge_server->tcpPort(), bopt.endpointFile.c_str());
    }

    // Start HotReload CoreHost and load aw2_coop_core.dll before GlobalFileSystem init
    wchar_t exePathW[MAX_PATH]{};
    GetModuleFileNameW(nullptr, exePathW, MAX_PATH);
    fs::path exeDir = fs::path(exePathW).parent_path();

    hotreload::HostEnv henv;
    char coreEnv[512]{};
    if (GetEnvironmentVariableA("AW2_COOP_CORE_PATH", coreEnv, sizeof(coreEnv)) > 0 && coreEnv[0]) {
        henv.corePath = coreEnv;
    } else {
        henv.corePath = (exeDir / "aw2_coop_core.dll").string();
    }
    henv.gameDir = exeDir.string() + "\\";
    if (g_ctx.instance_dir[0] != '\0') {
        henv.cacheDir = std::string(g_ctx.instance_dir) + "\\hotreload_cache";
        henv.logPath = henv.cacheDir + "\\hotreload.log";
    }
    henv.pipeName = "aw2_coop_reload_" + std::to_string(g_ctx.slot_index);
    henv.userContext = &g_ctx;

    g_core_host = new hotreload::CoreHost(henv);
    std::string hrErr;
    if (!g_core_host->Start(hrErr)) {
        LogFmt("ERROR: hotreload::CoreHost::Start failed: %s", hrErr.c_str());
    } else {
        LogFmt("hotreload CoreHost started (pipe=%s, loaded=%d, buildId=%s, err=%s)",
               henv.pipeName.c_str(),
               g_core_host->loaded() ? 1 : 0,
               g_core_host->coreBuildId().c_str(),
               g_core_host->lastError().c_str());
    }

    // Hook MainLoopTick (0x183E9C0) using MinHook
    if (g_ctx.build_verified) {
        void* tickTarget = reinterpret_cast<void*>(g_exe_base + aw2::offsets::kMainLoopTick);
        MH_STATUS s1 = MH_CreateHook(tickTarget, reinterpret_cast<void*>(&HookMainLoopTick),
                                     reinterpret_cast<void**>(&g_orig_MainLoopTick));
        MH_STATUS s2 = MH_EnableHook(tickTarget);
        LogFmt("Hooked MainLoopTick @ 0x%llX -> create=%d enable=%d",
               static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(tickTarget)),
               static_cast<int>(s1), static_cast<int>(s2));
    }
}

LPSTR WINAPI HookGetCommandLineA() {
    InitPostLoaderLockOnce();
    GetCommandLineAFn orig = g_orig_GetCommandLineA ? g_orig_GetCommandLineA : &::GetCommandLineA;
    return orig();
}

void SetupEarlyProcessAttach() {
    wchar_t exePath[MAX_PATH]{};
    GetModuleFileNameW(nullptr, exePath, MAX_PATH);
    std::wstring exeName = fs::path(exePath).filename().wstring();
    if (_wcsicmp(exeName.c_str(), L"AlanWake2.exe") != 0) {
        return;
    }
    g_is_target_process = true;
    g_exe_base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));

    std::memset(&g_ctx, 0, sizeof(g_ctx));
    g_ctx.abi_version = AW2_LOADER_CTX_ABI_VERSION;
    g_ctx.size = sizeof(Aw2LoaderContext);
    g_ctx.exe_base = g_exe_base;
    g_ctx.push_event = &PushBridgeEvent;
    g_ctx.set_core_bridge = &SetCoreBridgeCallbacks;
    g_ctx.log_msg = &LogMsg;

    char envBuf[512]{};
    if (GetEnvironmentVariableA("AW2_COOP_SLOT", envBuf, sizeof(envBuf)) > 0) {
        g_ctx.slot_index = static_cast<uint32_t>(std::strtoul(envBuf, nullptr, 10));
        g_ctx.mutex_isolated = 1;
    }
    if (GetEnvironmentVariableA("AW2_COOP_INSTANCE_DIR", envBuf, sizeof(envBuf)) > 0 && envBuf[0]) {
        std::snprintf(g_ctx.instance_dir, sizeof(g_ctx.instance_dir), "%s", envBuf);
        std::snprintf(g_ctx.redirected_appdata_local, sizeof(g_ctx.redirected_appdata_local),
                      "%s\\appdata_local", envBuf);
        g_ctx.appdata_isolated = 1;
        g_log_path = std::string(envBuf) + "\\loader.log";
    }
    if (GetEnvironmentVariableA("AW2_COOP_MUT_WRONG_THREAD_ID", envBuf, sizeof(envBuf)) > 0 && envBuf[0] == '1') {
        g_ctx.mut_wrong_thread_id = 1;
    }
    if (GetEnvironmentVariableA("AW2_COOP_MUT_SKIP_STATE_SAVE", envBuf, sizeof(envBuf)) > 0 && envBuf[0] == '1') {
        g_ctx.mut_skip_state_save = 1;
    }

    if (aw2::offsets::VerifyBuild2026_2_3_0(g_exe_base)) {
        g_ctx.build_verified = 1;
        g_ctx.cmdline_patched = ApplyInMemoryCmdLinePatch(g_exe_base) ? 1 : 0;
    } else {
        LogMsg("ERROR: AlanWake2.exe signature verification failed (not build 2026.2.3.0?)");
    }

    // Loader-lock-safe IAT hooks on AlanWake2.exe (no LoadLibrary, no threads)
    HMODULE exeMod = reinterpret_cast<HMODULE>(g_exe_base);
    PatchModuleIat(exeMod, "KERNEL32.dll", "CreateMutexA", reinterpret_cast<void*>(&HookCreateMutexA),
                   reinterpret_cast<void**>(&g_orig_CreateMutexA));
    PatchModuleIat(exeMod, "KERNEL32.dll", "CreateMutexW", reinterpret_cast<void*>(&HookCreateMutexW),
                   reinterpret_cast<void**>(&g_orig_CreateMutexW));
    PatchModuleIat(exeMod, "SHELL32.dll", "SHGetFolderPathW", reinterpret_cast<void*>(&HookSHGetFolderPathW),
                   reinterpret_cast<void**>(&g_orig_SHGetFolderPathW));
    PatchModuleIat(exeMod, "KERNEL32.dll", "GetCommandLineA", reinterpret_cast<void*>(&HookGetCommandLineA),
                   reinterpret_cast<void**>(&g_orig_GetCommandLineA));

    // EOSSDK is already mapped at DLL #30 before XInput1_4.dll (#51); patch its IAT right away too.
    if (HMODULE eosMod = GetModuleHandleW(L"EOSSDK-Win64-Shipping.dll")) {
        PatchModuleIat(eosMod, "SHELL32.dll", "SHGetFolderPathW", reinterpret_cast<void*>(&HookSHGetFolderPathW), nullptr);
    }

    LogFmt("DllMain early setup complete: build_verified=%u cmdline_patched=%u slot=%u appdata_isolated=%u",
           g_ctx.build_verified, g_ctx.cmdline_patched, g_ctx.slot_index, g_ctx.appdata_isolated);
}

}  // namespace

BOOL APIENTRY DllMain(HMODULE hModule, DWORD ul_reason_for_call, LPVOID) {
    if (ul_reason_for_call == DLL_PROCESS_ATTACH) {
        g_self_mod = hModule;
        DisableThreadLibraryCalls(hModule);
        SetupEarlyProcessAttach();
    }
    return TRUE;
}
