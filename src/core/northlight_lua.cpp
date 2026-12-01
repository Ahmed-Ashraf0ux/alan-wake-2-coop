#include "core/northlight_lua.hpp"

#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>

#include <hotreload/reload_state.h>
#include <nlohmann/json.hpp>

#include "common/offsets_2026_2_3_0.hpp"
#include "core/network_session.hpp"

namespace aw2::core {

namespace {

NorthlightLua* g_northlight_lua = new NorthlightLua();

constexpr int kLuaOk = 0;
constexpr int kLuaTNone = -1;
constexpr int kLuaTNil = 0;
constexpr int kLuaTBoolean = 1;
constexpr int kLuaTLightUserdata = 2;
constexpr int kLuaTNumber = 3;
constexpr int kLuaTVector = 4;
constexpr int kLuaTString = 5;
constexpr int kLuaTTable = 6;
constexpr int kLuaTFunction = 7;
constexpr int kLuaTUserdata = 8;
constexpr int kLuaTThread = 9;

struct InFlightGuard {
    std::atomic<uint32_t>& counter;
    explicit InFlightGuard(std::atomic<uint32_t>& c) : counter(c) {
        counter.fetch_add(1, std::memory_order_acq_rel);
    }
    ~InFlightGuard() {
        counter.fetch_sub(1, std::memory_order_acq_rel);
    }
    InFlightGuard(const InFlightGuard&) = delete;
    InFlightGuard& operator=(const InFlightGuard&) = delete;
};

struct SrwSharedLock {
    SRWLOCK& lock;
    explicit SrwSharedLock(SRWLOCK& l) : lock(l) { AcquireSRWLockShared(&lock); }
    ~SrwSharedLock() { ReleaseSRWLockShared(&lock); }
    SrwSharedLock(const SrwSharedLock&) = delete;
    SrwSharedLock& operator=(const SrwSharedLock&) = delete;
};

struct SrwExclusiveLock {
    SRWLOCK& lock;
    explicit SrwExclusiveLock(SRWLOCK& l) : lock(l) { AcquireSRWLockExclusive(&lock); }
    ~SrwExclusiveLock() { ReleaseSRWLockExclusive(&lock); }
    SrwExclusiveLock(const SrwExclusiveLock&) = delete;
    SrwExclusiveLock& operator=(const SrwExclusiveLock&) = delete;
};

struct alignas(8) NorthlightString256 {
    uint32_t cap_flags = 0x20000020u;
    uint32_t length = 0;
    union {
        char inline_buf[256];
        const char* heap_ptr;
    };

    NorthlightString256() { inline_buf[0] = '\0'; }

    std::string ToStdString() const {
        uint32_t b3 = (cap_flags >> 24) & 0xFFu;
        uint32_t inlineCap = (b3 < 0x80u) ? (b3 << 3) : ((b3 << 8) - 0x7C00u);
        uint32_t allocCap = (cap_flags & 0xFFFFFFu) << 3;
        const char* p = (allocCap > inlineCap) ? heap_ptr : inline_buf;
        if (!p || length == 0) return {};
        return std::string(p, length);
    }
};

struct NativeStringSlice {
    const char* ptr;
    uint64_t len;
};

bool IsReadableMemory(uintptr_t addr, size_t bytes) {
    if (addr < 0x10000u) return false;
    MEMORY_BASIC_INFORMATION mbi{};
    if (VirtualQuery(reinterpret_cast<const void*>(addr), &mbi, sizeof(mbi)) == 0) {
        return false;
    }
    if (mbi.State != MEM_COMMIT) return false;
    if ((mbi.Protect & PAGE_GUARD) || (mbi.Protect & PAGE_NOACCESS)) return false;
    constexpr DWORD kReadableMask =
        PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY |
        PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
    if ((mbi.Protect & kReadableMask) == 0) return false;
    const uintptr_t regionEnd = reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
    return addr + bytes <= regionEnd;
}

bool SafeReadPtrSeh(uintptr_t addr, uintptr_t& out) {
    if (!IsReadableMemory(addr, sizeof(uintptr_t))) return false;
    __try {
        out = *reinterpret_cast<const uintptr_t*>(addr);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool SafeReadU64Seh(uintptr_t addr, uint64_t& out) {
    if (!IsReadableMemory(addr, sizeof(uint64_t))) return false;
    __try {
        out = *reinterpret_cast<const uint64_t*>(addr);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool SafeReadDoubleSeh(uintptr_t addr, double& out) {
    if (!IsReadableMemory(addr, sizeof(double))) return false;
    __try {
        out = *reinterpret_cast<const double*>(addr);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool SafeReadVec4Seh(uintptr_t addr, float out[4]) {
    if (!IsReadableMemory(addr, 16)) return false;
    __try {
        const float* p = reinterpret_cast<const float*>(addr);
        out[0] = p[0];
        out[1] = p[1];
        out[2] = p[2];
        out[3] = p[3];
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool SafeReadU8Seh(uintptr_t addr, uint8_t& out) {
    if (!IsReadableMemory(addr, 1)) return false;
    __try {
        out = *reinterpret_cast<const uint8_t*>(addr);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool SafeWriteU8Seh(uintptr_t addr, uint8_t val) {
    if (addr < 0x10000u) return false;
    MEMORY_BASIC_INFORMATION mbi{};
    if (VirtualQuery(reinterpret_cast<const void*>(addr), &mbi, sizeof(mbi)) == 0) return false;
    if (mbi.State != MEM_COMMIT) return false;
    if ((mbi.Protect & PAGE_GUARD) || (mbi.Protect & PAGE_NOACCESS)) return false;
    constexpr DWORD kWritableMask = PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
    if ((mbi.Protect & kWritableMask) == 0) return false;
    __try {
        *reinterpret_cast<uint8_t*>(addr) = val;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool SafeReadU16Seh(uintptr_t addr, uint16_t& out) {
    if (!IsReadableMemory(addr, sizeof(uint16_t))) return false;
    __try {
        out = *reinterpret_cast<const uint16_t*>(addr);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool SafeReadI32Seh(uintptr_t addr, int32_t& out) {
    if (!IsReadableMemory(addr, sizeof(int32_t))) return false;
    __try {
        out = *reinterpret_cast<const int32_t*>(addr);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool ReadInGameControllerActive(uintptr_t exeBase) {
    if (exeBase == 0) return false;
    uintptr_t app = 0;
    if (!SafeReadPtrSeh(exeBase + aw2::offsets::kProgramFlowServerPtr, app) || app == 0) {
        return false;
    }
    uint8_t active = 0;
    return SafeReadU8Seh(app + aw2::offsets::kInGameCtrlActiveOff, active) && active != 0;
}

uintptr_t ResolveMainMenuCmdPtr(uintptr_t exeBase, uintptr_t ecsWorld) {
    if (exeBase == 0 || ecsWorld == 0) return 0;
    uintptr_t singletons = 0;
    if (!SafeReadPtrSeh(ecsWorld + aw2::offsets::kEcsWorldSingletonsOff, singletons) || singletons == 0) {
        return 0;
    }
    uint16_t idx = 0;
    if (!SafeReadU16Seh(exeBase + aw2::offsets::kMainMenuCmdSingletonIdx, idx)) {
        return 0;
    }
    uintptr_t cmd = 0;
    if (!SafeReadPtrSeh(singletons + static_cast<uintptr_t>(idx) * sizeof(uintptr_t), cmd)) {
        return 0;
    }
    return IsReadableMemory(cmd, 0x1A8) ? cmd : 0;
}

std::string EscapeLuauStringLiteral(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 4);
    for (unsigned char c : s) {
        if (c == '\\') out += "\\\\";
        else if (c == '"') out += "\\\"";
        else if (c == '\n') out += "\\n";
        else if (c == '\r') out += "\\r";
        else if (c >= 0x20) out.push_back(static_cast<char>(c));
    }
    return out;
}

bool SafeReadSliceSeh(uintptr_t sliceAddr, char* buf, size_t cap) {
    if (!IsReadableMemory(sliceAddr, sizeof(NativeStringSlice))) return false;
    const char* strPtr = nullptr;
    uint64_t len = 0;
    __try {
        const auto* s = reinterpret_cast<const NativeStringSlice*>(sliceAddr);
        strPtr = s->ptr;
        len = s->len;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
    if (!strPtr || len == 0) {
        buf[0] = '\0';
        return true;
    }
    size_t copyLen = static_cast<size_t>(len);
    if (copyLen >= cap) copyLen = cap - 1;
    if (!IsReadableMemory(reinterpret_cast<uintptr_t>(strPtr), copyLen)) return false;
    __try {
        std::memcpy(buf, strPtr, copyLen);
        buf[copyLen] = '\0';
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool ValidateLuaStatePointer(uintptr_t luaState) {
    if (!IsReadableMemory(luaState, 0x80)) return false;
    uintptr_t top = 0;
    uintptr_t base = 0;
    uintptr_t globalState = 0;
    if (!SafeReadPtrSeh(luaState + 0x08, top)) return false;
    if (!SafeReadPtrSeh(luaState + 0x10, base)) return false;
    if (!SafeReadPtrSeh(luaState + 0x18, globalState)) return false;
    if (top < base || base == 0 || !IsReadableMemory(globalState, 0xB00)) return false;
    uintptr_t mainThread = 0;
    if (!SafeReadPtrSeh(globalState + 0xA70, mainThread)) return false;
    return mainThread != 0 && IsReadableMemory(mainThread, 0x80);
}

std::string SanitizeUtf8(const char* src, size_t len) {
    if (!src || len == 0) return {};
    std::string out;
    out.reserve(len);
    for (size_t i = 0; i < len; ++i) {
        unsigned char c = static_cast<unsigned char>(src[i]);
        if (c < 0x80) {
            if (c == '\0') break;
            out.push_back(static_cast<char>(c));
        } else if ((c & 0xE0) == 0xC0 && i + 1 < len && (static_cast<unsigned char>(src[i + 1]) & 0xC0) == 0x80) {
            out.push_back(src[i]);
            out.push_back(src[++i]);
        } else if ((c & 0xF0) == 0xE0 && i + 2 < len &&
                   (static_cast<unsigned char>(src[i + 1]) & 0xC0) == 0x80 &&
                   (static_cast<unsigned char>(src[i + 2]) & 0xC0) == 0x80) {
            out.push_back(src[i]);
            out.push_back(src[++i]);
            out.push_back(src[++i]);
        } else if ((c & 0xF8) == 0xF0 && i + 3 < len &&
                   (static_cast<unsigned char>(src[i + 1]) & 0xC0) == 0x80 &&
                   (static_cast<unsigned char>(src[i + 2]) & 0xC0) == 0x80 &&
                   (static_cast<unsigned char>(src[i + 3]) & 0xC0) == 0x80) {
            out.push_back(src[i]);
            out.push_back(src[++i]);
            out.push_back(src[++i]);
            out.push_back(src[++i]);
        } else {
            out.push_back('?');
        }
    }
    return out;
}

template <typename Fn>
Fn ExeFn(uintptr_t exeBase, uintptr_t rva) {
    return reinterpret_cast<Fn>(exeBase + rva);
}

using CompileAndLoadLuauFn = bool(__fastcall*)(void* L, const char* src, size_t srcLen, const char* chunkName, NorthlightString256* outErr, int env, uint64_t optAndDebugLevels);
using RStringAssignFn = void(__fastcall*)(void* self, const NativeStringSlice* slice, size_t off, size_t count);
using RStringDtorFn = void(__fastcall*)(void* self);
using StringHashFn = uint64_t(__fastcall*)(const char* str, size_t len);
using ResolveGameHealthCompFn = void*(__fastcall*)(void* outBuf32, uintptr_t ecsWorld, uintptr_t unusedR8, uint64_t entityHandle);
using LuaPcallFn = int(__fastcall*)(void* L, int nargs, int nresults, int errfunc);
using LuaGetTopFn = int(__fastcall*)(void* L);
using LuaSetTopFn = void(__fastcall*)(void* L, int idx);
using LuaTypeFn = int(__fastcall*)(void* L, int idx);
using LuaTypeNameFn = const char*(__fastcall*)(void* L, int t);
using LuaToBooleanFn = int(__fastcall*)(void* L, int idx);
using LuaToNumberXFn = double(__fastcall*)(void* L, int idx, int* isnum);
using LuaToLStringFn = const char*(__fastcall*)(void* L, int idx, size_t* len);
using LuaToVectorFn = const float*(__fastcall*)(void* L, int idx);
using LuaToPointerFn = const void*(__fastcall*)(void* L, int idx);
using LuaToLightUserdataFn = void*(__fastcall*)(void* L, int idx);
using LuaGetFieldFn = int(__fastcall*)(void* L, int idx, const char* k);
using LuaPushNilFn = void(__fastcall*)(void* L);
using LuaPushValueFn = void(__fastcall*)(void* L, int idx);
using LuaNextFn = int(__fastcall*)(void* L, int idx);
// lua_setfield is (L, idx, const char* k) -- verified by disassembly at
// 0x2118EA0 (reads edx=idx, r8=key and strlen's r8). A 2-argument call left
// the key register undefined and crashed the client mid-level-load.
using LuaSetFieldFn = void(__fastcall*)(void* L, int idx, const char* k);
using LuaPushLStringFn = const char*(__fastcall*)(void* L, const char* s, size_t len);
using LuaCheckStackFn = int(__fastcall*)(void* L, int sz);
using LuaCFunction = int(__fastcall*)(void* L);
struct LuaChildGuidArray {
    const uint64_t* ptr;
    uint32_t count;
};
using GuidMapFindFn = void(__fastcall*)(uintptr_t guidMap, uint64_t* outIdx, const uint64_t* pLuaGuid);
using ResolveEntityFlagsLuaFn = uint32_t*(__fastcall*)(void* L, const uint64_t* pLuaGuid);
using GetEntityChildrenLuaFn = const LuaChildGuidArray*(__fastcall*)(void* L, uint64_t luaGuid);
using HidePlayerMeshesImplFn = void(__fastcall*)(uint8_t hide, uint64_t ecsHandle, uint32_t mask, uintptr_t ecsWorld, uint8_t skipRoot);

struct LuaStackGuard {
    void* L = nullptr;
    int saved_top = 0;
    LuaSetTopFn set_top = nullptr;

    LuaStackGuard(uintptr_t exeBase, void* state) : L(state) {
        auto getTop = ExeFn<LuaGetTopFn>(exeBase, aw2::offsets::kLuaGetTop);
        set_top = ExeFn<LuaSetTopFn>(exeBase, aw2::offsets::kLuaSetTop);
        if (L && getTop) saved_top = getTop(L);
    }
    ~LuaStackGuard() {
        if (L && set_top) set_top(L, saved_top);
    }
    LuaStackGuard(const LuaStackGuard&) = delete;
    LuaStackGuard& operator=(const LuaStackGuard&) = delete;
};

struct ScopedLuaWorldContext {
    uintptr_t userdata = 0;
    uintptr_t local_ecs_world = 0;
    uintptr_t saved_0 = 0;
    uintptr_t saved_8 = 0;
    uintptr_t saved_10 = 0;
    uint64_t saved_20 = 0;
    bool bound = false;

    ScopedLuaWorldContext(void* L, uintptr_t ecsWorld, uintptr_t ctx8, uintptr_t globalFact)
        : local_ecs_world(ecsWorld) {
        if (!L || ecsWorld == 0) return;
        uintptr_t ud = 0;
        if (!SafeReadPtrSeh(reinterpret_cast<uintptr_t>(L) + 0x78, ud) || ud == 0) return;
        if (!IsReadableMemory(ud, 0x28)) return;
        if (!SafeReadPtrSeh(ud + 0x00, saved_0) ||
            !SafeReadPtrSeh(ud + 0x08, saved_8) ||
            !SafeReadPtrSeh(ud + 0x10, saved_10) ||
            !SafeReadU64Seh(ud + 0x20, saved_20)) {
            return;
        }
        // Only bind when outside an active ScriptSystem tick ([ud+0] == 0)
        if (saved_0 != 0) return;
        userdata = ud;
        *reinterpret_cast<uintptr_t*>(ud + 0x00) = reinterpret_cast<uintptr_t>(&local_ecs_world);
        *reinterpret_cast<uintptr_t*>(ud + 0x08) = ctx8;
        *reinterpret_cast<uintptr_t*>(ud + 0x10) = globalFact;
        *reinterpret_cast<uint64_t*>(ud + 0x20) = 0x100ULL;
        bound = true;
    }

    ~ScopedLuaWorldContext() {
        if (!bound || userdata == 0) return;
        *reinterpret_cast<uintptr_t*>(userdata + 0x00) = saved_0;
        *reinterpret_cast<uintptr_t*>(userdata + 0x08) = saved_8;
        *reinterpret_cast<uintptr_t*>(userdata + 0x10) = saved_10;
        *reinterpret_cast<uint64_t*>(userdata + 0x20) = saved_20;
    }

    ScopedLuaWorldContext(const ScopedLuaWorldContext&) = delete;
    ScopedLuaWorldContext& operator=(const ScopedLuaWorldContext&) = delete;
};

std::string HexPtr(const void* p) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "0x%llx", static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(p)));
    return buf;
}

nlohmann::json SanitizeFloatJson(float v) {
    if (!std::isfinite(v)) {
        if (std::isnan(v)) return "NaN";
        return (v > 0) ? "Inf" : "-Inf";
    }
    return v;
}

nlohmann::json LuaValueToJson(uintptr_t exeBase, void* L, int idx, int depth) {
    auto luaType = ExeFn<LuaTypeFn>(exeBase, aw2::offsets::kLuaType);
    auto luaTypeName = ExeFn<LuaTypeNameFn>(exeBase, aw2::offsets::kLuaTypeName);
    auto luaToBoolean = ExeFn<LuaToBooleanFn>(exeBase, aw2::offsets::kLuaToBoolean);
    auto luaToNumberX = ExeFn<LuaToNumberXFn>(exeBase, aw2::offsets::kLuaToNumberX);
    auto luaToLString = ExeFn<LuaToLStringFn>(exeBase, aw2::offsets::kLuaToLString);
    auto luaToVector = ExeFn<LuaToVectorFn>(exeBase, aw2::offsets::kLuaToVector);
    auto luaToPointer = ExeFn<LuaToPointerFn>(exeBase, aw2::offsets::kLuaToPointer);
    auto luaToLightUserdata = ExeFn<LuaToLightUserdataFn>(exeBase, aw2::offsets::kLuaToLightUserdata);
    auto luaGetTop = ExeFn<LuaGetTopFn>(exeBase, aw2::offsets::kLuaGetTop);
    auto luaSetTop = ExeFn<LuaSetTopFn>(exeBase, aw2::offsets::kLuaSetTop);
    auto luaPushNil = ExeFn<LuaPushNilFn>(exeBase, aw2::offsets::kLuaPushNil);
    auto luaNext = ExeFn<LuaNextFn>(exeBase, aw2::offsets::kLuaNext);
    auto luaCheckStack = ExeFn<LuaCheckStackFn>(exeBase, aw2::offsets::kLuaCheckStack);

    const int t = luaType(L, idx);
    switch (t) {
        case kLuaTNone:
        case kLuaTNil:
            return nullptr;
        case kLuaTBoolean:
            return luaToBoolean(L, idx) != 0;
        case kLuaTLightUserdata: {
            void* p = luaToLightUserdata(L, idx);
            return nlohmann::json{{"__type", "entity"}, {"ptr", HexPtr(p)}};
        }
        case kLuaTNumber: {
            int isNum = 0;
            double v = luaToNumberX(L, idx, &isNum);
            if (!std::isfinite(v)) {
                if (std::isnan(v)) return "NaN";
                return (v > 0.0) ? "Inf" : "-Inf";
            }
            return v;
        }
        case kLuaTVector: {
            const float* v = luaToVector(L, idx);
            if (!v) return nullptr;
            return nlohmann::json{
                {"__type", "vector"},
                {"x", SanitizeFloatJson(v[0])},
                {"y", SanitizeFloatJson(v[1])},
                {"z", SanitizeFloatJson(v[2])},
                {"w", SanitizeFloatJson(v[3])},
            };
        }
        case kLuaTString: {
            size_t len = 0;
            const char* s = luaToLString(L, idx, &len);
            return SanitizeUtf8(s, len);
        }
        case kLuaTTable: {
            const void* ptr = luaToPointer(L, idx);
            if (depth >= 5) {
                return nlohmann::json{{"__type", "table"}, {"ptr", HexPtr(ptr)}};
            }
            if (!luaCheckStack(L, 4)) {
                return nlohmann::json{{"__type", "table"}, {"ptr", HexPtr(ptr)}, {"truncated", true}};
            }
            int absIdx = idx;
            if (idx < 0 && idx > aw2::offsets::kLuaPseudoGlobalsIndex) {
                absIdx = luaGetTop(L) + idx + 1;
            }
            const int tableTop = luaGetTop(L);
            struct Entry {
                bool is_int = false;
                double num_key = 0.0;
                std::string key;
                nlohmann::json val;
            };
            std::vector<Entry> entries;
            bool allSequentialInt = true;
            int64_t expectedIdx = 1;
            bool truncated = false;

            luaPushNil(L);
            while (luaNext(L, absIdx) != 0) {
                // stack: -2 = key, -1 = value
                if (entries.size() >= 64) {
                    luaSetTop(L, tableTop);
                    truncated = true;
                    break;
                }
                Entry e;
                int kt = luaType(L, -2);
                if (kt == kLuaTString) {
                    allSequentialInt = false;
                    size_t klen = 0;
                    const char* ks = luaToLString(L, -2, &klen);
                    e.key = SanitizeUtf8(ks, klen);
                } else if (kt == kLuaTNumber) {
                    int isnum = 0;
                    double kv = luaToNumberX(L, -2, &isnum);
                    if (isnum && std::isfinite(kv) && std::floor(kv) == kv && kv == static_cast<double>(expectedIdx)) {
                        e.is_int = true;
                        e.num_key = kv;
                        ++expectedIdx;
                    } else {
                        allSequentialInt = false;
                    }
                    char kbuf[64];
                    std::snprintf(kbuf, sizeof(kbuf), "%.17g", kv);
                    e.key = kbuf;
                } else {
                    allSequentialInt = false;
                    const char* ktn = luaTypeName(L, kt);
                    char kbuf[96];
                    std::snprintf(kbuf, sizeof(kbuf), "<%s:%s>", ktn ? ktn : "?", HexPtr(luaToPointer(L, -2)).c_str());
                    e.key = kbuf;
                }
                e.val = LuaValueToJson(exeBase, L, -1, depth + 1);
                entries.push_back(std::move(e));
                luaSetTop(L, tableTop + 1); // keep key at top for next lua_next
            }
            luaSetTop(L, tableTop);

            if (!entries.empty() && allSequentialInt && !truncated) {
                nlohmann::json arr = nlohmann::json::array();
                for (auto& e : entries) arr.push_back(std::move(e.val));
                return arr;
            }
            nlohmann::json obj = nlohmann::json::object();
            for (auto& e : entries) {
                obj[e.key] = std::move(e.val);
            }
            if (truncated) obj["__truncated"] = true;
            return obj;
        }
        default: {
            const char* tn = luaTypeName(L, t);
            const void* ptr = luaToPointer(L, idx);
            return nlohmann::json{{"__type", tn ? tn : "unknown"}, {"ptr", HexPtr(ptr)}};
        }
    }
}

void InstallInlineHookSlot(
    uintptr_t exeBase,
    uintptr_t rva,
    void* detour,
    safetyhook::InlineHook& slot,
    const char* name,
    void (*logFn)(const char*)
) {
    auto created = safetyhook::InlineHook::create(
        reinterpret_cast<void*>(exeBase + rva),
        detour,
        safetyhook::InlineHook::Flags::StartDisabled
    );
    if (!created) {
        if (logFn) {
            char msg[160];
            std::snprintf(msg, sizeof(msg), "[aw2_core] NorthlightLua failed to hook %s @ RVA 0x%llx", name, static_cast<unsigned long long>(rva));
            logFn(msg);
        }
        return;
    }
    slot = std::move(*created);
}

void AppendRange(std::vector<std::pair<uintptr_t, uintptr_t>>& out, const safetyhook::InlineHook& hook) {
    if (!hook) return;
    const auto& tr = hook.trampoline();
    if (tr && tr.address() != 0 && tr.size() > 0) {
        out.emplace_back(tr.address(), tr.address() + tr.size());
    }
}

int EnableHookSlot(safetyhook::InlineHook& hook) {
    if (!hook || hook.enabled()) return hook && hook.enabled() ? 1 : 0;
    auto res = hook.enable();
    return res.has_value() ? 1 : 0;
}

int DisableHookSlot(safetyhook::InlineHook& hook) {
    if (!hook || !hook.enabled()) return 0;
    auto res = hook.disable();
    return res.has_value() ? 0 : 1; // 0 = disabled cleanly, 1 = failed to disable
}

// ---- hotreload state participant ----
bool SaveNorthlightReloadState(hotreload::Writer& w) {
    std::vector<TrackedLuaVm> vms;
    uintptr_t globalFact = 0;
    uint64_t evalCount = 0;
    uint64_t factWrites = 0;
    uint64_t levelEvents = 0;
    GetNorthlightLua().ExportReloadState(vms, globalFact, evalCount, factWrites, levelEvents);

    w.u32(static_cast<uint32_t>(vms.size()));
    for (const auto& vm : vms) {
        w.u64(static_cast<uint64_t>(vm.lua_state));
        w.u32(vm.thread_id);
        w.u32(vm.seq);
        w.u8(vm.alive);
    }
    w.u64(static_cast<uint64_t>(globalFact));
    w.u64(evalCount);
    w.u64(factWrites);
    w.u64(levelEvents);
    return true;
}

bool RestoreNorthlightReloadState(uint32_t savedVersion, hotreload::Reader& r) {
    if (savedVersion != 1) return false;
    uint32_t count = r.u32();
    if (!r.ok() || count > NorthlightLua::kMaxTrackedVms) return false;
    std::vector<TrackedLuaVm> vms;
    vms.reserve(count);
    for (uint32_t i = 0; i < count; ++i) {
        TrackedLuaVm vm;
        vm.lua_state = static_cast<uintptr_t>(r.u64());
        vm.thread_id = r.u32();
        vm.seq = r.u32();
        vm.alive = r.u8();
        if (!r.ok()) return false;
        if (vm.alive && !ValidateLuaStatePointer(vm.lua_state)) {
            vm.alive = 0;
        }
        vms.push_back(vm);
    }
    uintptr_t globalFact = static_cast<uintptr_t>(r.u64());
    uint64_t evalCount = r.u64();
    uint64_t factWrites = r.u64();
    uint64_t levelEvents = r.u64();
    if (!r.ok()) return false;
    if (globalFact && !IsReadableMemory(globalFact, 0x80)) {
        globalFact = 0;
    }
    GetNorthlightLua().ImportReloadState(vms, globalFact, evalCount, factWrites, levelEvents);
    return true;
}

void ShutdownNorthlightParticipant() {
    GetNorthlightLua().Uninstall();
}

void FreshNorthlightState() {
    GetNorthlightLua().ResetReloadState();
}

COOP_RELOAD_STATE(
    aw2_northlight_lua,
    "aw2_northlight_lua",
    1,
    60,
    nullptr,
    SaveNorthlightReloadState,
    RestoreNorthlightReloadState,
    nullptr,
    ShutdownNorthlightParticipant,
    FreshNorthlightState
);

}  // namespace

NorthlightLua& GetNorthlightLua() {
    return *g_northlight_lua;
}

bool NorthlightLua::Install(uintptr_t exeBase, uint32_t mainThreadId, void (*logFn)(const char*)) {
    exe_base_ = exeBase;
    main_thread_id_.store(mainThreadId, std::memory_order_relaxed);
    log_fn_ = logFn;

    offsets_verified_ = aw2::offsets::VerifyPhase3Offsets(exeBase);
    if (!offsets_verified_) {
        if (log_fn_) log_fn_("[aw2_core] VerifyPhase3Offsets FAILED; Phase 3 hooks skipped");
        return false;
    }

    InstallInlineHookSlot(exeBase, aw2::offsets::kCoreGameRegisterFn, &NorthlightLua::HookCoreGameRegister, coregame_hook_, "coregame_register", logFn);
    InstallInlineHookSlot(exeBase, aw2::offsets::kLuaClose, &NorthlightLua::HookLuaClose, lua_close_hook_, "lua_close", logFn);
    InstallInlineHookSlot(exeBase, aw2::offsets::kCreateScriptVM, &NorthlightLua::HookCreateScriptVM, create_vm_hook_, "CreateScriptVM", logFn);
    InstallInlineHookSlot(exeBase, aw2::offsets::kRegisterSystems, &NorthlightLua::HookRegisterSystems, register_systems_hook_, "nl_register_systems", logFn);
    InstallInlineHookSlot(exeBase, aw2::offsets::kLuaSetFact, &NorthlightLua::HookLuaSetFact, lua_set_fact_hook_, "LuaSetFact", logFn);
    InstallInlineHookSlot(exeBase, aw2::offsets::kSetFactBool, &NorthlightLua::HookSetFactBool, set_fact_bool_hook_, "SetFactBool", logFn);
    InstallInlineHookSlot(exeBase, aw2::offsets::kSetFactDouble, &NorthlightLua::HookSetFactDouble, set_fact_double_hook_, "SetFactDouble", logFn);
    InstallInlineHookSlot(exeBase, aw2::offsets::kSetFactString, &NorthlightLua::HookSetFactString, set_fact_string_hook_, "SetFactString", logFn);
    InstallInlineHookSlot(exeBase, aw2::offsets::kSetFactVector, &NorthlightLua::HookSetFactVector, set_fact_vector_hook_, "SetFactVector", logFn);
    InstallInlineHookSlot(exeBase, aw2::offsets::kLoadingLevelOnEnter, &NorthlightLua::HookLoadingLevelEnter, load_enter_hook_, "LoadingLevel::OnEnter", logFn);
    InstallInlineHookSlot(exeBase, aw2::offsets::kLoadingLevelOnExit, &NorthlightLua::HookLoadingLevelExit, load_exit_hook_, "LoadingLevel::OnExit", logFn);
    InstallInlineHookSlot(exeBase, aw2::offsets::kBfAvatarId, &NorthlightLua::HookBfAvatarId, avatar_id_hook_, "bf.avatar_id", logFn);
    InstallInlineHookSlot(exeBase, aw2::offsets::kNlLayerPreloadSU, &NorthlightLua::HookLayerPreloadStreamingUnit, layer_preload_su_hook_, "nl_layer_preload_streaming_unit", logFn);
    InstallInlineHookSlot(exeBase, aw2::offsets::kNlLayerLoadSU, &NorthlightLua::HookLayerLoadStreamingUnit, layer_load_su_hook_, "nl_layer_load_streaming_unit", logFn);
    InstallInlineHookSlot(exeBase, aw2::offsets::kNlLayerUnloadSU, &NorthlightLua::HookLayerUnloadStreamingUnit, layer_unload_su_hook_, "nl_layer_unload_streaming_unit", logFn);
    InstallInlineHookSlot(exeBase, aw2::offsets::kNlGameStartEpisode, &NorthlightLua::HookGameStartEpisode, start_episode_hook_, "nl_game_start_episode", logFn);

    if (!coregame_hook_ || !lua_close_hook_) {
        Uninstall();
        return false;
    }

    installed_.store(true, std::memory_order_release);
    SeedKnownFactDictionary();
    Resume();

    if (log_fn_) {
        char msg[160];
        std::snprintf(msg, sizeof(msg), "[aw2_core] NorthlightLua installed %d hooks cleanly (%u fact keys seeded)",
                      ActiveHookCount(), seeded_fact_keys_);
        log_fn_(msg);
    }
    return true;
}

bool NorthlightLua::IsOnMainThread() const {
    const uint32_t mainTid = main_thread_id_.load(std::memory_order_relaxed);
    return mainTid != 0 && static_cast<uint32_t>(GetCurrentThreadId()) == mainTid;
}

bool NorthlightLua::InGameControllerActive() const {
    return ReadInGameControllerActive(exe_base_);
}

bool NorthlightLua::DismissLoadingContinuePrompt() {
    if (exe_base_ == 0 || !offsets_verified_) return false;
    WorldHandles mw{};
    if (!ResolveWorldHandles(aw2::offsets::kGlobalMainWorldPtr, mw) || mw.ecs_world == 0) {
        return false;
    }
    uintptr_t singletons = 0;
    if (!SafeReadPtrSeh(mw.ecs_world + aw2::offsets::kEcsWorldSingletonsOff, singletons) || singletons == 0) {
        return false;
    }
    uint16_t idx = 0;
    if (!SafeReadU16Seh(exe_base_ + aw2::offsets::kLoadingContinueIdx, idx)) {
        return false;
    }
    uintptr_t singleton = 0;
    if (!SafeReadPtrSeh(singletons + static_cast<uintptr_t>(idx) * sizeof(uintptr_t), singleton) || singleton == 0) {
        return false;
    }
    return SafeWriteU8Seh(singleton + 0x8F0, 1u);
}

namespace {

bool ResolveEcsHandleFromGuidSeh(uintptr_t exeBase, uintptr_t guidMap, uint64_t luaGuid, uint64_t& outEcsHandle) {
    outEcsHandle = 0;
    if (exeBase == 0 || guidMap == 0 || luaGuid == 0) return false;
    auto findFn = ExeFn<GuidMapFindFn>(exeBase, aw2::offsets::kGuidMapFind);
    __try {
        const uint64_t v30 = *reinterpret_cast<const uint64_t*>(guidMap + 0x30);
        const uint64_t v38 = *reinterpret_cast<const uint64_t*>(guidMap + 0x38);
        const uint64_t cap = *reinterpret_cast<const uint64_t*>(guidMap + 0x40);
        uint64_t idxPair[4] = {cap, UINT64_MAX, 0, 0};
        if (v38 != v30) {
            uint64_t g = luaGuid;
            findFn(guidMap, idxPair, &g);
        }
        const uint64_t idx = idxPair[0];
        if (idx == UINT64_MAX || idx == cap) return false;
        const uintptr_t table = *reinterpret_cast<const uintptr_t*>(guidMap + 0x58);
        if (table == 0) return false;
        const uint64_t ecs = *reinterpret_cast<const uint64_t*>(table + (idx << 4) + 8);
        if (static_cast<uint32_t>(ecs) == 0xFFFFFFFFu) return false;
        outEcsHandle = ecs;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void UpdateEntityFlagsRecursiveSeh(
    uintptr_t exeBase,
    void* L,
    uint64_t guid,
    bool forceShow,
    int depth,
    uint32_t& ioVisited,
    uint32_t& ioChanged,
    uint32_t& outRootFlagsBefore
) {
    if (depth > 12 || ioVisited >= 256 || guid == 0) return;
    ++ioVisited;
    auto resolveFlags = ExeFn<ResolveEntityFlagsLuaFn>(exeBase, aw2::offsets::kResolveEntityFlagsLua);
    auto getChildren = ExeFn<GetEntityChildrenLuaFn>(exeBase, aw2::offsets::kGetEntityChildrenLua);

    uint64_t childBuf[64]{};
    uint32_t childCount = 0;

    __try {
        uint64_t g = guid;
        uint32_t* pFlags = resolveFlags(L, &g);
        if (pFlags) {
            const uint32_t oldVal = *pFlags;
            if (depth == 0) outRootFlagsBefore = oldVal;
            const uint32_t newVal = forceShow ? (oldVal & ~0x5u) : (oldVal | 0x4u);
            if (newVal != oldVal) {
                *pFlags = newVal;
                ++ioChanged;
            }
        }
        const LuaChildGuidArray* arr = getChildren(L, guid);
        if (arr && arr->ptr && arr->count > 0) {
            childCount = arr->count < 64u ? arr->count : 64u;
            for (uint32_t i = 0; i < childCount; ++i) {
                childBuf[i] = arr->ptr[i];
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return;
    }

    for (uint32_t i = 0; i < childCount; ++i) {
        UpdateEntityFlagsRecursiveSeh(exeBase, L, childBuf[i], forceShow, depth + 1, ioVisited, ioChanged, outRootFlagsBefore);
    }
}

bool CallHidePlayerMeshesSeh(uintptr_t exeBase, uint8_t hide, uint64_t ecsHandle, uint32_t mask, uintptr_t ecsWorld) {
    auto fn = ExeFn<HidePlayerMeshesImplFn>(exeBase, aw2::offsets::kHidePlayerMeshesImpl);
    __try {
        fn(hide, ecsHandle, mask, ecsWorld, 0u);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

using EcsFindCompIndexFn = int32_t(__fastcall*)(const void* idsPtr, uint32_t count, uint32_t typeId);
using CharCtrlSetTransformFn = void(__fastcall*)(void* physicsProxy, const float* worldTransform8, const float* movementPlane4);

uintptr_t LookupEcsComponentPtrRaw(
    EcsFindCompIndexFn findIdx,
    uintptr_t ecsWorld,
    uint16_t archId,
    uint32_t row,
    uint16_t typeId,
    size_t stride
) {
    if (archId >= 8192u) return 0;
    const uint32_t entCount = *reinterpret_cast<const uint32_t*>(ecsWorld + static_cast<uintptr_t>(archId) * 4 + 0x10088);
    if (row >= entCount) return 0;
    const uintptr_t archOff = static_cast<uintptr_t>(archId) << 5;
    const void* ids = *reinterpret_cast<const void* const*>(ecsWorld + archOff + 0x18090);
    const uint32_t cnt = *reinterpret_cast<const uint32_t*>(ecsWorld + archOff + 0x180A8);
    if (!ids || cnt == 0 || findIdx(ids, cnt, typeId) < 0) {
        return 0;
    }
    const void* ids2 = *reinterpret_cast<const void* const*>(ecsWorld + archOff + 0x18098);
    const uint32_t cnt2 = *reinterpret_cast<const uint32_t*>(ecsWorld + archOff + 0x180AC);
    if (!ids2 || cnt2 == 0) return 0;
    const int32_t idx2 = findIdx(ids2, cnt2, typeId);
    if (idx2 < 0) return 0;
    const uint32_t* offsets = *reinterpret_cast<const uint32_t* const*>(ecsWorld + archOff + 0x180A0);
    const uintptr_t chunkBase = *reinterpret_cast<const uintptr_t*>(ecsWorld + static_cast<uintptr_t>(archId) * 8 + 0x88);
    if (!offsets || chunkBase == 0) return 0;
    const uint32_t compOff = offsets[idx2];
    if (compOff == 0) return 0;
    return chunkBase + static_cast<uintptr_t>(compOff) + static_cast<uintptr_t>(row) * stride;
}

bool SyncCharacterControllerTeleportSeh(
    uintptr_t exeBase,
    uintptr_t ecsWorld,
    uint64_t ecsHandle,
    float x,
    float y,
    float z
) {
    static constexpr uint8_t kSetXfPrologue[8] = {0x48, 0x8B, 0xC4, 0x48, 0x89, 0x58, 0x08, 0x57};
    if (!aw2::offsets::CheckBytes(exeBase + aw2::offsets::kCharCtrlSetTransform, kSetXfPrologue, sizeof(kSetXfPrologue))) {
        return false;
    }
    auto findIdx = ExeFn<EcsFindCompIndexFn>(exeBase, aw2::offsets::kEcsFindCompIndex);
    auto setTransform = ExeFn<CharCtrlSetTransformFn>(exeBase, aw2::offsets::kCharCtrlSetTransform);
    __try {
        const uint32_t entIdx = static_cast<uint32_t>(ecsHandle);
        if (entIdx == 0xFFFFFFFFu) return false;
        const uintptr_t slotsArr = *reinterpret_cast<const uintptr_t*>(ecsWorld + 0x30);
        if (slotsArr == 0) return false;
        const uint64_t slot = *reinterpret_cast<const uint64_t*>(slotsArr + static_cast<uintptr_t>(entIdx) * 8);
        const uint16_t archId = static_cast<uint16_t>(slot & 0xFFFFu);
        const uint32_t row = static_cast<uint32_t>(slot >> 32);
        if (archId == 0xFFFFu) return false;

        const uint16_t ccType = *reinterpret_cast<const uint16_t*>(exeBase + aw2::offsets::kCompIdCharacterCtrl);
        const uintptr_t ccPtr = LookupEcsComponentPtrRaw(findIdx, ecsWorld, archId, row, ccType, 24);
        if (ccPtr == 0) return false;
        void* physicsProxy = *reinterpret_cast<void* const*>(ccPtr + 8);
        if (!physicsProxy) return false;

        alignas(16) float xf[8] = {0.0f, 0.0f, 0.0f, 1.0f, x, y, z, 0.0f};
        const uint16_t wtType = *reinterpret_cast<const uint16_t*>(exeBase + aw2::offsets::kCompIdWorldTransformRO);
        const uintptr_t wtPtr = LookupEcsComponentPtrRaw(findIdx, ecsWorld, archId, row, wtType, 32);
        if (wtPtr != 0) {
            std::memcpy(xf, reinterpret_cast<const void*>(wtPtr), 16); // preserve current rotation quaternion
        }
        xf[4] = x;
        xf[5] = y;
        xf[6] = z;
        xf[7] = 0.0f;

        alignas(16) float mp[4] = {0.0f, 0.0f, 0.0f, 1.0f};
        const uint16_t mpType = *reinterpret_cast<const uint16_t*>(exeBase + aw2::offsets::kCompIdMovementPlane);
        const uintptr_t mpPtr = LookupEcsComponentPtrRaw(findIdx, ecsWorld, archId, row, mpType, 16);
        if (mpPtr != 0) {
            std::memcpy(mp, reinterpret_cast<const void*>(mpPtr), 16);
        }

        // Zero current proxy velocity [proxy + 0x30] and teleport Havok CharacterController proxy directly
        float* velPtr = reinterpret_cast<float*>(reinterpret_cast<uintptr_t>(physicsProxy) + 0x30);
        velPtr[0] = 0.0f;
        velPtr[1] = 0.0f;
        velPtr[2] = 0.0f;
        velPtr[3] = 0.0f;
        setTransform(physicsProxy, xf, mp);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool SyncCharacterControllerTransformRotSeh(
    uintptr_t exeBase,
    uintptr_t ecsWorld,
    uint64_t ecsHandle,
    float x,
    float y,
    float z,
    float qx,
    float qy,
    float qz,
    float qw
) {
    static constexpr uint8_t kSetXfPrologue[8] = {0x48, 0x8B, 0xC4, 0x48, 0x89, 0x58, 0x08, 0x57};
    if (!aw2::offsets::CheckBytes(exeBase + aw2::offsets::kCharCtrlSetTransform, kSetXfPrologue, sizeof(kSetXfPrologue))) {
        return false;
    }
    auto findIdx = ExeFn<EcsFindCompIndexFn>(exeBase, aw2::offsets::kEcsFindCompIndex);
    auto setTransform = ExeFn<CharCtrlSetTransformFn>(exeBase, aw2::offsets::kCharCtrlSetTransform);
    __try {
        const uint32_t entIdx = static_cast<uint32_t>(ecsHandle);
        if (entIdx == 0xFFFFFFFFu) return false;
        const uintptr_t slotsArr = *reinterpret_cast<const uintptr_t*>(ecsWorld + 0x30);
        if (slotsArr == 0) return false;
        const uint64_t slot = *reinterpret_cast<const uint64_t*>(slotsArr + static_cast<uintptr_t>(entIdx) * 8);
        const uint16_t archId = static_cast<uint16_t>(slot & 0xFFFFu);
        const uint32_t row = static_cast<uint32_t>(slot >> 32);
        if (archId == 0xFFFFu) return false;

        const uint16_t ccType = *reinterpret_cast<const uint16_t*>(exeBase + aw2::offsets::kCompIdCharacterCtrl);
        const uintptr_t ccPtr = LookupEcsComponentPtrRaw(findIdx, ecsWorld, archId, row, ccType, 24);
        if (ccPtr == 0) return false;
        void* physicsProxy = *reinterpret_cast<void* const*>(ccPtr + 8);
        if (!physicsProxy) return false;

        alignas(16) float xf[8] = {qx, qy, qz, qw, x, y, z, 0.0f};
        alignas(16) float mp[4] = {0.0f, 0.0f, 0.0f, 1.0f};
        const uint16_t mpType = *reinterpret_cast<const uint16_t*>(exeBase + aw2::offsets::kCompIdMovementPlane);
        const uintptr_t mpPtr = LookupEcsComponentPtrRaw(findIdx, ecsWorld, archId, row, mpType, 16);
        if (mpPtr != 0) {
            std::memcpy(mp, reinterpret_cast<const void*>(mpPtr), 16);
        }
        float* velPtr = reinterpret_cast<float*>(reinterpret_cast<uintptr_t>(physicsProxy) + 0x30);
        velPtr[0] = 0.0f; velPtr[1] = 0.0f; velPtr[2] = 0.0f; velPtr[3] = 0.0f;
        setTransform(physicsProxy, xf, mp);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool InspectMovementComponentsSeh(
    uintptr_t exeBase,
    uintptr_t ecsWorld,
    uint64_t ecsHandle,
    NorthlightLua::MovementComponentsSnapshot& out
) {
    out = NorthlightLua::MovementComponentsSnapshot{};
    auto findIdx = ExeFn<EcsFindCompIndexFn>(exeBase, aw2::offsets::kEcsFindCompIndex);
    __try {
        const uint32_t entIdx = static_cast<uint32_t>(ecsHandle);
        if (entIdx == 0xFFFFFFFFu) return false;
        const uintptr_t slotsArr = *reinterpret_cast<const uintptr_t*>(ecsWorld + 0x30);
        if (slotsArr == 0) return false;
        const uint64_t slot = *reinterpret_cast<const uint64_t*>(slotsArr + static_cast<uintptr_t>(entIdx) * 8);
        const uint16_t archId = static_cast<uint16_t>(slot & 0xFFFFu);
        const uint32_t row = static_cast<uint32_t>(slot >> 32);
        if (archId == 0xFFFFu) return false;
        out.valid = true;
        out.arch_id = archId;
        out.row = row;

        const uint16_t wtType = *reinterpret_cast<const uint16_t*>(exeBase + aw2::offsets::kCompIdWorldTransformRO);
        const uintptr_t wtPtr = LookupEcsComponentPtrRaw(findIdx, ecsWorld, archId, row, wtType, 32);
        if (wtPtr != 0) {
            const float* p = reinterpret_cast<const float*>(wtPtr + 0x10);
            out.pos[0] = p[0]; out.pos[1] = p[1]; out.pos[2] = p[2];
        }

        const uint16_t piType = *reinterpret_cast<const uint16_t*>(exeBase + aw2::offsets::kCompIdPlayerInput);
        const uintptr_t piPtr = LookupEcsComponentPtrRaw(findIdx, ecsWorld, archId, row, piType, 0x1C0);
        if (piPtr != 0) {
            out.has_player_input = true;
            const float* dir = reinterpret_cast<const float*>(piPtr + 0x70);
            out.pi_dir[0] = dir[0]; out.pi_dir[1] = dir[1]; out.pi_dir[2] = dir[2];
            out.pi_mag = *reinterpret_cast<const float*>(piPtr + 0x80);
            out.pi_aim = *reinterpret_cast<const uint8_t*>(piPtr + 0x129);
        }

        const uint16_t wmType = *reinterpret_cast<const uint16_t*>(exeBase + aw2::offsets::kCompIdWantedMovement);
        const uintptr_t wmPtr = LookupEcsComponentPtrRaw(findIdx, ecsWorld, archId, row, wmType, 0x30);
        if (wmPtr != 0) {
            out.has_wanted_movement = true;
            const float* vel = reinterpret_cast<const float*>(wmPtr + 0x00);
            const float* fac = reinterpret_cast<const float*>(wmPtr + 0x10);
            out.wm_vel[0] = vel[0]; out.wm_vel[1] = vel[1]; out.wm_vel[2] = vel[2];
            out.wm_face[0] = fac[0]; out.wm_face[1] = fac[1]; out.wm_face[2] = fac[2];
            out.wm_strafe = *reinterpret_cast<const uint8_t*>(wmPtr + 0x20);
            out.wm_ext_override = *reinterpret_cast<const uint8_t*>(wmPtr + 0x21);
        }

        const uint16_t tsType = *reinterpret_cast<const uint16_t*>(exeBase + aw2::offsets::kCompIdTargetSelector);
        const uintptr_t tsPtr = LookupEcsComponentPtrRaw(findIdx, ecsWorld, archId, row, tsType, 0x110);
        if (tsPtr != 0) {
            out.has_target_selector = true;
            const float* fac = reinterpret_cast<const float*>(tsPtr + 0x70);
            out.ts_face[0] = fac[0]; out.ts_face[1] = fac[1]; out.ts_face[2] = fac[2];
        }

        const uint16_t spType = *reinterpret_cast<const uint16_t*>(exeBase + aw2::offsets::kCompIdSprintState);
        const uintptr_t spPtr = LookupEcsComponentPtrRaw(findIdx, ecsWorld, archId, row, spType, 5);
        if (spPtr != 0) {
            out.has_sprint_state = true;
            out.sprint = *reinterpret_cast<const uint8_t*>(spPtr + 0);
        }

        const uint16_t crType = *reinterpret_cast<const uint16_t*>(exeBase + aw2::offsets::kCompIdAbilityCrouch);
        const uintptr_t crPtr = LookupEcsComponentPtrRaw(findIdx, ecsWorld, archId, row, crType, 5);
        if (crPtr != 0) {
            out.has_ability_crouch = true;
            out.crouch = *reinterpret_cast<const uint8_t*>(crPtr + 4);
        }

        const uint16_t ccType = *reinterpret_cast<const uint16_t*>(exeBase + aw2::offsets::kCompIdCharacterCtrl);
        out.has_char_ctrl = (LookupEcsComponentPtrRaw(findIdx, ecsWorld, archId, row, ccType, 24) != 0);

        const uint16_t cpType = *reinterpret_cast<const uint16_t*>(exeBase + aw2::offsets::kCompIdControlParameters);
        out.has_ctrl_params = (LookupEcsComponentPtrRaw(findIdx, ecsWorld, archId, row, cpType, 24) != 0);

        const uint16_t mmType = *reinterpret_cast<const uint16_t*>(exeBase + aw2::offsets::kCompIdMovementModel);
        const uintptr_t mmPtr = LookupEcsComponentPtrRaw(findIdx, ecsWorld, archId, row, mmType, 0x2C);
        if (mmPtr != 0) {
            out.has_movement_model = true;
            out.mm_mode = *reinterpret_cast<const uint8_t*>(mmPtr + 0x00);
            out.mm_max_speed = *reinterpret_cast<const float*>(mmPtr + 0x14);
        }

        const uint16_t pmsType = *reinterpret_cast<const uint16_t*>(exeBase + aw2::offsets::kCompIdPlayerMoveSys);
        const uintptr_t pmsPtr = LookupEcsComponentPtrRaw(findIdx, ecsWorld, archId, row, pmsType, 12);
        if (pmsPtr != 0) {
            out.has_player_move_sys = true;
            out.pms_cooldown = *reinterpret_cast<const float*>(pmsPtr + 4);
        }

        const uint16_t mbType = *reinterpret_cast<const uint16_t*>(exeBase + aw2::offsets::kCompIdMovementBlock);
        const uintptr_t mbPtr = LookupEcsComponentPtrRaw(findIdx, ecsWorld, archId, row, mbType, 0x90);
        if (mbPtr != 0) {
            out.has_movement_block = true;
            out.mb_blocked = *reinterpret_cast<const uint8_t*>(mbPtr + 0);
            out.mb_speed_mult = *reinterpret_cast<const float*>(mbPtr + 0x50);
        }

        const uint16_t loType = *reinterpret_cast<const uint16_t*>(exeBase + aw2::offsets::kCompIdLocomotionOutputs);
        const uintptr_t loPtr = LookupEcsComponentPtrRaw(findIdx, ecsWorld, archId, row, loType, 12);
        if (loPtr != 0) {
            out.has_loco_outputs = true;
            out.loco_supported = *reinterpret_cast<const uint8_t*>(loPtr + 0);
        }

        const uint16_t tlType = *reinterpret_cast<const uint16_t*>(exeBase + aw2::offsets::kCompIdTimelineAnimCtrl);
        const uintptr_t tlPtr = LookupEcsComponentPtrRaw(findIdx, ecsWorld, archId, row, tlType, 3);
        if (tlPtr != 0) {
            out.has_timeline_ctrl = true;
            out.timeline_active = *reinterpret_cast<const uint8_t*>(tlPtr + 0);
        }

        const uint16_t tpType = *reinterpret_cast<const uint16_t*>(exeBase + aw2::offsets::kCompIdTeleported);
        const uintptr_t tpPtr = LookupEcsComponentPtrRaw(findIdx, ecsWorld, archId, row, tpType, 1);
        if (tpPtr != 0) {
            out.has_teleported = true;
            out.teleported = *reinterpret_cast<const uint8_t*>(tpPtr + 0);
        }

        const uint16_t pmType = *reinterpret_cast<const uint16_t*>(exeBase + aw2::offsets::kCompIdPlayerMode);
        const uintptr_t pmPtr = LookupEcsComponentPtrRaw(findIdx, ecsWorld, archId, row, pmType, 0x18);
        if (pmPtr != 0) {
            out.has_player_mode = true;
            out.player_mode = *reinterpret_cast<const int32_t*>(pmPtr + 0);
        }

        const uint16_t hpType = *reinterpret_cast<const uint16_t*>(exeBase + aw2::offsets::kCompIdHealth);
        const uintptr_t hpPtr = LookupEcsComponentPtrRaw(findIdx, ecsWorld, archId, row, hpType, 0x10);
        if (hpPtr != 0) {
            out.has_health = true;
            out.health_hp = *reinterpret_cast<const float*>(hpPtr + 0);
        }

        const uint16_t psType = *reinterpret_cast<const uint16_t*>(exeBase + aw2::offsets::kCompIdPlayerStatus);
        const uintptr_t psPtr = LookupEcsComponentPtrRaw(findIdx, ecsWorld, archId, row, psType, 0x160);
        if (psPtr != 0) {
            out.has_player_status = true;
            out.player_status_state = *reinterpret_cast<const int32_t*>(psPtr + 0x154);
        }

        const uint16_t modType = *reinterpret_cast<const uint16_t*>(exeBase + aw2::offsets::kCompIdMovementModifiers);
        out.has_move_modifiers = (LookupEcsComponentPtrRaw(findIdx, ecsWorld, archId, row, modType, 0x48) != 0);

        const uint16_t mrType = *reinterpret_cast<const uint16_t*>(exeBase + aw2::offsets::kCompIdMovementRequest);
        out.has_move_request = (LookupEcsComponentPtrRaw(findIdx, ecsWorld, archId, row, mrType, 0x40) != 0);

        const uintptr_t archOff = static_cast<uintptr_t>(archId) << 5;
        const uint16_t* ids = *reinterpret_cast<const uint16_t* const*>(ecsWorld + archOff + 0x18090);
        const uint32_t cnt = *reinterpret_cast<const uint32_t*>(ecsWorld + archOff + 0x180A8);
        if (ids && cnt > 0) {
            const uint32_t n = cnt < 256u ? cnt : 256u;
            out.comp_count = n;
            for (uint32_t i = 0; i < n; ++i) out.comp_ids[i] = ids[i];
        }
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool DrivePuppetMovementSeh(
    uintptr_t exeBase,
    uintptr_t ecsWorld,
    uint64_t ecsHandle,
    float dirX,
    float dirZ,
    float mag,
    float faceX,
    float faceZ,
    bool sprint,
    bool aim,
    bool crouch,
    bool strafeMode,
    bool forceWanted
) {
    auto findIdx = ExeFn<EcsFindCompIndexFn>(exeBase, aw2::offsets::kEcsFindCompIndex);
    __try {
        const uint32_t entIdx = static_cast<uint32_t>(ecsHandle);
        if (entIdx == 0xFFFFFFFFu) return false;
        const uintptr_t slotsArr = *reinterpret_cast<const uintptr_t*>(ecsWorld + 0x30);
        if (slotsArr == 0) return false;
        const uint64_t slot = *reinterpret_cast<const uint64_t*>(slotsArr + static_cast<uintptr_t>(entIdx) * 8);
        const uint16_t archId = static_cast<uint16_t>(slot & 0xFFFFu);
        const uint32_t row = static_cast<uint32_t>(slot >> 32);
        if (archId == 0xFFFFu) return false;

        if (mag < 0.0f) mag = 0.0f;
        if (mag > 1.0f) mag = 1.0f;
        const float dlen = std::sqrt(dirX * dirX + dirZ * dirZ);
        if (dlen > 1e-4f) {
            dirX /= dlen;
            dirZ /= dlen;
        } else {
            dirX = 0.0f;
            dirZ = 0.0f;
            mag = 0.0f;
        }
        const float flen = std::sqrt(faceX * faceX + faceZ * faceZ);
        if (flen > 1e-4f) {
            faceX /= flen;
            faceZ /= flen;
        } else {
            faceX = 0.0f;
            faceZ = 1.0f;
        }

        // Compute world-space look-at target point (pos + faceDir * 20m) — TargetSelector+0x70 and WantedMovement+0x10 store WS target points!
        float posX = 0.0f, posY = 0.0f, posZ = 0.0f;
        const uint16_t wtType = *reinterpret_cast<const uint16_t*>(exeBase + aw2::offsets::kCompIdWorldTransformRO);
        const uintptr_t wtPtr = LookupEcsComponentPtrRaw(findIdx, ecsWorld, archId, row, wtType, 32);
        if (wtPtr != 0) {
            const float* p = reinterpret_cast<const float*>(wtPtr + 0x10);
            posX = p[0]; posY = p[1]; posZ = p[2];
        }
        const float lookX = posX + faceX * 20.0f;
        const float lookY = posY + 1.45f;
        const float lookZ = posZ + faceZ * 20.0f;

        bool wroteAny = false;
        const uint16_t piType = *reinterpret_cast<const uint16_t*>(exeBase + aw2::offsets::kCompIdPlayerInput);
        const uintptr_t piPtr = LookupEcsComponentPtrRaw(findIdx, ecsWorld, archId, row, piType, 0x1C0);
        if (piPtr != 0) {
            float* dir = reinterpret_cast<float*>(piPtr + 0x70);
            dir[0] = dirX;
            dir[1] = 0.0f;
            dir[2] = dirZ;
            dir[3] = 0.0f;
            *reinterpret_cast<float*>(piPtr + 0x80) = mag;
            *reinterpret_cast<uint8_t*>(piPtr + 0x129) = aim ? 1u : 0u;
            wroteAny = true;
        }

        const uint16_t tsType = *reinterpret_cast<const uint16_t*>(exeBase + aw2::offsets::kCompIdTargetSelector);
        const uintptr_t tsPtr = LookupEcsComponentPtrRaw(findIdx, ecsWorld, archId, row, tsType, 0x110);
        if (tsPtr != 0) {
            float* fac = reinterpret_cast<float*>(tsPtr + 0x70);
            fac[0] = lookX;
            fac[1] = lookY;
            fac[2] = lookZ;
            fac[3] = 0.0f;
            wroteAny = true;
        }

        const uint16_t spType = *reinterpret_cast<const uint16_t*>(exeBase + aw2::offsets::kCompIdSprintState);
        const uintptr_t spPtr = LookupEcsComponentPtrRaw(findIdx, ecsWorld, archId, row, spType, 5);
        if (spPtr != 0) {
            *reinterpret_cast<uint8_t*>(spPtr + 0) = (sprint && mag > 0.25f) ? 1u : 0u;
        }

        const uint16_t crType = *reinterpret_cast<const uint16_t*>(exeBase + aw2::offsets::kCompIdAbilityCrouch);
        const uintptr_t crPtr = LookupEcsComponentPtrRaw(findIdx, ecsWorld, archId, row, crType, 5);
        if (crPtr != 0) {
            *reinterpret_cast<uint8_t*>(crPtr + 4) = crouch ? 1u : 0u;
        }

        // Write WantedMovement + MovementModel directly if requested or if PlayerInput wasn't present
        if (forceWanted || piPtr == 0) {
            const float speedScale = sprint ? 4.3f : (aim ? 1.35f : 1.95f);
            const uint16_t wmType = *reinterpret_cast<const uint16_t*>(exeBase + aw2::offsets::kCompIdWantedMovement);
            const uintptr_t wmPtr = LookupEcsComponentPtrRaw(findIdx, ecsWorld, archId, row, wmType, 0x30);
            if (wmPtr != 0) {
                float* vel = reinterpret_cast<float*>(wmPtr + 0x00);
                vel[0] = dirX * mag * speedScale;
                vel[1] = 0.0f;
                vel[2] = dirZ * mag * speedScale;
                vel[3] = 0.0f;
                float* fac = reinterpret_cast<float*>(wmPtr + 0x10);
                fac[0] = lookX;
                fac[1] = lookY;
                fac[2] = lookZ;
                fac[3] = 0.0f;
                *reinterpret_cast<uint8_t*>(wmPtr + 0x20) = (aim || strafeMode) ? 1u : 0u;
                *reinterpret_cast<uint8_t*>(wmPtr + 0x21) = 0u;
                wroteAny = true;
            }
            const uint16_t mmType = *reinterpret_cast<const uint16_t*>(exeBase + aw2::offsets::kCompIdMovementModel);
            const uintptr_t mmPtr = LookupEcsComponentPtrRaw(findIdx, ecsWorld, archId, row, mmType, 0x2C);
            if (mmPtr != 0 && mag > 0.01f) {
                if (*reinterpret_cast<uint8_t*>(mmPtr + 0x00) == 5u || *reinterpret_cast<uint8_t*>(mmPtr + 0x00) == 0u) {
                    *reinterpret_cast<uint8_t*>(mmPtr + 0x00) = 2u;
                }
                if (*reinterpret_cast<float*>(mmPtr + 0x14) < 0.5f) {
                    *reinterpret_cast<float*>(mmPtr + 0x14) = speedScale;
                }
            }
        }
        return wroteAny;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

struct PodFactSlice {
    const char* ptr;
    uint64_t len;
};

struct PodBucketFact {
    uint64_t entity_guid;
    uint64_t key_hash;
    uint8_t kind;     // 1=bool, 2=double, 3=string
    uint8_t bool_val;
    double double_val;
    char str_buf[160];
};

bool ReadFactContainerHeaderSeh(
    uintptr_t container,
    uint64_t& outCap,
    uintptr_t& outBuckets,
    uintptr_t& outStrPool,
    uint64_t& outEmpty0,
    uint64_t& outEmpty1,
    uint64_t& outTomb0,
    uint64_t& outTomb1,
    uint64_t& outHasTomb
) {
    __try {
        const uint64_t sz = *reinterpret_cast<const uint64_t*>(container + 0x40);
        const uint64_t tombCnt = *reinterpret_cast<const uint64_t*>(container + 0x38);
        if (sz == tombCnt) return false;
        outHasTomb = tombCnt;
        outCap = *reinterpret_cast<const uint64_t*>(container + 0x48);
        outEmpty0 = *reinterpret_cast<const uint64_t*>(container + 0x50);
        outEmpty1 = *reinterpret_cast<const uint64_t*>(container + 0x58);
        outTomb0 = *reinterpret_cast<const uint64_t*>(container + 0x28);
        outTomb1 = *reinterpret_cast<const uint64_t*>(container + 0x30);
        outBuckets = *reinterpret_cast<const uintptr_t*>(container + 0x78);
        outStrPool = *reinterpret_cast<const uintptr_t*>(container + 0x80);
        return outCap > 0 && outCap <= 262144ULL && (outCap & (outCap - 1ULL)) == 0 && outBuckets != 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool DecodeFactBucketSeh(
    uintptr_t bucketPtr,
    uintptr_t strPool,
    uint64_t empty0,
    uint64_t empty1,
    uint64_t tomb0,
    uint64_t tomb1,
    uint64_t hasTomb,
    PodBucketFact& out
) {
    __try {
        const uint64_t k0 = *reinterpret_cast<const uint64_t*>(bucketPtr + 0x00);
        const uint64_t k1 = *reinterpret_cast<const uint64_t*>(bucketPtr + 0x08);
        if (k0 == empty0 && k1 == empty1) return false;
        if (hasTomb != 0 && k0 == tomb0 && k1 == tomb1) return false;

        const uintptr_t valPtr = bucketPtr + 0x10;
        const uint16_t rawType = *reinterpret_cast<const uint16_t*>(valPtr);
        if (rawType == 6u) return false;  // nil / deleted

        out.entity_guid = k0;
        out.key_hash = k1;
        out.kind = 0;
        out.bool_val = 0;
        out.double_val = 0.0;
        out.str_buf[0] = '\0';

        if (rawType == 0u) {
            out.kind = 1;
            out.bool_val = (*reinterpret_cast<const uint8_t*>(valPtr + 8) != 0) ? 1u : 0u;
            return true;
        }
        if (rawType == 1u) {
            out.kind = 2;
            out.double_val = *reinterpret_cast<const double*>(valPtr + 8);
            return true;
        }
        if (rawType == 4u) {
            const char* s = reinterpret_cast<const char*>(valPtr + 8);
            size_t n = 0;
            while (n < 15 && s[n] != '\0') {
                out.str_buf[n] = s[n];
                ++n;
            }
            out.str_buf[n] = '\0';
            out.kind = 3;
            return true;
        }
        if (rawType == 5u && strPool != 0) {
            const uint64_t idx = *reinterpret_cast<const uint64_t*>(valPtr + 8);
            if (idx > 500000ULL) return false;
            const uintptr_t entry = strPool + idx * 72ULL;
            const uint32_t header = *reinterpret_cast<const uint32_t*>(entry + 0);
            const uint32_t strLen = *reinterpret_cast<const uint32_t*>(entry + 4);
            const uint32_t capCode = *reinterpret_cast<const uint8_t*>(entry + 3);
            const uint32_t inlineCap = (capCode < 0x80u) ? (capCode * 8u) : ((capCode << 8) - 0x7C00u);
            const uint32_t allocCap = (header & 0xFFFFFFu) << 3;
            const char* src = (allocCap <= inlineCap)
                ? reinterpret_cast<const char*>(entry + 8)
                : *reinterpret_cast<const char* const*>(entry + 8);
            if (!src) return false;
            const size_t copyN = (strLen < sizeof(out.str_buf) - 1) ? strLen : (sizeof(out.str_buf) - 1);
            std::memcpy(out.str_buf, src, copyN);
            out.str_buf[copyN] = '\0';
            out.kind = 3;
            return true;
        }
        return false;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

using SetFactBoolNativeFn = void(__fastcall*)(uintptr_t, const uint64_t*, uint64_t, const uint8_t*, uint32_t);
using SetFactDoubleNativeFn = void(__fastcall*)(uintptr_t, const uint64_t*, uint64_t, const double*, uint32_t);
using SetFactStringNativeFn = void(__fastcall*)(uintptr_t, const uint64_t*, uint64_t, const void*, uint32_t);

bool CallSetFactBoolSeh(SetFactBoolNativeFn fn, uintptr_t container, const uint64_t* keyPair, uint8_t val) {
    __try {
        fn(container, keyPair, 0ULL, &val, 0u);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool CallSetFactDoubleSeh(SetFactDoubleNativeFn fn, uintptr_t container, const uint64_t* keyPair, double val) {
    __try {
        fn(container, keyPair, 0ULL, &val, 0u);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool CallSetFactStringSeh(SetFactStringNativeFn fn, uintptr_t container, const uint64_t* keyPair, const char* ptr, uint64_t len) {
    PodFactSlice slice{ptr, len};
    __try {
        fn(container, keyPair, 0ULL, &slice, 0u);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

}  // namespace

bool NorthlightLua::ForceShowCharacter(uint64_t luaEntityGuid, uint32_t* outClearedNodes, uint32_t* outRootFlagsBefore) {
    if (outClearedNodes) *outClearedNodes = 0;
    if (outRootFlagsBefore) *outRootFlagsBefore = 0;
    if (exe_base_ == 0 || !offsets_verified_ || luaEntityGuid == 0) return false;
    if (!IsOnMainThread()) return false;

    const uintptr_t lAddr = ActiveLuaState();
    if (lAddr == 0 || !ValidateLuaStatePointer(lAddr)) return false;
    WorldHandles mw{};
    if (!ResolveWorldHandles(aw2::offsets::kGlobalMainWorldPtr, mw) || mw.ecs_world == 0) return false;

    void* L = reinterpret_cast<void*>(lAddr);
    ScopedLuaWorldContext worldCtx(L, mw.ecs_world, mw.ctx_singleton8, mw.global_fact_container);

    uint32_t visited = 0;
    uint32_t changed = 0;
    uint32_t rootBefore = 0;
    UpdateEntityFlagsRecursiveSeh(exe_base_, L, luaEntityGuid, true, 0, visited, changed, rootBefore);

    uint64_t ecsHandle = 0;
    if (ResolveEcsHandleFromGuidSeh(exe_base_, mw.ctx_singleton8, luaEntityGuid, ecsHandle)) {
        CallHidePlayerMeshesSeh(exe_base_, 0u, ecsHandle, 0xFFFFFFFFu, mw.ecs_world);
    }

    if (outClearedNodes) *outClearedNodes = changed;
    if (outRootFlagsBefore) *outRootFlagsBefore = rootBefore;
    return visited > 0;
}

bool NorthlightLua::ForceHideCharacter(uint64_t luaEntityGuid) {
    if (exe_base_ == 0 || !offsets_verified_ || luaEntityGuid == 0) return false;
    if (!IsOnMainThread()) return false;

    const uintptr_t lAddr = ActiveLuaState();
    if (lAddr == 0 || !ValidateLuaStatePointer(lAddr)) return false;
    WorldHandles mw{};
    if (!ResolveWorldHandles(aw2::offsets::kGlobalMainWorldPtr, mw) || mw.ecs_world == 0) return false;

    void* L = reinterpret_cast<void*>(lAddr);
    ScopedLuaWorldContext worldCtx(L, mw.ecs_world, mw.ctx_singleton8, mw.global_fact_container);

    uint32_t visited = 0;
    uint32_t changed = 0;
    uint32_t rootBefore = 0;
    UpdateEntityFlagsRecursiveSeh(exe_base_, L, luaEntityGuid, false, 0, visited, changed, rootBefore);

    uint64_t ecsHandle = 0;
    if (ResolveEcsHandleFromGuidSeh(exe_base_, mw.ctx_singleton8, luaEntityGuid, ecsHandle)) {
        CallHidePlayerMeshesSeh(exe_base_, 1u, ecsHandle, 2u, mw.ecs_world);
    }
    return visited > 0;
}

bool NorthlightLua::SyncCharacterControllerTeleport(uint64_t luaEntityGuid, float x, float y, float z) {
    if (exe_base_ == 0 || !offsets_verified_ || luaEntityGuid == 0) return false;
    if (!IsOnMainThread()) return false;

    WorldHandles mw{};
    if (!ResolveWorldHandles(aw2::offsets::kGlobalMainWorldPtr, mw) || mw.ecs_world == 0 || mw.ctx_singleton8 == 0) {
        return false;
    }

    uint64_t ecsHandle = 0;
    if (!ResolveEcsHandleFromGuidSeh(exe_base_, mw.ctx_singleton8, luaEntityGuid, ecsHandle)) {
        return false;
    }
    return SyncCharacterControllerTeleportSeh(exe_base_, mw.ecs_world, ecsHandle, x, y, z);
}

bool NorthlightLua::SyncCharacterControllerTransform(uint64_t luaEntityGuid, float x, float y, float z, float qx, float qy, float qz, float qw) {
    if (exe_base_ == 0 || !offsets_verified_ || luaEntityGuid == 0) return false;
    WorldHandles mw{};
    if (!ResolveWorldHandles(aw2::offsets::kGlobalMainWorldPtr, mw) || mw.ecs_world == 0 || mw.ctx_singleton8 == 0) {
        return false;
    }
    uint64_t ecsHandle = 0;
    if (!ResolveEcsHandleFromGuidSeh(exe_base_, mw.ctx_singleton8, luaEntityGuid, ecsHandle)) {
        return false;
    }
    return SyncCharacterControllerTransformRotSeh(exe_base_, mw.ecs_world, ecsHandle, x, y, z, qx, qy, qz, qw);
}

bool NorthlightLua::InspectMovementComponents(uint64_t luaEntityGuid, MovementComponentsSnapshot& out) const {
    out = MovementComponentsSnapshot{};
    if (exe_base_ == 0 || !offsets_verified_ || luaEntityGuid == 0 || is_loading_level_.load(std::memory_order_acquire)) return false;
    WorldHandles mw{};
    if (!ResolveWorldHandles(aw2::offsets::kGlobalMainWorldPtr, mw) || mw.ecs_world == 0 || mw.ctx_singleton8 == 0) {
        return false;
    }
    uint64_t ecsHandle = 0;
    if (!ResolveEcsHandleFromGuidSeh(exe_base_, mw.ctx_singleton8, luaEntityGuid, ecsHandle)) {
        return false;
    }
    return InspectMovementComponentsSeh(exe_base_, mw.ecs_world, ecsHandle, out);
}

bool NorthlightLua::DrivePuppetMovement(uint64_t luaEntityGuid, float dirX, float dirZ, float mag, float faceX, float faceZ, bool sprint, bool aim, bool crouch, bool strafeMode, bool forceWanted) {
    if (exe_base_ == 0 || !offsets_verified_ || luaEntityGuid == 0 || is_loading_level_.load(std::memory_order_acquire)) return false;
    WorldHandles mw{};
    if (!ResolveWorldHandles(aw2::offsets::kGlobalMainWorldPtr, mw) || mw.ecs_world == 0 || mw.ctx_singleton8 == 0) {
        return false;
    }
    uint64_t ecsHandle = 0;
    if (!ResolveEcsHandleFromGuidSeh(exe_base_, mw.ctx_singleton8, luaEntityGuid, ecsHandle)) {
        return false;
    }
    return DrivePuppetMovementSeh(exe_base_, mw.ecs_world, ecsHandle, dirX, dirZ, mag, faceX, faceZ, sprint, aim, crouch, strafeMode, forceWanted);
}

void NorthlightLua::RecordCharacterSpaceHome(bool isWake, uint64_t guid, float x, float y, float z, float qx, float qy, float qz, float qw) {
    if (guid == 0) return;
    SrwExclusiveLock guard(lock_);
    auto& h = cs_home_[isWake ? 1 : 0];
    if (h.valid && h.guid == guid) return;
    h.valid = true;
    h.moved_out = false;
    h.guid = guid;
    h.x = x; h.y = y; h.z = z;
    h.qx = qx; h.qy = qy; h.qz = qz; h.qw = qw;
}

void NorthlightLua::MarkCharacterSpaceMovedOut(bool isWake, bool movedOut) {
    SrwExclusiveLock guard(lock_);
    auto& h = cs_home_[isWake ? 1 : 0];
    if (h.valid) {
        h.moved_out = movedOut;
    }
}

bool NorthlightLua::GetCharacterSpaceHome(bool isWake, CharacterSpaceHomeTransform& out) const {
    SrwSharedLock guard(lock_);
    const auto& h = cs_home_[isWake ? 1 : 0];
    out = h;
    return h.valid;
}

void NorthlightLua::ClearCharacterSpaceHomes() {
    SrwExclusiveLock guard(lock_);
    cs_home_[0] = CharacterSpaceHomeTransform{};
    cs_home_[1] = CharacterSpaceHomeTransform{};
}

bool NorthlightLua::RestoreCharacterSpaceEntityEcs(bool isWake) {
    if (is_loading_level_.load(std::memory_order_acquire)) return false;
    CharacterSpaceHomeTransform h{};
    if (!GetCharacterSpaceHome(isWake, h) || !h.valid || !h.moved_out || h.guid == 0) {
        return false;
    }
    if (exe_base_ == 0 || !offsets_verified_) return false;
    WorldHandles mw{};
    if (!ResolveWorldHandles(aw2::offsets::kGlobalMainWorldPtr, mw) || mw.ecs_world == 0 || mw.ctx_singleton8 == 0) {
        return false;
    }
    uint64_t ecsHandle = 0;
    if (!ResolveEcsHandleFromGuidSeh(exe_base_, mw.ctx_singleton8, h.guid, ecsHandle)) {
        return false;
    }
    // Zero PlayerInput and sync Havok CharacterController synchronously BEFORE avatar camera switches;
    // TickInGameWorldLocked completes the full official Lua nl_world_position/nl_world_rotation/nl_teleport/outfit restore.
    DrivePuppetMovementSeh(exe_base_, mw.ecs_world, ecsHandle, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f, false, false, false, false, false);
    SyncCharacterControllerTransformRotSeh(exe_base_, mw.ecs_world, ecsHandle, h.x, h.y, h.z, h.qx, h.qy, h.qz, h.qw);
    return true;
}

uint64_t NorthlightLua::ComputeEngineStringHash(const char* str, size_t len) const {
    if (!str || len == 0) return 0;
    if (exe_base_ != 0 && offsets_verified_) {
        auto fn = ExeFn<StringHashFn>(exe_base_, aw2::offsets::kStringHash);
        __try {
            return fn(str, len);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return 0;
        }
    }
    uint64_t h = 14695981039346656037ULL;
    for (size_t i = 0; i < len; ++i) {
        h ^= static_cast<uint8_t>(str[i]);
        h *= 1099511628211ULL;
    }
    return h;
}

bool NorthlightLua::SetEntityHealthNormalized(uint64_t entityHandle, float normHp) {
    if (exe_base_ == 0 || !offsets_verified_ || entityHandle == 0) return false;
    WorldHandles mw{};
    if (!ResolveWorldHandles(aw2::offsets::kGlobalMainWorldPtr, mw) || mw.ecs_world == 0) {
        return false;
    }
    auto resolveFn = ExeFn<ResolveGameHealthCompFn>(exe_base_, aw2::offsets::kResolveGameHealthComp);
    alignas(16) uint8_t outBuf[32]{};
    __try {
        resolveFn(outBuf, mw.ecs_world, 0, entityHandle);
        if (outBuf[0x18] == 0) return false;
        const uintptr_t compBase = *reinterpret_cast<const uintptr_t*>(outBuf + 0x00);
        const uint64_t compIdx = *reinterpret_cast<const uint64_t*>(outBuf + 0x10);
        if (compBase == 0) return false;
        float* pNorm = reinterpret_cast<float*>(compBase + (compIdx << 4));
        if (normHp < 0.0f) normHp = 0.0f;
        if (normHp > 1.0f) normHp = 1.0f;
        *pNorm = normHp;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void NorthlightLua::SeedKnownFactDictionary() {
    seeded_fact_keys_ = 0;
    FILE* f = nullptr;
    char exePath[MAX_PATH]{};
    DWORD n = ::GetModuleFileNameA(nullptr, exePath, MAX_PATH);
    if (n > 0 && n < MAX_PATH) {
        std::string dir(exePath, n);
        size_t sl = dir.find_last_of("\\/");
        if (sl != std::string::npos) {
            const std::string localFacts = dir.substr(0, sl) + "\\known_global_facts.txt";
            fopen_s(&f, localFacts.c_str(), "rb");
        }
    }
    if (!f) {
        char factsEnv[MAX_PATH]{};
        if (::GetEnvironmentVariableA("AW2_COOP_FACTS_PATH", factsEnv, MAX_PATH) > 0 && factsEnv[0] != '\0') {
            fopen_s(&f, factsEnv, "rb");
        }
    }
    if (!f) {
        fopen_s(&f, "local\\known_global_facts.txt", "rb");
    }
    if (!f) {
        return;
    }
    char line[256]{};
    while (std::fgets(line, sizeof(line), f)) {
        size_t len = std::strlen(line);
        while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r')) {
            line[--len] = '\0';
        }
        if (len == 0 || len >= 120) continue;
        const uint64_t h = ComputeEngineStringHash(line, len);
        if (h != 0) {
            RememberKeyHash(h, line, len);
            ++seeded_fact_keys_;
        }
    }
    std::fclose(f);
}

void NorthlightLua::Uninstall() {
    if (!installed_.exchange(false, std::memory_order_acq_rel)) {
        return;
    }
    Suspend();
    while (in_flight_.load(std::memory_order_acquire) > 0) {
        Sleep(1);
    }
    coregame_hook_.reset();
    lua_close_hook_.reset();
    lua_set_fact_hook_.reset();
    set_fact_bool_hook_.reset();
    set_fact_double_hook_.reset();
    set_fact_string_hook_.reset();
    set_fact_vector_hook_.reset();
    load_enter_hook_.reset();
    load_exit_hook_.reset();
    avatar_id_hook_.reset();
    layer_preload_su_hook_.reset();
    layer_unload_su_hook_.reset();
    start_episode_hook_.reset();
    create_vm_hook_.reset();
    register_systems_hook_.reset();
}

int NorthlightLua::Suspend() {
    active_.store(false, std::memory_order_release);
    int n = 0;
    n += DisableHookSlot(coregame_hook_);
    n += DisableHookSlot(lua_close_hook_);
    n += DisableHookSlot(lua_set_fact_hook_);
    n += DisableHookSlot(set_fact_bool_hook_);
    n += DisableHookSlot(set_fact_double_hook_);
    n += DisableHookSlot(set_fact_string_hook_);
    n += DisableHookSlot(set_fact_vector_hook_);
    n += DisableHookSlot(load_enter_hook_);
    n += DisableHookSlot(load_exit_hook_);
    n += DisableHookSlot(avatar_id_hook_);
    n += DisableHookSlot(layer_preload_su_hook_);
    n += DisableHookSlot(layer_unload_su_hook_);
    n += DisableHookSlot(start_episode_hook_);
    n += DisableHookSlot(create_vm_hook_);
    n += DisableHookSlot(register_systems_hook_);
    return n;
}

void NorthlightLua::Resume() {
    if (!installed_.load(std::memory_order_acquire)) return;
    EnableHookSlot(coregame_hook_);
    EnableHookSlot(lua_close_hook_);
    EnableHookSlot(lua_set_fact_hook_);
    EnableHookSlot(set_fact_bool_hook_);
    EnableHookSlot(set_fact_double_hook_);
    EnableHookSlot(set_fact_string_hook_);
    EnableHookSlot(set_fact_vector_hook_);
    EnableHookSlot(load_enter_hook_);
    EnableHookSlot(load_exit_hook_);
    EnableHookSlot(avatar_id_hook_);
    EnableHookSlot(layer_preload_su_hook_);
    EnableHookSlot(layer_unload_su_hook_);
    EnableHookSlot(start_episode_hook_);
    EnableHookSlot(create_vm_hook_);
    EnableHookSlot(register_systems_hook_);
    active_.store(true, std::memory_order_release);
}

void NorthlightLua::CollectTrampolineRanges(std::vector<std::pair<uintptr_t, uintptr_t>>& out) const {
    AppendRange(out, coregame_hook_);
    AppendRange(out, lua_close_hook_);
    AppendRange(out, lua_set_fact_hook_);
    AppendRange(out, set_fact_bool_hook_);
    AppendRange(out, set_fact_double_hook_);
    AppendRange(out, set_fact_string_hook_);
    AppendRange(out, set_fact_vector_hook_);
    AppendRange(out, load_enter_hook_);
    AppendRange(out, load_exit_hook_);
    AppendRange(out, avatar_id_hook_);
    AppendRange(out, layer_preload_su_hook_);
    AppendRange(out, layer_unload_su_hook_);
    AppendRange(out, start_episode_hook_);
}

int NorthlightLua::ActiveHookCount() const {
    int c = 0;
    const safetyhook::InlineHook* all[] = {
        &coregame_hook_, &lua_close_hook_, &lua_set_fact_hook_,
        &set_fact_bool_hook_, &set_fact_double_hook_, &set_fact_string_hook_, &set_fact_vector_hook_,
        &load_enter_hook_, &load_exit_hook_, &create_vm_hook_, &register_systems_hook_
    };
    for (const auto* h : all) {
        if (*h && h->enabled()) ++c;
    }
    return c;
}

void NorthlightLua::RecordVm(uintptr_t luaState, uint32_t tid) {
    SrwExclusiveLock guard(lock_);
    for (size_t i = 0; i < kMaxTrackedVms; ++i) {
        if (vms_[i].lua_state == luaState) {
            vms_[i].thread_id = tid;
            vms_[i].alive = 1;
            vms_[i].seq = next_vm_seq_++;
            return;
        }
    }
    size_t targetIdx = 0;
    uint32_t oldestSeq = UINT32_MAX;
    for (size_t i = 0; i < kMaxTrackedVms; ++i) {
        if (vms_[i].lua_state == 0 || !vms_[i].alive) {
            targetIdx = i;
            break;
        }
        if (vms_[i].seq < oldestSeq) {
            oldestSeq = vms_[i].seq;
            targetIdx = i;
        }
    }
    vms_[targetIdx].lua_state = luaState;
    vms_[targetIdx].thread_id = tid;
    vms_[targetIdx].seq = next_vm_seq_++;
    vms_[targetIdx].alive = 1;
}

void NorthlightLua::MarkVmClosed(uintptr_t luaState) {
    SrwExclusiveLock guard(lock_);
    for (size_t i = 0; i < kMaxTrackedVms; ++i) {
        if (vms_[i].lua_state == luaState) {
            vms_[i].alive = 0;
        }
    }
}

bool NorthlightLua::ResolveWorldHandles(uintptr_t worldGlobalRva, WorldHandles& out) const {
    out = WorldHandles{};
    if (exe_base_ == 0) return false;

    uintptr_t worldWrapper = 0;
    if (!SafeReadPtrSeh(exe_base_ + worldGlobalRva, worldWrapper) || worldWrapper == 0) return false;

    uintptr_t ecsWorld = 0;
    if (!SafeReadPtrSeh(worldWrapper + aw2::offsets::kWorldWrapperEcsOff, ecsWorld) || ecsWorld == 0) return false;

    uintptr_t singletons = 0;
    if (!SafeReadPtrSeh(ecsWorld + aw2::offsets::kEcsWorldSingletonsOff, singletons) || singletons == 0) return false;

    uint16_t scriptIdx = 0;
    uint16_t ctx8Idx = 0;
    uint16_t factIdx = 0;
    if (!SafeReadU16Seh(exe_base_ + aw2::offsets::kScriptSystemSingletonIdx, scriptIdx) ||
        !SafeReadU16Seh(exe_base_ + aw2::offsets::kLuaCtxSingleton8Idx, ctx8Idx) ||
        !SafeReadU16Seh(exe_base_ + aw2::offsets::kGlobalFactSingletonIdx, factIdx)) {
        return false;
    }

    out.ecs_world = ecsWorld;

    uintptr_t scriptSys = 0;
    if (SafeReadPtrSeh(singletons + static_cast<uintptr_t>(scriptIdx) * sizeof(uintptr_t), scriptSys) && scriptSys != 0) {
        uintptr_t luaState = 0;
        if (SafeReadPtrSeh(scriptSys + aw2::offsets::kScriptSystemLuaStateOff, luaState) && ValidateLuaStatePointer(luaState)) {
            out.lua_state = luaState;
        }
    }

    uintptr_t ctx8 = 0;
    if (SafeReadPtrSeh(singletons + static_cast<uintptr_t>(ctx8Idx) * sizeof(uintptr_t), ctx8)) {
        out.ctx_singleton8 = ctx8;
    }

    uintptr_t globalFact = 0;
    if (SafeReadPtrSeh(singletons + static_cast<uintptr_t>(factIdx) * sizeof(uintptr_t), globalFact)) {
        out.global_fact_container = globalFact;
    }

    return out.lua_state != 0 || out.global_fact_container != 0;
}

void NorthlightLua::TryRefreshGlobalFactContainer(void* luaState) {
    WorldHandles mw{};
    if (ResolveWorldHandles(aw2::offsets::kGlobalMainWorldPtr, mw) && mw.global_fact_container != 0) {
        global_fact_container_.store(mw.global_fact_container, std::memory_order_release);
        return;
    }
    if (!luaState || reinterpret_cast<uintptr_t>(luaState) != ActiveLuaState()) return;
    const uintptr_t l = reinterpret_cast<uintptr_t>(luaState);
    uintptr_t ud = 0;
    uintptr_t factMgr = 0;
    if (SafeReadPtrSeh(l + 0x78, ud) && ud != 0 && SafeReadPtrSeh(ud + 0x10, factMgr) && factMgr != 0) {
        global_fact_container_.store(factMgr, std::memory_order_release);
    }
}

bool NorthlightLua::IsGlobalFactContainer(uintptr_t container) {
    if (container == 0) return false;
    uintptr_t g = global_fact_container_.load(std::memory_order_acquire);
    if (g == 0) {
        TryRefreshGlobalFactContainer(nullptr);
        g = global_fact_container_.load(std::memory_order_acquire);
    }
    return g != 0 && container == g;
}

void NorthlightLua::RememberKeyHash(uint64_t hash, const char* key, size_t len) {
    if (hash == 0 || !key || len == 0) return;
    SrwExclusiveLock guard(lock_);
    const size_t mask = kHashTableCap - 1;
    size_t idx = static_cast<size_t>(hash) & mask;
    for (size_t step = 0; step < 64; ++step) {
        auto& slot = hash_names_[(idx + step) & mask];
        if (slot.hash == 0 || slot.hash == hash) {
            slot.hash = hash;
            size_t n = (len < sizeof(slot.key) - 1) ? len : (sizeof(slot.key) - 1);
            std::memcpy(slot.key, key, n);
            slot.key[n] = '\0';
            return;
        }
    }
    auto& slot = hash_names_[idx];
    slot.hash = hash;
    size_t n = (len < sizeof(slot.key) - 1) ? len : (sizeof(slot.key) - 1);
    std::memcpy(slot.key, key, n);
    slot.key[n] = '\0';
}

bool NorthlightLua::LookupKeyHash(uint64_t hash, char* outBuf, size_t cap) const {
    if (hash == 0 || cap == 0) return false;
    SrwSharedLock guard(lock_);
    const size_t mask = kHashTableCap - 1;
    size_t idx = static_cast<size_t>(hash) & mask;
    for (size_t step = 0; step < 64; ++step) {
        const auto& slot = hash_names_[(idx + step) & mask];
        if (slot.hash == 0) return false;
        if (slot.hash == hash) {
            std::snprintf(outBuf, cap, "%s", slot.key);
            return true;
        }
    }
    return false;
}

void NorthlightLua::RecordFactWrite(uint64_t hash, const char* optKey, uint8_t kind, const char* valText, uint8_t fromLua) {
    char resolved[128]{};
    bool hasKnownKey = false;
    if (optKey && optKey[0] != '\0') {
        std::snprintf(resolved, sizeof(resolved), "%s", optKey);
        hasKnownKey = true;
    } else if (LookupKeyHash(hash, resolved, sizeof(resolved))) {
        hasKnownKey = true;
    } else {
        std::snprintf(resolved, sizeof(resolved), "hash:0x%016llx", static_cast<unsigned long long>(hash));
    }

    const uint64_t frame = current_frame_.load(std::memory_order_relaxed);
    const uint32_t tid = static_cast<uint32_t>(GetCurrentThreadId());

    {
        SrwExclusiveLock guard(lock_);
        const uint64_t seq = ++fact_write_seq_;
        auto& rec = fact_ring_[seq % kFactRingCap];
        rec.seq = seq;
        rec.key_hash = hash;
        rec.frame = frame;
        rec.tid = tid;
        rec.value_kind = kind;
        rec.from_lua = fromLua;
        std::snprintf(rec.key, sizeof(rec.key), "%s", resolved);
        std::snprintf(rec.value, sizeof(rec.value), "%s", valText ? valText : "");
        fact_writes_total_.fetch_add(1, std::memory_order_relaxed);
    }

    if (hasKnownKey && kind >= 1 && kind <= 3) {
        FactCaptureCallback cb = fact_capture_cb_.load(std::memory_order_acquire);
        if (cb) {
            cb(resolved, hash, kind, valText ? valText : "", fromLua);
        }
    }
}

void NorthlightLua::RecordEntityFactWrite(
    uint64_t entityGuid,
    uint64_t hash,
    const char* optKey,
    uint8_t kind,
    const char* valText,
    uint8_t fromLua
) {
    if (entityGuid == 0 || hash == 0 || kind < 1 || kind > 3) return;
    char resolved[128]{};
    if (optKey && optKey[0]) {
        std::snprintf(resolved, sizeof(resolved), "%s", optKey);
    } else {
        LookupKeyHash(hash, resolved, sizeof(resolved));
    }
    EntityFactCaptureCallback cb = entity_fact_capture_cb_.load(std::memory_order_acquire);
    if (cb) {
        cb(entityGuid, resolved[0] ? resolved : nullptr, hash, kind, valText ? valText : "", fromLua);
    }
}

bool NorthlightLua::ApplyEntityFactDirect(
    uint64_t entityGuid,
    uint64_t keyHash,
    uint8_t valueKind,
    uint8_t boolVal,
    double doubleVal,
    const std::string& strVal
) {
    if (exe_base_ == 0 || !offsets_verified_ || entityGuid == 0 || keyHash == 0) return false;
    if (!IsOnMainThread()) return false;

    WorldHandles mw{};
    uintptr_t container = 0;
    if (ResolveWorldHandles(aw2::offsets::kGlobalMainWorldPtr, mw) && mw.global_fact_container != 0) {
        container = mw.global_fact_container;
    } else {
        container = global_fact_container_.load(std::memory_order_acquire);
    }
    if (container == 0) return false;

    const uint64_t keyPair[2] = {entityGuid, keyHash};
    if (valueKind == 1) {
        auto fn = set_fact_bool_hook_
            ? reinterpret_cast<SetFactBoolNativeFn>(set_fact_bool_hook_.trampoline().address())
            : ExeFn<SetFactBoolNativeFn>(exe_base_, aw2::offsets::kSetFactBool);
        return CallSetFactBoolSeh(fn, container, keyPair, boolVal);
    }
    if (valueKind == 2) {
        auto fn = set_fact_double_hook_
            ? reinterpret_cast<SetFactDoubleNativeFn>(set_fact_double_hook_.trampoline().address())
            : ExeFn<SetFactDoubleNativeFn>(exe_base_, aw2::offsets::kSetFactDouble);
        return CallSetFactDoubleSeh(fn, container, keyPair, doubleVal);
    }
    if (valueKind == 3) {
        auto fn = set_fact_string_hook_
            ? reinterpret_cast<SetFactStringNativeFn>(set_fact_string_hook_.trampoline().address())
            : ExeFn<SetFactStringNativeFn>(exe_base_, aw2::offsets::kSetFactString);
        return CallSetFactStringSeh(fn, container, keyPair, strVal.c_str(), static_cast<uint64_t>(strVal.size()));
    }
    return false;
}

size_t NorthlightLua::HarvestContainerFacts(std::vector<HarvestedFact>& outFacts, size_t maxEntries) const {
    outFacts.clear();
    if (exe_base_ == 0 || !offsets_verified_) return 0;

    WorldHandles mw{};
    uintptr_t container = 0;
    if (ResolveWorldHandles(aw2::offsets::kGlobalMainWorldPtr, mw) && mw.global_fact_container != 0) {
        container = mw.global_fact_container;
    } else {
        container = global_fact_container_.load(std::memory_order_acquire);
    }
    if (container == 0) return 0;

    uint64_t cap = 0, empty0 = 0, empty1 = 0, tomb0 = 0, tomb1 = 0, hasTomb = 0;
    uintptr_t buckets = 0, strPool = 0;
    if (!ReadFactContainerHeaderSeh(container, cap, buckets, strPool, empty0, empty1, tomb0, tomb1, hasTomb)) {
        return 0;
    }

    for (uint64_t i = 0; i < cap && outFacts.size() < maxEntries; ++i) {
        PodBucketFact pod{};
        if (!DecodeFactBucketSeh(buckets + i * 40ULL, strPool, empty0, empty1, tomb0, tomb1, hasTomb, pod)) {
            continue;
        }
        HarvestedFact hf{};
        hf.entity_guid = pod.entity_guid;
        hf.key_hash = pod.key_hash;
        hf.kind = pod.kind;
        hf.bool_val = pod.bool_val;
        hf.double_val = pod.double_val;
        if (pod.kind == 3) {
            hf.str_val = SanitizeUtf8(pod.str_buf, std::strlen(pod.str_buf));
        }
        char kbuf[128]{};
        if (LookupKeyHash(pod.key_hash, kbuf, sizeof(kbuf))) {
            hf.key_name = kbuf;
        }
        outFacts.push_back(std::move(hf));
    }
    return outFacts.size();
}

void NorthlightLua::RecordLevelEvent(uint8_t kind, uint32_t stateVal) {
    const uint64_t frame = current_frame_.load(std::memory_order_relaxed);
    const uint32_t tid = static_cast<uint32_t>(GetCurrentThreadId());
    SrwExclusiveLock guard(lock_);
    const uint64_t seq = ++level_write_seq_;
    auto& rec = level_ring_[seq % kLevelRingCap];
    rec.seq = seq;
    rec.frame = frame;
    rec.tid = tid;
    rec.kind = kind;
    rec.state_val = stateVal;
    level_events_total_.fetch_add(1, std::memory_order_relaxed);
}

uintptr_t NorthlightLua::ActiveLuaState() const {
    WorldHandles mw{};
    if (ResolveWorldHandles(aw2::offsets::kGlobalMainWorldPtr, mw) && mw.lua_state != 0) {
        return mw.lua_state;
    }
    SrwSharedLock guard(lock_);
    uintptr_t best = 0;
    uint32_t bestSeq = UINT32_MAX;
    for (size_t i = 0; i < kMaxTrackedVms; ++i) {
        if (vms_[i].alive && vms_[i].lua_state != 0 && vms_[i].seq < bestSeq) {
            bestSeq = vms_[i].seq;
            best = vms_[i].lua_state;
        }
    }
    return best;
}

uint32_t NorthlightLua::ActiveVmTid() const {
    const uintptr_t active = ActiveLuaState();
    SrwSharedLock guard(lock_);
    if (active != 0) {
        for (size_t i = 0; i < kMaxTrackedVms; ++i) {
            if (vms_[i].alive && vms_[i].lua_state == active) {
                return vms_[i].thread_id;
            }
        }
    }
    uint32_t tid = 0;
    uint32_t bestSeq = UINT32_MAX;
    for (size_t i = 0; i < kMaxTrackedVms; ++i) {
        if (vms_[i].alive && vms_[i].lua_state != 0 && vms_[i].seq < bestSeq) {
            bestSeq = vms_[i].seq;
            tid = vms_[i].thread_id;
        }
    }
    return tid;
}

uint32_t NorthlightLua::LiveVmCount() const {
    SrwSharedLock guard(lock_);
    uint32_t n = 0;
    for (size_t i = 0; i < kMaxTrackedVms; ++i) {
        if (vms_[i].alive && vms_[i].lua_state != 0) ++n;
    }
    return n;
}

bool NorthlightLua::HasLiveVm() const {
    return ActiveLuaState() != 0;
}

void NorthlightLua::ExportReloadState(
    std::vector<TrackedLuaVm>& outVms,
    uintptr_t& outGlobalFactContainer,
    uint64_t& outEvalCount,
    uint64_t& outFactWrites,
    uint64_t& outLevelEvents
) const {
    SrwSharedLock guard(lock_);
    outVms.clear();
    for (size_t i = 0; i < kMaxTrackedVms; ++i) {
        if (vms_[i].lua_state != 0) {
            outVms.push_back(vms_[i]);
        }
    }
    outGlobalFactContainer = global_fact_container_.load(std::memory_order_acquire);
    outEvalCount = eval_count_.load(std::memory_order_relaxed);
    outFactWrites = fact_writes_total_.load(std::memory_order_relaxed);
    outLevelEvents = level_events_total_.load(std::memory_order_relaxed);
}

void NorthlightLua::ImportReloadState(
    const std::vector<TrackedLuaVm>& vms,
    uintptr_t globalFactContainer,
    uint64_t evalCount,
    uint64_t factWrites,
    uint64_t levelEvents
) {
    SrwExclusiveLock guard(lock_);
    for (size_t i = 0; i < kMaxTrackedVms; ++i) {
        vms_[i] = TrackedLuaVm{};
    }
    uint32_t maxSeq = 1;
    for (size_t i = 0; i < vms.size() && i < kMaxTrackedVms; ++i) {
        vms_[i] = vms[i];
        if (vms_[i].seq >= maxSeq) maxSeq = vms_[i].seq + 1;
    }
    next_vm_seq_ = maxSeq;
    if (globalFactContainer != 0) {
        global_fact_container_.store(globalFactContainer, std::memory_order_release);
    } else {
        uintptr_t best = 0;
        uint32_t bestSeq = 0;
        for (size_t i = 0; i < kMaxTrackedVms; ++i) {
            if (vms_[i].alive && vms_[i].seq >= bestSeq) {
                bestSeq = vms_[i].seq;
                best = vms_[i].lua_state;
            }
        }
        if (best != 0) {
            TryRefreshGlobalFactContainer(reinterpret_cast<void*>(best));
        }
    }
    eval_count_.store(evalCount, std::memory_order_relaxed);
    fact_writes_total_.store(factWrites, std::memory_order_relaxed);
    level_events_total_.store(levelEvents, std::memory_order_relaxed);
}

void NorthlightLua::ResetReloadState() {
    SrwExclusiveLock guard(lock_);
    for (size_t i = 0; i < kMaxTrackedVms; ++i) vms_[i] = TrackedLuaVm{};
    for (size_t i = 0; i < kFactRingCap; ++i) fact_ring_[i] = FactWriteRecord{};
    for (size_t i = 0; i < kLevelRingCap; ++i) level_ring_[i] = LevelLoadEventRecord{};
    next_vm_seq_ = 1;
    fact_write_seq_ = 0;
    level_write_seq_ = 0;
    global_fact_container_.store(0, std::memory_order_release);
    eval_count_.store(0, std::memory_order_relaxed);
    fact_writes_total_.store(0, std::memory_order_relaxed);
    level_events_total_.store(0, std::memory_order_relaxed);
}

// ---- Hooks ----

void __fastcall NorthlightLua::HookCoreGameRegister(void* luaState) {
    NorthlightLua& self = GetNorthlightLua();
    if (!self.active_.load(std::memory_order_acquire)) {
        self.coregame_hook_.unsafe_fastcall<void>(luaState);
        return;
    }
    InFlightGuard guard(self.in_flight_);
    self.RecordVm(reinterpret_cast<uintptr_t>(luaState), static_cast<uint32_t>(GetCurrentThreadId()));
    self.coregame_hook_.unsafe_fastcall<void>(luaState);
    self.TryRefreshGlobalFactContainer(luaState);
}

int __fastcall NorthlightLua::HookRegisterSystems(void* luaState) {
    NorthlightLua& self = GetNorthlightLua();
    if (!self.register_systems_hook_) return 0;
    auto* L = luaState;
    const int ret = self.register_systems_hook_.unsafe_fastcall<int>(luaState);
    if (!self.active_.load(std::memory_order_acquire) || !L) return ret;

    auto luaGetTop = ExeFn<LuaGetTopFn>(self.exe_base_, aw2::offsets::kLuaGetTop);
    auto luaType = ExeFn<LuaTypeFn>(self.exe_base_, aw2::offsets::kLuaType);
    auto luaPushValue = ExeFn<LuaPushValueFn>(self.exe_base_, aw2::offsets::kLuaPushValue);
    auto luaSetField = ExeFn<LuaSetFieldFn>(self.exe_base_, aw2::offsets::kLuaSetField);
    auto luaCheckStack = ExeFn<LuaCheckStackFn>(self.exe_base_, aw2::offsets::kLuaCheckStack);
    LuaStackGuard stackGuard(self.exe_base_, L);
    const int top = luaGetTop(L);
    if (top < 1) return ret;
    // nl_register_systems(system_names) — arg 1 is the plain array of system
    // name strings that systems.binlua builds (see its disassembly). Keeping it
    // costs one registry slot and lets a later probe read it without being in
    // this binding's frame.
    if (luaType(L, 1) == kLuaTTable && luaCheckStack(L, 8)) {
        luaPushValue(L, 1);
        luaSetField(L, aw2::offsets::kLuaRegistryIndex, "__aw2_systems");
        if (self.log_fn_) {
            char msg[192];
            std::snprintf(msg, sizeof(msg),
                          "[aw2_core] nl_register_systems captured arg1 table (top=%d) into registry",
                          top);
            self.log_fn_(msg);
        }
    } else if (self.log_fn_) {
        char msg[160];
        std::snprintf(msg, sizeof(msg),
                      "[aw2_core] nl_register_systems top=%d arg1 type=%d (not a table)",
                      top, luaType(L, 1));
        self.log_fn_(msg);
    }
    return ret;
}

void* __fastcall NorthlightLua::HookCreateScriptVM(void* a, void* b, void* c, void* d) {
    NorthlightLua& self = GetNorthlightLua();
    if (!self.active_.load(std::memory_order_acquire) || !self.create_vm_hook_) {
        return self.create_vm_hook_.unsafe_fastcall<void*>(a, b, c, d);
    }
    InFlightGuard guard(self.in_flight_);
    void* vm = self.create_vm_hook_.unsafe_fastcall<void*>(a, b, c, d);
    if (vm) {
        const uintptr_t ls = reinterpret_cast<uintptr_t>(vm);
        self.RecordVm(ls, static_cast<uint32_t>(GetCurrentThreadId()));
        if (self.log_fn_) {
            char msg[160];
            std::snprintf(msg, sizeof(msg),
                          "[aw2_core] CreateScriptVM -> lua_State=%s (tracked vms now include every world VM)",
                          HexPtr(reinterpret_cast<const void*>(ls)).c_str());
            self.log_fn_(msg);
        }
    }
    return vm;
}

void __fastcall NorthlightLua::HookLuaClose(void* luaState) {
    NorthlightLua& self = GetNorthlightLua();
    if (!self.active_.load(std::memory_order_acquire)) {
        self.lua_close_hook_.unsafe_fastcall<void>(luaState);
        return;
    }
    InFlightGuard guard(self.in_flight_);
    self.MarkVmClosed(reinterpret_cast<uintptr_t>(luaState));
    self.lua_close_hook_.unsafe_fastcall<void>(luaState);
}

void __fastcall NorthlightLua::HookLuaSetFact(
    void* luaState,
    uintptr_t storage,
    const uint64_t* factKeyPair,
    uint64_t unkR9,
    int argIdx
) {
    NorthlightLua& self = GetNorthlightLua();
    if (!self.active_.load(std::memory_order_acquire)) {
        self.lua_set_fact_hook_.unsafe_fastcall<void>(luaState, storage, factKeyPair, unkR9, argIdx);
        return;
    }
    InFlightGuard guard(self.in_flight_);

    self.TryRefreshGlobalFactContainer(luaState);
    uint64_t hash = 0;
    if (factKeyPair) {
        SafeReadU64Seh(reinterpret_cast<uintptr_t>(factKeyPair + 1), hash);
    }

    char keyBuf[128]{};
    if (luaState && hash != 0 && argIdx >= 2) {
        auto luaType = ExeFn<LuaTypeFn>(self.exe_base_, aw2::offsets::kLuaType);
        auto luaToLString = ExeFn<LuaToLStringFn>(self.exe_base_, aw2::offsets::kLuaToLString);
        const int keyIdx = argIdx - 1;
        if (luaType(luaState, keyIdx) == kLuaTString) {
            size_t klen = 0;
            const char* kstr = luaToLString(luaState, keyIdx, &klen);
            if (kstr && klen > 0) {
                self.RememberKeyHash(hash, kstr, klen);
                size_t cp = (klen < sizeof(keyBuf) - 1) ? klen : (sizeof(keyBuf) - 1);
                std::memcpy(keyBuf, kstr, cp);
                keyBuf[cp] = '\0';
            }
        }
        // Lightuserdata path is handled inline inside 0x1EFC610 without calling SetFactBool/Double/String/Vector.
        if (self.IsGlobalFactContainer(storage) && luaType(luaState, argIdx) == kLuaTLightUserdata) {
            auto luaToLightUserdata = ExeFn<LuaToLightUserdataFn>(self.exe_base_, aw2::offsets::kLuaToLightUserdata);
            void* p = luaToLightUserdata(luaState, argIdx);
            self.RecordFactWrite(hash, keyBuf[0] ? keyBuf : nullptr, 5, HexPtr(p).c_str(), 1);
        }
    }

    InFlightGuard luaFactGuard(self.in_lua_set_fact_);
    self.lua_set_fact_hook_.unsafe_fastcall<void>(luaState, storage, factKeyPair, unkR9, argIdx);
}

void __fastcall NorthlightLua::HookSetFactBool(
    uintptr_t container,
    const uint64_t* keyPair,
    uint64_t r8,
    const uint8_t* pVal,
    uint32_t flags
) {
    NorthlightLua& self = GetNorthlightLua();
    if (!self.active_.load(std::memory_order_acquire)) {
        self.set_fact_bool_hook_.unsafe_fastcall<void>(container, keyPair, r8, pVal, flags);
        return;
    }
    InFlightGuard guard(self.in_flight_);
    if (self.IsGlobalFactContainer(container) && keyPair) {
        uint64_t entityGuid = 0;
        uint64_t hash = 0;
        uint8_t val = 0;
        if (SafeReadU64Seh(reinterpret_cast<uintptr_t>(keyPair + 0), entityGuid) &&
            SafeReadU64Seh(reinterpret_cast<uintptr_t>(keyPair + 1), hash) &&
            SafeReadU8Seh(reinterpret_cast<uintptr_t>(pVal), val)) {
            const uint8_t fromLua = self.in_lua_set_fact_.load(std::memory_order_relaxed) > 0 ? 1 : 0;
            if (entityGuid == 0) {
                self.RecordFactWrite(hash, nullptr, 1, val ? "true" : "false", fromLua);
            } else {
                self.RecordEntityFactWrite(entityGuid, hash, nullptr, 1, val ? "true" : "false", fromLua);
            }
        }
    }
    self.set_fact_bool_hook_.unsafe_fastcall<void>(container, keyPair, r8, pVal, flags);
}

void __fastcall NorthlightLua::HookSetFactDouble(
    uintptr_t container,
    const uint64_t* keyPair,
    uint64_t r8,
    const double* pVal,
    uint32_t flags
) {
    NorthlightLua& self = GetNorthlightLua();
    if (!self.active_.load(std::memory_order_acquire)) {
        self.set_fact_double_hook_.unsafe_fastcall<void>(container, keyPair, r8, pVal, flags);
        return;
    }
    InFlightGuard guard(self.in_flight_);
    if (self.IsGlobalFactContainer(container) && keyPair) {
        uint64_t entityGuid = 0;
        uint64_t hash = 0;
        double val = 0.0;
        if (SafeReadU64Seh(reinterpret_cast<uintptr_t>(keyPair + 0), entityGuid) &&
            SafeReadU64Seh(reinterpret_cast<uintptr_t>(keyPair + 1), hash) &&
            SafeReadDoubleSeh(reinterpret_cast<uintptr_t>(pVal), val)) {
            char vbuf[64];
            std::snprintf(vbuf, sizeof(vbuf), "%.17g", val);
            const uint8_t fromLua = self.in_lua_set_fact_.load(std::memory_order_relaxed) > 0 ? 1 : 0;
            if (entityGuid == 0) {
                self.RecordFactWrite(hash, nullptr, 2, vbuf, fromLua);
            } else {
                self.RecordEntityFactWrite(entityGuid, hash, nullptr, 2, vbuf, fromLua);
            }
        }
    }
    self.set_fact_double_hook_.unsafe_fastcall<void>(container, keyPair, r8, pVal, flags);
}

void __fastcall NorthlightLua::HookSetFactString(
    uintptr_t container,
    const uint64_t* keyPair,
    uint64_t r8,
    const void* pSlice,
    uint32_t flags
) {
    NorthlightLua& self = GetNorthlightLua();
    if (!self.active_.load(std::memory_order_acquire)) {
        self.set_fact_string_hook_.unsafe_fastcall<void>(container, keyPair, r8, pSlice, flags);
        return;
    }
    InFlightGuard guard(self.in_flight_);
    if (self.IsGlobalFactContainer(container) && keyPair) {
        uint64_t entityGuid = 0;
        uint64_t hash = 0;
        char sbuf[96]{};
        if (SafeReadU64Seh(reinterpret_cast<uintptr_t>(keyPair + 0), entityGuid) &&
            SafeReadU64Seh(reinterpret_cast<uintptr_t>(keyPair + 1), hash) &&
            SafeReadSliceSeh(reinterpret_cast<uintptr_t>(pSlice), sbuf, sizeof(sbuf))) {
            std::string clean = SanitizeUtf8(sbuf, std::strlen(sbuf));
            const uint8_t fromLua = self.in_lua_set_fact_.load(std::memory_order_relaxed) > 0 ? 1 : 0;
            if (entityGuid == 0) {
                self.RecordFactWrite(hash, nullptr, 3, clean.c_str(), fromLua);
            } else {
                self.RecordEntityFactWrite(entityGuid, hash, nullptr, 3, clean.c_str(), fromLua);
            }
        }
    }
    self.set_fact_string_hook_.unsafe_fastcall<void>(container, keyPair, r8, pSlice, flags);
}

void __fastcall NorthlightLua::HookSetFactVector(
    uintptr_t container,
    const uint64_t* keyPair,
    uint64_t r8,
    const float* pVec4,
    uint32_t flags
) {
    NorthlightLua& self = GetNorthlightLua();
    if (!self.active_.load(std::memory_order_acquire)) {
        self.set_fact_vector_hook_.unsafe_fastcall<void>(container, keyPair, r8, pVec4, flags);
        return;
    }
    InFlightGuard guard(self.in_flight_);
    if (self.IsGlobalFactContainer(container) && keyPair) {
        uint64_t hash = 0;
        float v[4]{};
        if (SafeReadU64Seh(reinterpret_cast<uintptr_t>(keyPair + 1), hash) &&
            SafeReadVec4Seh(reinterpret_cast<uintptr_t>(pVec4), v)) {
            char vbuf[96];
            std::snprintf(vbuf, sizeof(vbuf), "(%.3f, %.3f, %.3f, %.3f)", v[0], v[1], v[2], v[3]);
            self.RecordFactWrite(hash, nullptr, 4, vbuf, 0);
        }
    }
    self.set_fact_vector_hook_.unsafe_fastcall<void>(container, keyPair, r8, pVec4, flags);
}

void __fastcall NorthlightLua::HookLoadingLevelEnter(uintptr_t stateObj) {
    NorthlightLua& self = GetNorthlightLua();
    if (!self.active_.load(std::memory_order_acquire)) {
        self.load_enter_hook_.unsafe_fastcall<void>(stateObj);
        return;
    }
    InFlightGuard guard(self.in_flight_);
    self.is_loading_level_.store(true, std::memory_order_release);
    // Do NOT clear cs_home_ on same-world episode transitions (e.g. cauldronlake -> brightfalls):
    // cs_saga / cs_wake are persistent across episodes in gameworld and stay where co-op last moved them,
    // so clearing cs_home_ would cause the next episode to record the old street position as the Mind Place cabin home!
    // cs_home_ is automatically replaced whenever the entity GUID changes or when returning to Main Menu.
    uint64_t stateVal = 0;
    SafeReadU64Seh(stateObj + 0x1D0, stateVal);
    self.RecordLevelEvent(1, static_cast<uint32_t>(stateVal >> 32));
    self.load_enter_hook_.unsafe_fastcall<void>(stateObj);
}

void __fastcall NorthlightLua::HookLoadingLevelExit(uintptr_t stateObj) {
    NorthlightLua& self = GetNorthlightLua();
    if (!self.active_.load(std::memory_order_acquire)) {
        self.load_exit_hook_.unsafe_fastcall<void>(stateObj);
        return;
    }
    InFlightGuard guard(self.in_flight_);
    uint64_t stateVal = 0;
    SafeReadU64Seh(stateObj + 0x1D0, stateVal);
    self.RecordLevelEvent(2, static_cast<uint32_t>(stateVal >> 32));
    self.load_exit_hook_.unsafe_fastcall<void>(stateObj);
    self.is_loading_level_.store(false, std::memory_order_release);
}

int __fastcall NorthlightLua::HookBfAvatarId(void* luaState) {
    NorthlightLua& self = GetNorthlightLua();
    if (!self.active_.load(std::memory_order_acquire)) {
        return self.avatar_id_hook_.unsafe_fastcall<int>(luaState);
    }
    InFlightGuard guard(self.in_flight_);
    if (luaState && self.exe_base_ != 0) {
        auto luaGetTop = ExeFn<LuaGetTopFn>(self.exe_base_, aw2::offsets::kLuaGetTop);
        auto luaType = ExeFn<LuaTypeFn>(self.exe_base_, aw2::offsets::kLuaType);
        auto luaToLString = ExeFn<LuaToLStringFn>(self.exe_base_, aw2::offsets::kLuaToLString);
        auto luaToBoolean = ExeFn<LuaToBooleanFn>(self.exe_base_, aw2::offsets::kLuaToBoolean);
        // Synchronously restore Mind Place / Writer's Room character back to its cabin home transform BEFORE
        // bf.avatar_id('saga_character_space' / 'wake_character_space') switches the camera, preventing the white screen!
        if (luaGetTop(luaState) >= 1 && luaType(luaState, 1) == kLuaTString) {
            size_t len0 = 0;
            const char* name0 = luaToLString(luaState, 1, &len0);
            if (name0 && len0 > 0) {
                if (len0 == 20 && std::memcmp(name0, "saga_character_space", 20) == 0) {
                    self.RestoreCharacterSpaceEntityEcs(false);
                } else if (len0 == 20 && std::memcmp(name0, "wake_character_space", 20) == 0) {
                    self.RestoreCharacterSpaceEntityEcs(true);
                }
            }
        }
        // playable_character_selector.binlua calls bf.avatar_id(name, true, false) right before
        // unloading the other protagonist streaming units:
        //   select_saga():                unload(wake_su) [1], unload(non_persistent_wake_su) [2]
        //   select_wake():                unload(saga_su) [1], unload(non_persistent_wake_su) [2]
        //   select_non_persistent_wake(): unload(saga_su) [1], unload(wake_su) [2]
        //   select_nightingale():         unload(saga_su) [1], unload(wake_su) [2], unload(npw_su) [3]
        // Allowing unload #1 (the previously active protagonist) cleanly detaches its camera &
        // player-controller rig so switching Saga <-> Alan NEVER causes camera ownership conflicts,
        // while redirecting the final unload to load keeps a full-3D partner avatar streamed in!
        if (luaGetTop(luaState) >= 2 &&
            luaType(luaState, 1) == kLuaTString &&
            luaToBoolean(luaState, 2) != 0) {
            size_t len = 0;
            const char* name = luaToLString(luaState, 1, &len);
            if (name && len > 0) {
                int32_t skip = 0;
                int32_t budget = 0;
                if ((len == 4 && std::memcmp(name, "saga", 4) == 0) ||
                    (len == 4 && std::memcmp(name, "wake", 4) == 0) ||
                    (len == 19 && std::memcmp(name, "non_persistent_wake", 19) == 0)) {
                    skip = 1;
                    budget = 1;
                } else if (len == 11 && std::memcmp(name, "nightingale", 11) == 0) {
                    skip = 2;
                    budget = 1;
                }
                if (budget > 0) {
                    self.avatar_switch_frame_.store(
                        self.current_frame_.load(std::memory_order_relaxed),
                        std::memory_order_relaxed);
                    self.avatar_unload_skip_count_.store(skip, std::memory_order_release);
                    self.avatar_unload_redirect_budget_.store(budget, std::memory_order_release);
                }
            }
        }
    }
    return self.avatar_id_hook_.unsafe_fastcall<int>(luaState);
}

int __fastcall NorthlightLua::HookLayerPreloadStreamingUnit(void* luaState) {
    NorthlightLua& self = GetNorthlightLua();
    if (!self.active_.load(std::memory_order_acquire)) {
        return self.layer_preload_su_hook_.unsafe_fastcall<int>(luaState);
    }
    InFlightGuard guard(self.in_flight_);
    if (luaState && self.exe_base_ != 0) {
        auto luaGetTop = ExeFn<LuaGetTopFn>(self.exe_base_, aw2::offsets::kLuaGetTop);
        auto luaType = ExeFn<LuaTypeFn>(self.exe_base_, aw2::offsets::kLuaType);
        auto luaToLightUserdata = ExeFn<LuaToLightUserdataFn>(self.exe_base_, aw2::offsets::kLuaToLightUserdata);
        // mind_place_streamer.binlua & room_controller.binlua call nl_layer_preload_streaming_unit(self)
        // when the player is outside Mind Place / Writer's Room (keeping lights preloaded separately via arg1 != self).
        // Redirecting ONLY the self-preload call to nl_layer_load_streaming_unit keeps cs_saga / cs_wake
        // active_in_world=true so Same-Protagonist Saga+Saga renders a full 3D second Saga in the physical world!
        if (luaGetTop(luaState) == 1 && luaType(luaState, 1) == kLuaTLightUserdata) {
            void* arg1 = luaToLightUserdata(luaState, 1);
            uintptr_t ctx = 0;
            uint64_t activeScript = 0;
            if (arg1 != nullptr &&
                SafeReadPtrSeh(reinterpret_cast<uintptr_t>(luaState) + 0x78, ctx) && ctx != 0 &&
                SafeReadU64Seh(ctx + 0x18, activeScript) && activeScript != 0 && activeScript != 0x100ULL &&
                reinterpret_cast<uint64_t>(arg1) == activeScript) {
                self.preload_su_redirected_.fetch_add(1, std::memory_order_relaxed);
                self.preload_self_seen_.fetch_add(1, std::memory_order_relaxed);
                self.last_mp_unit_.store(reinterpret_cast<uintptr_t>(arg1), std::memory_order_release);
                self.last_mp_unit_vm_.store(reinterpret_cast<uintptr_t>(luaState), std::memory_order_release);
                // Do NOT write to kLuaPseudoGlobalsIndex here: Northlight freezes L->gt (readonly),
                // so lua_setfield throws a lua_error and aborts the hook before kNlLayerLoadSU runs!
                return ExeFn<LuaCFunction>(self.exe_base_, aw2::offsets::kNlLayerLoadSU)(luaState);
            } else {
                self.preload_other_seen_.fetch_add(1, std::memory_order_relaxed);
            }
        }
    }
    return self.layer_preload_su_hook_.unsafe_fastcall<int>(luaState);
}

int __fastcall NorthlightLua::HookLayerLoadStreamingUnit(void* luaState) {
    NorthlightLua& self = GetNorthlightLua();
    if (!self.active_.load(std::memory_order_acquire)) {
        return self.layer_load_su_hook_.unsafe_fastcall<int>(luaState);
    }
    InFlightGuard guard(self.in_flight_);
    if (luaState && self.exe_base_ != 0) {
        auto luaGetTop = ExeFn<LuaGetTopFn>(self.exe_base_, aw2::offsets::kLuaGetTop);
        auto luaType = ExeFn<LuaTypeFn>(self.exe_base_, aw2::offsets::kLuaType);
        auto luaToLightUserdata = ExeFn<LuaToLightUserdataFn>(self.exe_base_, aw2::offsets::kLuaToLightUserdata);
        if (luaGetTop && luaType && luaToLightUserdata &&
            luaGetTop(luaState) >= 1 && luaType(luaState, 1) == kLuaTLightUserdata) {
            void* arg1 = luaToLightUserdata(luaState, 1);
            uintptr_t ctx = 0;
            uint64_t activeScript = 0;
            if (arg1 != nullptr &&
                SafeReadPtrSeh(reinterpret_cast<uintptr_t>(luaState) + 0x78, ctx) && ctx != 0 &&
                SafeReadU64Seh(ctx + 0x18, activeScript) && activeScript != 0 && activeScript != 0x100ULL &&
                reinterpret_cast<uint64_t>(arg1) == activeScript) {
                self.load_self_seen_.fetch_add(1, std::memory_order_relaxed);
                self.last_mp_load_unit_.store(reinterpret_cast<uintptr_t>(arg1), std::memory_order_release);
                self.last_mp_unit_.store(reinterpret_cast<uintptr_t>(arg1), std::memory_order_release);
                self.last_mp_unit_vm_.store(reinterpret_cast<uintptr_t>(luaState), std::memory_order_release);
            } else {
                self.load_other_seen_.fetch_add(1, std::memory_order_relaxed);
            }
        }
    }
    return self.layer_load_su_hook_.unsafe_fastcall<int>(luaState);
}

int __fastcall NorthlightLua::HookLayerUnloadStreamingUnit(void* luaState) {
    NorthlightLua& self = GetNorthlightLua();
    if (!self.active_.load(std::memory_order_acquire)) {
        return self.layer_unload_su_hook_.unsafe_fastcall<int>(luaState);
    }
    InFlightGuard guard(self.in_flight_);
    // Record self-unloads of the character-space streaming units. The unit is
    // captured here as well as on preload: during an episode transition the
    // engine may unload it after the last preload, and the fresh handle is the
    // one a post-transition rearm must load.
    if (luaState && self.exe_base_ != 0) {
        auto luaGetTop = ExeFn<LuaGetTopFn>(self.exe_base_, aw2::offsets::kLuaGetTop);
        auto luaType = ExeFn<LuaTypeFn>(self.exe_base_, aw2::offsets::kLuaType);
        auto luaToLightUserdata = ExeFn<LuaToLightUserdataFn>(self.exe_base_, aw2::offsets::kLuaToLightUserdata);
        if (luaGetTop && luaType && luaToLightUserdata &&
            luaGetTop(luaState) >= 1 && luaType(luaState, 1) == kLuaTLightUserdata) {
            void* arg1 = luaToLightUserdata(luaState, 1);
            uintptr_t ctx = 0;
            uint64_t activeScript = 0;
            if (arg1 != nullptr &&
                SafeReadPtrSeh(reinterpret_cast<uintptr_t>(luaState) + 0x78, ctx) && ctx != 0 &&
                SafeReadU64Seh(ctx + 0x18, activeScript) && activeScript != 0 && activeScript != 0x100ULL &&
                reinterpret_cast<uint64_t>(arg1) == activeScript) {
                self.unload_self_seen_.fetch_add(1, std::memory_order_relaxed);
                self.last_mp_unload_unit_.store(reinterpret_cast<uintptr_t>(arg1), std::memory_order_release);
                self.last_mp_unit_.store(reinterpret_cast<uintptr_t>(arg1), std::memory_order_release);
                self.last_mp_unit_vm_.store(reinterpret_cast<uintptr_t>(luaState), std::memory_order_release);
            }
        }
    }
    const int32_t skip = self.avatar_unload_skip_count_.load(std::memory_order_acquire);
    const int32_t budget = self.avatar_unload_redirect_budget_.load(std::memory_order_acquire);
    if ((skip > 0 || budget > 0) && luaState && self.exe_base_ != 0) {
        const uint64_t curFrame = self.current_frame_.load(std::memory_order_relaxed);
        const uint64_t swFrame = self.avatar_switch_frame_.load(std::memory_order_relaxed);
        if (curFrame == swFrame) {
            if (skip > 0) {
                self.avatar_unload_skip_count_.fetch_sub(1, std::memory_order_acq_rel);
                // Allow native unload of previous active protagonist to cleanly release its camera rig!
                return self.layer_unload_su_hook_.unsafe_fastcall<int>(luaState);
            }
            if (budget > 0) {
                self.avatar_unload_redirect_budget_.fetch_sub(1, std::memory_order_acq_rel);
                self.avatar_unloads_redirected_.fetch_add(1, std::memory_order_relaxed);
                // Redirect partner streaming unit unload -> load so the 3D co-op partner stays loaded!
                return ExeFn<LuaCFunction>(self.exe_base_, aw2::offsets::kNlLayerLoadSU)(luaState);
            }
        } else {
            self.avatar_unload_skip_count_.store(0, std::memory_order_release);
            self.avatar_unload_redirect_budget_.store(0, std::memory_order_release);
        }
    }
    return self.layer_unload_su_hook_.unsafe_fastcall<int>(luaState);
}

int __fastcall NorthlightLua::HookGameStartEpisode(void* luaState) {
    NorthlightLua& self = GetNorthlightLua();
    if (!self.active_.load(std::memory_order_acquire)) {
        return self.start_episode_hook_.unsafe_fastcall<int>(luaState);
    }
    InFlightGuard guard(self.in_flight_);
    if (luaState && self.exe_base_ != 0) {
        auto luaGetTop = ExeFn<LuaGetTopFn>(self.exe_base_, aw2::offsets::kLuaGetTop);
        auto luaType = ExeFn<LuaTypeFn>(self.exe_base_, aw2::offsets::kLuaType);
        auto luaToLString = ExeFn<LuaToLStringFn>(self.exe_base_, aw2::offsets::kLuaToLString);
        const int top = luaGetTop(luaState);
        if (top >= 1 && luaType(luaState, 1) == kLuaTString) {
            size_t epLen = 0;
            const char* epPtr = luaToLString(luaState, 1, &epLen);
            std::string epStr = (epPtr && epLen > 0) ? std::string(epPtr, epLen) : std::string();
            std::string jpStr;
            if (top >= 2 && luaType(luaState, 2) == kLuaTString) {
                size_t jpLen = 0;
                const char* jpPtr = luaToLString(luaState, 2, &jpLen);
                if (jpPtr && jpLen > 0) jpStr.assign(jpPtr, jpLen);
            }
            if (!epStr.empty()) {
                SrwExclusiveLock lockGuard(self.lock_);
                self.last_requested_episode_ = std::move(epStr);
                self.last_requested_jp_ = std::move(jpStr);
            }
        }
    }
    return self.start_episode_hook_.unsafe_fastcall<int>(luaState);
}

// ---- Luau Evaluation & Queries (Main Thread) ----

bool NorthlightLua::EvalLuau(const std::string& code, std::string& outJson, std::string& outErr) {
    return EvalLuauOnVm(ActiveLuaState(), code, outJson, outErr);
}

std::vector<uintptr_t> NorthlightLua::LiveVmStates() const {
    std::vector<uintptr_t> out;
    auto pushUnique = [&](uintptr_t addr) {
        if (addr == 0 || !ValidateLuaStatePointer(addr)) return;
        for (uintptr_t have : out) {
            if (have == addr) return;
        }
        out.push_back(addr);
    };
    WorldHandles mw{};
    if (ResolveWorldHandles(aw2::offsets::kGlobalMainWorldPtr, mw)) {
        pushUnique(mw.lua_state);
    }
    WorldHandles tw{};
    if (ResolveWorldHandles(aw2::offsets::kGlobalTimelineWorldPtr, tw)) {
        pushUnique(tw.lua_state);
    }
    {
        SrwSharedLock guard(lock_);
        for (size_t i = 0; i < kMaxTrackedVms; ++i) {
            if (vms_[i].alive) pushUnique(vms_[i].lua_state);
        }
    }
    return out;
}

bool NorthlightLua::RearmMindPlace(std::string& outDetail) {
    outDetail.clear();
    if (!IsOnMainThread()) {
        outDetail = "RearmMindPlace called off main thread";
        return false;
    }
    nlohmann::json detail;
    const uintptr_t unit = last_mp_unit_.load(std::memory_order_acquire);
    const uintptr_t unitVm = last_mp_unit_vm_.load(std::memory_order_acquire);
    detail["unit"] = HexPtr(reinterpret_cast<const void*>(unit));
    detail["unit_vm"] = HexPtr(reinterpret_cast<const void*>(unitVm));
    detail["last_load_unit"] = HexPtr(reinterpret_cast<const void*>(last_mp_load_unit_.load(std::memory_order_acquire)));
    detail["last_unload_unit"] = HexPtr(reinterpret_cast<const void*>(last_mp_unload_unit_.load(std::memory_order_acquire)));
    detail["preload_self_seen"] = preload_self_seen_.load(std::memory_order_relaxed);
    detail["preload_other_seen"] = preload_other_seen_.load(std::memory_order_relaxed);
    detail["load_self_seen"] = load_self_seen_.load(std::memory_order_relaxed);
    detail["load_other_seen"] = load_other_seen_.load(std::memory_order_relaxed);
    detail["unload_self_seen"] = unload_self_seen_.load(std::memory_order_relaxed);
    detail["mp_unit_global_sets"] = mp_unit_global_sets_.load(std::memory_order_relaxed);

    if (unit == 0) {
        detail["err"] = "no captured mind-place streaming unit";
        outDetail = detail.dump();
        return false;
    }

    uintptr_t targetVm = (unitVm != 0 && ValidateLuaStatePointer(unitVm)) ? unitVm : ActiveLuaState();
    detail["target_vm"] = HexPtr(reinterpret_cast<const void*>(targetVm));
    if (targetVm == 0 || !ValidateLuaStatePointer(targetVm)) {
        detail["err"] = "no valid gameplay lua_State";
        outDetail = detail.dump();
        return false;
    }

    // Call nl_layer_load_streaming_unit(unit) directly via Luau C-API without touching
    // Northlight's readonly global table: push function via lua_getfield, push lightuserdata
    // into top TValue slot (stride 0x18, val @ +0x00, tt=2 @ +0x10), then lua_pcall(L, 1, 0, 0).
    void* L = reinterpret_cast<void*>(targetVm);
    WorldHandles mw{};
    ResolveWorldHandles(aw2::offsets::kGlobalMainWorldPtr, mw);
    ScopedLuaWorldContext worldCtx(L, mw.ecs_world, mw.ctx_singleton8, mw.global_fact_container);
    uint64_t savedActiveScript = 0;
    bool boundActiveScript = false;
    if (worldCtx.bound && worldCtx.userdata != 0) {
        savedActiveScript = *reinterpret_cast<uint64_t*>(worldCtx.userdata + 0x18);
        *reinterpret_cast<uint64_t*>(worldCtx.userdata + 0x18) = static_cast<uint64_t>(unit);
        boundActiveScript = true;
    }
    struct ActiveScriptRestore {
        uintptr_t ud;
        uint64_t saved;
        bool active;
        ~ActiveScriptRestore() {
            if (active && ud != 0) {
                *reinterpret_cast<uint64_t*>(ud + 0x18) = saved;
            }
        }
    } scriptRestore{worldCtx.userdata, savedActiveScript, boundActiveScript};
    LuaStackGuard stackGuard(exe_base_, L);

    auto luaCheckStack = ExeFn<LuaCheckStackFn>(exe_base_, aw2::offsets::kLuaCheckStack);
    auto luaGetField = ExeFn<LuaGetFieldFn>(exe_base_, aw2::offsets::kLuaGetField);
    auto luaType = ExeFn<LuaTypeFn>(exe_base_, aw2::offsets::kLuaType);
    auto luaPushNil = ExeFn<LuaPushNilFn>(exe_base_, aw2::offsets::kLuaPushNil);
    auto luaPcall = ExeFn<LuaPcallFn>(exe_base_, aw2::offsets::kLuaPcall);
    auto luaToLString = ExeFn<LuaToLStringFn>(exe_base_, aw2::offsets::kLuaToLString);

    if (!luaCheckStack || !luaGetField || !luaType || !luaPushNil || !luaPcall) {
        detail["err"] = "missing Luau C-API fn";
        outDetail = detail.dump();
        return false;
    }
    luaCheckStack(L, 4);
    luaGetField(L, aw2::offsets::kLuaPseudoGlobalsIndex, "nl_layer_load_streaming_unit");
    const int fnType = luaType(L, -1);
    detail["fn_type"] = fnType;
    if (fnType != 7 /* LUA_TFUNCTION */) {
        detail["err"] = "nl_layer_load_streaming_unit not a function";
        outDetail = detail.dump();
        return false;
    }
    luaPushNil(L);
    uintptr_t topPtr = 0;
    if (!SafeReadPtrSeh(reinterpret_cast<uintptr_t>(L) + 0x08, topPtr) || topPtr < 0x10000) {
        detail["err"] = "invalid L->top";
        outDetail = detail.dump();
        return false;
    }
    uint8_t* slot = reinterpret_cast<uint8_t*>(topPtr - 0x18);
    *reinterpret_cast<uint64_t*>(slot + 0x00) = static_cast<uint64_t>(unit);
    *reinterpret_cast<uint64_t*>(slot + 0x08) = 0;
    *reinterpret_cast<int32_t*>(slot + 0x10) = kLuaTLightUserdata;
    *reinterpret_cast<int32_t*>(slot + 0x14) = 0;

    const int rc = luaPcall(L, 1, 0, 0);
    detail["pcall_rc"] = rc;
    if (rc != kLuaOk) {
        size_t len = 0;
        const char* msg = luaToLString ? luaToLString(L, -1, &len) : nullptr;
        detail["pcall_err"] = msg ? SanitizeUtf8(msg, len) : "pcall error";
        outDetail = detail.dump();
        return false;
    }
    detail["loaded"] = true;
    outDetail = detail.dump();
    return true;
}

bool NorthlightLua::EvalLuauOnVm(uintptr_t lAddr, const std::string& code, std::string& outJson, std::string& outErr) {
    const uint32_t tid = static_cast<uint32_t>(GetCurrentThreadId());
    const uint32_t mainTid = main_thread_id_.load(std::memory_order_relaxed);
    if (mainTid != 0 && tid != mainTid) {
        outErr = "EvalLuau called off main thread";
        return false;
    }
    if (code.find("nl_game_save(") != std::string::npos &&
        GetNetworkSession().TryInterceptGuestLuaSave()) {
        outJson = "false";
        return true;
    }
    if (lAddr == 0 || !ValidateLuaStatePointer(lAddr)) {
        outErr = "no active gameplay lua_State";
        return false;
    }

    void* L = reinterpret_cast<void*>(lAddr);
    TryRefreshGlobalFactContainer(L);
    WorldHandles mw{};
    ResolveWorldHandles(aw2::offsets::kGlobalMainWorldPtr, mw);
    // Bind the Lua world context of the VM being evaluated, not always the
    // main world: the character-space controller may run on the timeline VM.
    // A VM that matches neither world runs unbound (ScopedLuaWorldContext
    // stays inert when ecsWorld == 0).
    WorldHandles use{};
    if (lAddr == mw.lua_state) {
        use = mw;
    } else {
        WorldHandles tw{};
        if (ResolveWorldHandles(aw2::offsets::kGlobalTimelineWorldPtr, tw) && lAddr == tw.lua_state) {
            use = tw;
        } else if (mw.global_fact_container != 0) {
            use.global_fact_container = mw.global_fact_container;
        } else {
            use.global_fact_container = global_fact_container_.load(std::memory_order_acquire);
        }
    }
    ScopedLuaWorldContext worldCtx(L, use.ecs_world, use.ctx_singleton8, use.global_fact_container);
    LuaStackGuard stackGuard(exe_base_, L);

    auto compileAndLoad = ExeFn<CompileAndLoadLuauFn>(exe_base_, aw2::offsets::kCompileAndLoadLuau);
    auto rStringDtor = ExeFn<RStringDtorFn>(exe_base_, aw2::offsets::kRStringDtor);
    auto luaPcall = ExeFn<LuaPcallFn>(exe_base_, aw2::offsets::kLuaPcall);
    auto luaToLString = ExeFn<LuaToLStringFn>(exe_base_, aw2::offsets::kLuaToLString);
    auto luaGetTop = ExeFn<LuaGetTopFn>(exe_base_, aw2::offsets::kLuaGetTop);

    NorthlightString256 compileErr{};
    const bool compiled = compileAndLoad(
        L,
        code.data(),
        code.size(),
        "=aw2_rpc",
        &compileErr,
        0,
        0x0000000100000001ULL
    );
    const std::string errStr = compileErr.ToStdString();
    rStringDtor(&compileErr);

    if (!compiled) {
        outErr = errStr.empty() ? "compile error" : SanitizeUtf8(errStr.data(), errStr.size());
        return false;
    }

    const int rc = luaPcall(L, 0, 1, 0);
    if (rc != kLuaOk) {
        size_t len = 0;
        const char* msg = luaToLString(L, -1, &len);
        outErr = msg ? SanitizeUtf8(msg, len) : "runtime error";
        return false;
    }

    eval_count_.fetch_add(1, std::memory_order_relaxed);
    nlohmann::json val = (luaGetTop(L) > stackGuard.saved_top)
        ? LuaValueToJson(exe_base_, L, -1, 0)
        : nlohmann::json(nullptr);
    outJson = val.dump();
    return true;
}

bool NorthlightLua::TryMindPlaceCleanExit(std::string& outMethod, std::string& outDetail) {
    outMethod.clear();
    outDetail.clear();
    if (!IsOnMainThread()) {
        outDetail = "TryMindPlaceCleanExit called off main thread";
        return false;
    }
    // One Luau probe per VM: report controller entry-point types, then pcall
    // the first real controller function found with (false, true, false) --
    // the same args the T2 probe used. Known controller tables first, then an
    // exhaustive _G table scan so an unknown global name still resolves.
    // switch_avatar_to is deliberately NOT called: its parameter is the target
    // space name, not the (bool, bool, bool) triple, so invoking it would be a
    // product guess. No fact/teleport fallback here either.
    static constexpr const char* kCleanExitProbe = R"LUA(
local out = {types={}, attempts={}, require={}}
-- Only VMs that carry the gameplay Luau API are touched at all; probing the
-- others (menu/audio) crashed the game in attempts 6-7.
if type(nl_global_fact) ~= 'function' then
  out.skipped_not_gameplay = true
  out.ok = false
  return out
end
-- The controller module may not be loaded in the forced-entry state: every
-- other character_space module SETGLOBALs into the script system's shared
-- table, so loading it with the engine's own require should make its entry
-- points visible. This is the game's loader, not a fallback guess.
-- Loader calls (require / require_system) are deliberately absent: pointing them
-- at menu/audio VMs crashed the game (attempt 6). Read-only type checks only.
out.types.t_request = type(request_transition)
out.types.t_manual = type(manual_switch_to_real_world)
out.types.t_switch = type(switch_avatar_to)
out.types.t_cs = type(character_space)
out.types.t_mpc = type(mind_place_controller)
out.types.t_csc = type(characterspace_controller)
out.types.t_streamer = type(characterspace_streamer)
out.types.t_to_real = type(transition_to_realworld)
out.types.t_to_cs = type(transition_to_characterspace)
local function field_fn(t, name)
  if type(t) ~= 'table' then return nil end
  local ok, v = pcall(function() return t[name] end)
  if ok and type(v) == 'function' then return v end
  return nil
end
local function try_call(via, fn)
  local ok, err = pcall(fn, false, true, false)
  local row = {via=via, ok=ok}
  if not ok then row.err = tostring(err) end
  table.insert(out.attempts, row)
  return ok
end
if type(manual_switch_to_real_world) == 'function' then
  if try_call('global.manual_switch_to_real_world', manual_switch_to_real_world) then
    out.called = 'global.manual_switch_to_real_world'; out.ok = true
  end
end
if out.ok ~= true and type(request_transition) == 'function' then
  if try_call('global.request_transition', request_transition) then
    out.called = 'global.request_transition'; out.ok = true
  end
end
-- The controller script itself SETGLOBALs its own transition functions
-- (characterspace_controller.binlua: SETGLOBAL transition_to_realworld at
-- L171/L623, transition_to_characterspace at L140/L616). Those are the real
-- cleanup path request_transition delegates to; call them with the same
-- "inside" flag request_transition passes (boolean first arg).
if out.ok ~= true and type(transition_to_realworld) == 'function' then
  local ok, err = pcall(transition_to_realworld, true)
  local row = {via='global.transition_to_realworld', ok=ok}
  if not ok then row.err = tostring(err) end
  table.insert(out.attempts, row)
  if ok then out.called = 'global.transition_to_realworld'; out.ok = true end
end
if out.ok ~= true and type(transition_to_characterspace) == 'function' then
  local ok, err = pcall(transition_to_characterspace, true)
  local row = {via='global.transition_to_characterspace', ok=ok}
  if not ok then row.err = tostring(err) end
  table.insert(out.attempts, row)
  if ok then out.called = 'global.transition_to_characterspace'; out.ok = true end
end
if out.ok ~= true then
  local known = {'character_space','mind_place_controller','characterspace_controller','characterspace_streamer'}
  for _, name in ipairs(known) do
    if out.ok == true then break end
    local okg, t = pcall(function() return _G[name] end)
    if okg and type(t) == 'table' then
      local f = field_fn(t, 'manual_switch_to_real_world')
      if f ~= nil then
        if try_call(name .. '.manual_switch_to_real_world', f) then
          out.called = name .. '.manual_switch_to_real_world'; out.ok = true
        end
      else
        local g = field_fn(t, 'request_transition')
        if g ~= nil then
          if try_call(name .. '.request_transition', g) then
            out.called = name .. '.request_transition'; out.ok = true
          end
        end
      end
    end
  end
end
if out.ok ~= true then
  local okG, G = pcall(function() return _G end)
  if okG and type(G) == 'table' then
    local okP, hit = pcall(function()
      for k, v in pairs(G) do
        if type(v) == 'table' then
          local f = field_fn(v, 'manual_switch_to_real_world')
          if f ~= nil then
            if try_call('scan:' .. tostring(k) .. '.manual_switch_to_real_world', f) then return true end
          else
            local g = field_fn(v, 'request_transition')
            if g ~= nil then
              if try_call('scan:' .. tostring(k) .. '.request_transition', g) then return true end
            end
          end
        end
      end
      return false
    end)
    if okP and hit == true then
      out.called = out.attempts[#out.attempts].via; out.ok = true
    else
      if not okP then out.scan_err = tostring(hit) end
      out.ok = false
    end
  else
    out.ok = false
  end
end
if out.ok ~= true then out.ok = false end
-- Handle probing lives in ScanControllerSurface only: the require('bigfish')
-- call it used here crashed the game when run on menu/audio VMs (attempt 7).
local okT, tv = pcall(nl_global_fact, 'character_space/transition_status')
if okT then out.post_transition_status = tv end
local okP, pv = pcall(nl_global_fact, 'character_space/player_position')
if okP then out.post_player_position = pv end
local okI, iv = pcall(nl_global_fact, 'character_space/in_character_space')
if okI then out.post_in_character_space = iv end
return out
)LUA";

    const std::vector<uintptr_t> vms = LiveVmStates();
    nlohmann::json detail;
    detail["vm_count"] = vms.size();
    nlohmann::json vmRows = nlohmann::json::array();
    for (uintptr_t vm : vms) {
        nlohmann::json row;
        row["lua_state"] = HexPtr(reinterpret_cast<const void*>(vm));
        std::string resJson, resErr;
        if (!EvalLuauOnVm(vm, kCleanExitProbe, resJson, resErr)) {
            row["eval_ok"] = false;
            row["eval_err"] = resErr;
            vmRows.push_back(std::move(row));
            continue;
        }
        row["eval_ok"] = true;
        const nlohmann::json scan = nlohmann::json::parse(resJson, nullptr, false);
        row["scan"] = scan;
        vmRows.push_back(std::move(row));
        if (scan.is_object() && scan.value("ok", false)) {
            outMethod = "engine:" + scan.value("called", std::string("unknown")) +
                        "@" + HexPtr(reinterpret_cast<const void*>(vm));
            detail["vms"] = std::move(vmRows);
            detail["winning_vm"] = HexPtr(reinterpret_cast<const void*>(vm));
            outDetail = detail.dump();
            return true;
        }
    }
    // Phase 2: UI/input path. The Lua globals above are absent when the
    // controller module never loaded (forced-entry state), but the engine
    // import tables are still reachable from a compiled chunk (GETIMPORT).
    // This mirrors exactly what switch_avatar_to('outside') does at
    // characterspace_controller.binlua L225 (space.stack_back('game')) and
    // L228 (characterspace_streamer.evaluate_space_visibility('outside')),
    // plus the INVENTORY edge update_while_streamed_in (L257-261) consumes.
    // Gated on in_character_space==true so a non-Mind-Place world is never
    // touched. No fact writes, no teleports, no avatar guesses.
    static constexpr const char* kCleanExitInputProbe = R"LUA(
local out = {stack_back_ok=false, eval_vis_ok=false, input_ok=false}
if type(nl_global_fact) ~= 'function' then
  out.skipped_not_gameplay = true
  out.ok = false
  return out
end
local okI, iv = pcall(nl_global_fact, 'character_space/in_character_space')
if not okI or iv ~= true then
  out.skipped_not_in_cs = true
  out.ok = false
  return out
end
local ok1, err1 = pcall(function() return space.stack_back('game') end)
out.stack_back_ok = ok1
if not ok1 then out.sb_err = tostring(err1) end
local ok2, err2 = pcall(function()
  return characterspace_streamer.evaluate_space_visibility('outside')
end)
out.eval_vis_ok = ok2
if not ok2 then out.ev_err = tostring(err2) end
local ok3, err3 = pcall(function()
  nl_input_simulate_focus(true)
  nl_input_pc_mode(true)
  nl_input_simulate_press('INVENTORY')
  nl_add_timed_event(0.25, function() nl_input_simulate_release('INVENTORY') end)
  return true
end)
out.input_ok = ok3
if not ok3 then out.in_err = tostring(err3) end
out.ok = (ok1 or ok2 or ok3)
return out
)LUA";

    nlohmann::json inRows = nlohmann::json::array();
    for (uintptr_t vm : vms) {
        nlohmann::json row;
        row["lua_state"] = HexPtr(reinterpret_cast<const void*>(vm));
        row["phase"] = "ui_input";
        std::string resJson, resErr;
        if (!EvalLuauOnVm(vm, kCleanExitInputProbe, resJson, resErr)) {
            row["eval_ok"] = false;
            row["eval_err"] = resErr;
            inRows.push_back(std::move(row));
            continue;
        }
        row["eval_ok"] = true;
        const nlohmann::json probe = nlohmann::json::parse(resJson, nullptr, false);
        row["probe"] = probe;
        inRows.push_back(std::move(row));
        if (probe.is_object() && probe.value("ok", false)) {
            std::string via = "input";
            if (probe.value("stack_back_ok", false)) {
                via = "stack.stack_back";
            } else if (probe.value("eval_vis_ok", false)) {
                via = "stack.evaluate_space_visibility";
            } else if (probe.value("input_ok", false)) {
                via = "input.INVENTORY";
            }
            outMethod = "engine:" + via +
                        "@" + HexPtr(reinterpret_cast<const void*>(vm));
            detail["vms"] = std::move(vmRows);
            detail["ui_input_vms"] = std::move(inRows);
            detail["winning_vm"] = HexPtr(reinterpret_cast<const void*>(vm));
            outDetail = detail.dump();
            return true;
        }
    }
    detail["vms"] = std::move(vmRows);
    detail["ui_input_vms"] = std::move(inRows);
    detail["obstacle"] = "no controller function invoked on any live VM";
    outDetail = detail.dump();
    return false;
}

bool NorthlightLua::ScanControllerSurface(std::string& outDetail) {
    outDetail.clear();
    if (!IsOnMainThread()) {
        outDetail = "ScanControllerSurface called off main thread";
        return false;
    }
    static constexpr const char* kScanSnippet = R"LUA(
local out = {nl_api={}, fuzzy_tables={}, known={}}
out.known.t_request = type(request_transition)
out.known.t_manual = type(manual_switch_to_real_world)
out.known.t_switch = type(switch_avatar_to)
out.known.t_cs = type(character_space)
out.known.t_mpc = type(mind_place_controller)
out.known.t_csc = type(characterspace_controller)
out.known.t_streamer = type(characterspace_streamer)
local okG, G = pcall(function() return _G end)
if okG and type(G) == 'table' then
  local n = 0
  local okA = pcall(function()
    for k, v in pairs(G) do
      if type(k) == 'string' and type(v) == 'function' then
        local lk = string.lower(k)
        if string.sub(lk, 1, 3) == 'nl_' or string.sub(lk, 1, 3) == 'bf_' then
          n = n + 1
          if n <= 400 then table.insert(out.nl_api, k) end
        end
      end
    end
  end)
  if not okA then out.nl_api_err = 'globals_iter_failed' end
  out.nl_api_count = n
  local pats = {'switch','transit','charact','mind','space','real','world','avatar','stack','control','stream','invent'}
  local m = 0
  pcall(function()
    for k, v in pairs(G) do
      if m >= 200 then break end
      if type(v) == 'table' then
        local okF, fields = pcall(function()
          local f = {}
          local fc = 0
          for fk, fv in pairs(v) do
            if type(fk) == 'string' and type(fv) == 'function' then
              local fl = string.lower(fk)
              for _, p in ipairs(pats) do
                if string.find(fl, p, 1, true) then table.insert(f, fk) break end
              end
            end
            fc = fc + 1
            if fc > 2000 then break end
          end
          return f
        end)
        if okF and fields ~= nil and #fields > 0 then
          m = m + 1
          table.insert(out.fuzzy_tables, {key=tostring(k), fns=fields})
        end
      end
    end
  end)
  out.fuzzy_table_count = m
else
  out.globals_err = 'no_G'
end
return out
)LUA";

    const std::vector<uintptr_t> vms = LiveVmStates();
    nlohmann::json detail;
    detail["vm_count"] = vms.size();
    nlohmann::json vmRows = nlohmann::json::array();
    bool anyOk = false;
    for (uintptr_t vm : vms) {
        nlohmann::json row;
        row["lua_state"] = HexPtr(reinterpret_cast<const void*>(vm));
        std::string resJson, resErr;
        if (!EvalLuauOnVm(vm, kScanSnippet, resJson, resErr)) {
            row["eval_ok"] = false;
            row["eval_err"] = resErr;
        } else {
            row["eval_ok"] = true;
            row["scan"] = nlohmann::json::parse(resJson, nullptr, false);
            anyOk = true;
        }
        vmRows.push_back(std::move(row));
    }
    detail["vms"] = std::move(vmRows);
    outDetail = detail.dump();
    return anyOk;
}

// Read-only look at the *real* global table of every live VM.
//
// NOTES.md records that Northlight freezes the global environment table and
// that `_G` is nil, which is why every Lua chunk we compile (a chunk whose
// _ENV is the globals table) sees `character_space = nil`: the module scripts
// may be writing into a different table. The globals table itself is still
// reachable through the Luau pseudo-index -10002 without running any script,
// so this reports exactly what is in it per VM: candidate names by type, plus
// a pattern-filtered sweep of the whole table.
bool NorthlightLua::ProbeGlobalNames(std::string& outDetail) {
    outDetail.clear();
    if (!IsOnMainThread()) {
        outDetail = "ProbeGlobalNames called off main thread";
        return false;
    }
    static const char* kNames[] = {
        "_G", "_ENV", "nl_global_fact", "nl_game_loading", "nl_player",
        "character_space", "characterspace_controller", "characterspace_streamer",
        "mind_place_controller", "mind_place_streamer", "module_switcher",
        "request_transition", "transition_to_realworld", "transition_to_characterspace",
        "manual_switch_to_real_world", "switch_avatar_to", "character_space_toggle",
        "toggle_space", "avatar_id", "player_avatar", "character_space_player",
        "require", "require_system", "systems", "init", "module_switcher_controller",
        "start_mind_place_tutorial", "on_force_tutorial",
    };
    static const char* kPatterns[] = {
        "space", "transit", "mind", "avatar", "switch", "streamer", "controller", "module",
    };

    auto luaGetTop = ExeFn<LuaGetTopFn>(exe_base_, aw2::offsets::kLuaGetTop);
    auto luaSetTop = ExeFn<LuaSetTopFn>(exe_base_, aw2::offsets::kLuaSetTop);
    auto luaType = ExeFn<LuaTypeFn>(exe_base_, aw2::offsets::kLuaType);
    auto luaGetField = ExeFn<LuaGetFieldFn>(exe_base_, aw2::offsets::kLuaGetField);
    auto luaPushValue = ExeFn<LuaPushValueFn>(exe_base_, aw2::offsets::kLuaPushValue);
    auto luaPushNil = ExeFn<LuaPushNilFn>(exe_base_, aw2::offsets::kLuaPushNil);
    auto luaNext = ExeFn<LuaNextFn>(exe_base_, aw2::offsets::kLuaNext);
    auto luaToLString = ExeFn<LuaToLStringFn>(exe_base_, aw2::offsets::kLuaToLString);
    auto luaCheckStack = ExeFn<LuaCheckStackFn>(exe_base_, aw2::offsets::kLuaCheckStack);

    const std::vector<uintptr_t> vms = LiveVmStates();
    nlohmann::json detail;
    detail["vm_count"] = vms.size();
    nlohmann::json rows = nlohmann::json::array();
    bool anyFound = false;
    for (uintptr_t vm : vms) {
        void* L = reinterpret_cast<void*>(vm);
        nlohmann::json row;
        row["lua_state"] = HexPtr(reinterpret_cast<const void*>(vm));
        const int savedTop = luaGetTop(L);
        row["top"] = savedTop;
        if (!luaCheckStack(L, 8)) {
            row["stack_ok"] = false;
            rows.push_back(std::move(row));
            continue;
        }
        nlohmann::json found = nlohmann::json::object();
        for (const char* name : kNames) {
            const int t = luaGetField(L, aw2::offsets::kLuaPseudoGlobalsIndex, name);
            if (t != kLuaTNil) {
                found[name] = t;
                anyFound = true;
            }
            luaSetTop(L, savedTop);
        }
        row["found"] = std::move(found);

        // Pattern sweep over the whole globals table (read only).
        nlohmann::json matches = nlohmann::json::array();
        int seen = 0;
        int matched = 0;
        bool truncated = false;
        luaPushValue(L, aw2::offsets::kLuaPseudoGlobalsIndex);
        const int tableIdx = luaGetTop(L);
        if (luaType(L, tableIdx) == kLuaTTable) {
            luaPushNil(L);
            while (luaNext(L, tableIdx) != 0) {
                ++seen;
                if (luaType(L, -2) == kLuaTString) {
                    size_t len = 0;
                    const char* ks = luaToLString(L, -2, &len);
                    if (ks && len > 0 && len < 96) {
                        std::string key(ks, len);
                        std::string lower = key;
                        for (char& c : lower) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
                        bool hit = false;
                        for (const char* p : kPatterns) {
                            if (lower.find(p) != std::string::npos) { hit = true; break; }
                        }
                        if (hit) {
                            ++matched;
                            if (matched <= 400) {
                                nlohmann::json m;
                                m["name"] = key;
                                m["type"] = luaType(L, -1);
                                matches.push_back(std::move(m));
                            } else {
                                truncated = true;
                            }
                        }
                    }
                }
                luaSetTop(L, -2);  // pop value, keep key
                if (seen >= 40000) { truncated = true; break; }
            }
        } else {
            row["globals_table_type"] = luaType(L, tableIdx);
        }
        luaSetTop(L, savedTop);
        row["globals_seen"] = seen;
        row["matches"] = std::move(matches);
        row["matched"] = matched;
        row["truncated"] = truncated;
        rows.push_back(std::move(row));
    }
    detail["vms"] = std::move(rows);
    outDetail = detail.dump();
    return anyFound;
}

bool NorthlightLua::RequestStartWorld(
    const std::string& world,
    const std::string& episode,
    const std::string& jumpPoint,
    bool debugFlow,
    std::string& outMethod,
    std::string& outErr
) {
    outMethod.clear();
    outErr.clear();

    const uint32_t tid = static_cast<uint32_t>(GetCurrentThreadId());
    const uint32_t mainTid = main_thread_id_.load(std::memory_order_relaxed);
    if (mainTid != 0 && tid != mainTid) {
        outErr = "RequestStartWorld called off main thread";
        return false;
    }
    if (exe_base_ == 0 || !offsets_verified_) {
        outErr = "Phase 3 offsets not verified";
        return false;
    }
    if (world.empty() || episode.empty()) {
        outErr = "world and episode must be non-empty";
        return false;
    }
    {
        SrwExclusiveLock guard(lock_);
        last_requested_episode_ = episode;
        last_requested_jp_ = jumpPoint;
    }

    if (ReadInGameControllerActive(exe_base_)) {
        outMethod = "nl_game_start_world";
        const std::string script =
            "nl_game_start_world(\"" + EscapeLuauStringLiteral(world) + "\", \"" +
            EscapeLuauStringLiteral(episode) + "\", \"" +
            EscapeLuauStringLiteral(jumpPoint) + "\"); return true";
        std::string resJson;
        return EvalLuau(script, resJson, outErr);
    }

    WorldHandles mw{};
    if (!ResolveWorldHandles(aw2::offsets::kGlobalMainWorldPtr, mw) || mw.ecs_world == 0) {
        outErr = "main ECS world not available";
        return false;
    }
    const uintptr_t menuCmd = ResolveMainMenuCmdPtr(exe_base_, mw.ecs_world);
    if (menuCmd == 0) {
        outErr = "MainMenuCommand singleton not available";
        return false;
    }

    auto assignFn = ExeFn<RStringAssignFn>(exe_base_, aw2::offsets::kRStringAssign);
    NativeStringSlice wSlice{world.data(), world.size()};
    NativeStringSlice eSlice{episode.data(), episode.size()};
    NativeStringSlice jSlice{jumpPoint.data(), jumpPoint.size()};

    assignFn(reinterpret_cast<void*>(menuCmd + 0x08), &wSlice, 0, world.size());
    assignFn(reinterpret_cast<void*>(menuCmd + 0x90), &eSlice, 0, episode.size());
    assignFn(reinterpret_cast<void*>(menuCmd + 0x118), &jSlice, 0, jumpPoint.size());

    *reinterpret_cast<uint8_t*>(menuCmd + 0x1A0) = debugFlow ? 1u : 0u;
    *reinterpret_cast<uint8_t*>(menuCmd + 0x1A1) = 0u;
    *reinterpret_cast<uint16_t*>(menuCmd + 0x1A2) = 1u;
    *reinterpret_cast<uint32_t*>(menuCmd + 0x00) = 1u;

    outMethod = "main_menu_cmd";
    return true;
}

std::string NorthlightLua::LastRequestedEpisode() const {
    SrwSharedLock guard(lock_);
    return last_requested_episode_;
}

std::string NorthlightLua::LastRequestedJumpPoint() const {
    SrwSharedLock guard(lock_);
    return last_requested_jp_;
}

std::string NorthlightLua::ProbeBindingsJson() {
    nlohmann::json out;
    const uintptr_t lAddr = ActiveLuaState();
    out["has_vm"] = lAddr != 0 && ValidateLuaStatePointer(lAddr);
    out["lua_state"] = HexPtr(reinterpret_cast<const void*>(lAddr));
    out["tid"] = static_cast<uint32_t>(GetCurrentThreadId());

    if (!out["has_vm"].get<bool>()) {
        out["error"] = "no active gameplay lua_State";
        return out.dump();
    }

    void* L = reinterpret_cast<void*>(lAddr);
    TryRefreshGlobalFactContainer(L);
    WorldHandles mw{};
    ResolveWorldHandles(aw2::offsets::kGlobalMainWorldPtr, mw);
    ScopedLuaWorldContext worldCtx(L, mw.ecs_world, mw.ctx_singleton8, mw.global_fact_container);
    LuaStackGuard stackGuard(exe_base_, L);
    auto luaGetField = ExeFn<LuaGetFieldFn>(exe_base_, aw2::offsets::kLuaGetField);
    auto luaType = ExeFn<LuaTypeFn>(exe_base_, aw2::offsets::kLuaType);
    auto luaTypeName = ExeFn<LuaTypeNameFn>(exe_base_, aw2::offsets::kLuaTypeName);
    auto luaPop1 = ExeFn<LuaSetTopFn>(exe_base_, aw2::offsets::kLuaSetTop);
    auto luaGetTop = ExeFn<LuaGetTopFn>(exe_base_, aw2::offsets::kLuaGetTop);

    static const char* const kProbeNames[] = {
        "nl_player",
        "nl_spawn",
        "nl_spawn_bundle",
        "nl_destroy",
        "nl_is_alive",
        "nl_world_position",
        "nl_world_rotation",
        "nl_move_world",
        "nl_anim_event",
        "nl_anim_param_float",
        "nl_anim_source_play",
        "nl_global_fact",
        "nl_init_global_fact",
        "nl_add_global_fact_listener",
        "nl_entity_fact",
        "nl_timeline_world_fact",
        "nl_game_world",
        "nl_game_episode",
        "nl_game_jump_to",
        "nl_game_load_episode",
        "nl_game_start_episode",
        "nl_game_save",
        "nl_input_simulate_press",
        "nl_input_simulate_release",
    };

    nlohmann::json probes = nlohmann::json::object();
    size_t fnCount = 0;
    for (const char* name : kProbeNames) {
        const int before = luaGetTop(L);
        const int t = luaGetField(L, aw2::offsets::kLuaPseudoGlobalsIndex, name);
        const int tCheck = luaType(L, -1);
        const char* tn = luaTypeName(L, tCheck);
        probes[name] = tn ? tn : "unknown";
        if (t == kLuaTFunction && tCheck == kLuaTFunction) {
            ++fnCount;
        }
        luaPop1(L, before);
    }

    out["probe_count"] = std::size(kProbeNames);
    out["function_count"] = fnCount;
    out["all_functions"] = (fnCount == std::size(kProbeNames));
    out["stack_top_before"] = stackGuard.saved_top;
    out["global_fact_container"] = HexPtr(reinterpret_cast<const void*>(global_fact_container_.load(std::memory_order_acquire)));
    out["bindings"] = std::move(probes);
    return out.dump();
}

std::string NorthlightLua::StatusJson() {
    nlohmann::json j;
    WorldHandles mw{};
    WorldHandles tw{};
    ResolveWorldHandles(aw2::offsets::kGlobalMainWorldPtr, mw);
    ResolveWorldHandles(aw2::offsets::kGlobalTimelineWorldPtr, tw);

    const uintptr_t activeL = ActiveLuaState();
    j["installed"] = installed_.load(std::memory_order_acquire);
    j["active"] = active_.load(std::memory_order_acquire);
    j["offsets_verified"] = offsets_verified_;
    j["hooks_active"] = ActiveHookCount();
    int streamingHooks = 0;
    if (avatar_id_hook_ && avatar_id_hook_.enabled()) ++streamingHooks;
    if (layer_preload_su_hook_ && layer_preload_su_hook_.enabled()) ++streamingHooks;
    if (layer_unload_su_hook_ && layer_unload_su_hook_.enabled()) ++streamingHooks;
    j["streaming_hooks_active"] = streamingHooks;
    j["avatar_unloads_redirected"] = avatar_unloads_redirected_.load(std::memory_order_relaxed);
    j["preload_su_redirected"] = preload_su_redirected_.load(std::memory_order_relaxed);
    j["preload_self_seen"] = preload_self_seen_.load(std::memory_order_relaxed);
    j["preload_other_seen"] = preload_other_seen_.load(std::memory_order_relaxed);
    j["load_self_seen"] = load_self_seen_.load(std::memory_order_relaxed);
    j["load_other_seen"] = load_other_seen_.load(std::memory_order_relaxed);
    j["unload_self_seen"] = unload_self_seen_.load(std::memory_order_relaxed);
    j["mp_unit_global_sets"] = mp_unit_global_sets_.load(std::memory_order_relaxed);
    j["last_mp_unit"] = HexPtr(reinterpret_cast<const void*>(last_mp_unit_.load(std::memory_order_acquire)));
    j["last_mp_unit_vm"] = HexPtr(reinterpret_cast<const void*>(last_mp_unit_vm_.load(std::memory_order_acquire)));
    j["last_mp_load_unit"] = HexPtr(reinterpret_cast<const void*>(last_mp_load_unit_.load(std::memory_order_acquire)));
    j["last_mp_unload_unit"] = HexPtr(reinterpret_cast<const void*>(last_mp_unload_unit_.load(std::memory_order_acquire)));
    j["in_flight"] = in_flight_.load(std::memory_order_relaxed);
    j["has_vm"] = activeL != 0;
    j["vm_count"] = LiveVmCount();
    j["lua_state"] = HexPtr(reinterpret_cast<const void*>(activeL));
    j["main_lua_state"] = HexPtr(reinterpret_cast<const void*>(mw.lua_state));
    j["timeline_lua_state"] = HexPtr(reinterpret_cast<const void*>(tw.lua_state));
    j["main_ecs_world"] = HexPtr(reinterpret_cast<const void*>(mw.ecs_world));
    j["vm_tid"] = ActiveVmTid();
    j["main_tid"] = main_thread_id_.load(std::memory_order_relaxed);
    j["tid"] = static_cast<uint32_t>(GetCurrentThreadId());
    j["global_fact_container"] = HexPtr(reinterpret_cast<const void*>(global_fact_container_.load(std::memory_order_acquire)));
    j["eval_count"] = eval_count_.load(std::memory_order_relaxed);
    j["fact_writes_total"] = fact_writes_total_.load(std::memory_order_relaxed);
    j["level_events_total"] = level_events_total_.load(std::memory_order_relaxed);
    j["seeded_fact_keys"] = seeded_fact_keys_;
    j["is_loading_level"] = is_loading_level_.load(std::memory_order_acquire);
    j["in_game_controller_active"] = ReadInGameControllerActive(exe_base_);
    int32_t menuCmdVal = -1;
    if (mw.ecs_world != 0) {
        const uintptr_t menuCmd = ResolveMainMenuCmdPtr(exe_base_, mw.ecs_world);
        if (menuCmd != 0) {
            SafeReadI32Seh(menuCmd, menuCmdVal);
        }
    }
    j["main_menu_cmd"] = menuCmdVal;

    nlohmann::json vmArr = nlohmann::json::array();
    nlohmann::json lvlArr = nlohmann::json::array();
    {
        SrwSharedLock guard(lock_);
        for (size_t i = 0; i < kMaxTrackedVms; ++i) {
            if (vms_[i].lua_state != 0) {
                const char* role = "other";
                if (mw.lua_state != 0 && vms_[i].lua_state == mw.lua_state) {
                    role = "main_world";
                } else if (tw.lua_state != 0 && vms_[i].lua_state == tw.lua_state) {
                    role = "timeline_world";
                }
                vmArr.push_back({
                    {"lua_state", HexPtr(reinterpret_cast<const void*>(vms_[i].lua_state))},
                    {"tid", vms_[i].thread_id},
                    {"seq", vms_[i].seq},
                    {"alive", vms_[i].alive != 0},
                    {"role", role},
                });
            }
        }
        const uint64_t lseq = level_write_seq_;
        const uint64_t lcount = (lseq < kLevelRingCap) ? lseq : kLevelRingCap;
        for (uint64_t off = lcount; off > 0; --off) {
            const auto& r = level_ring_[(lseq - off + 1) % kLevelRingCap];
            lvlArr.push_back({
                {"seq", r.seq},
                {"frame", r.frame},
                {"tid", r.tid},
                {"kind", r.kind == 1 ? "enter_loading" : "exit_loading"},
                {"state", r.state_val},
            });
        }
    }
    j["vms"] = std::move(vmArr);
    j["recent_level_events"] = std::move(lvlArr);
    return j.dump();
}

std::string NorthlightLua::RecentFactsJson(size_t limit) {
    if (limit == 0 || limit > kFactRingCap) limit = kFactRingCap;

    nlohmann::json out;
    out["fact_writes_total"] = fact_writes_total_.load(std::memory_order_relaxed);
    out["global_fact_container"] = HexPtr(reinterpret_cast<const void*>(global_fact_container_.load(std::memory_order_acquire)));

    nlohmann::json arr = nlohmann::json::array();
    {
        SrwSharedLock guard(lock_);
        const uint64_t head = fact_write_seq_;
        const uint64_t avail = (head < kFactRingCap) ? head : kFactRingCap;
        const uint64_t take = (avail < limit) ? avail : limit;
        for (uint64_t i = take; i > 0; --i) {
            const uint64_t seq = head - i + 1;
            const auto& rec = fact_ring_[seq % kFactRingCap];
            const char* kindName = "unknown";
            switch (rec.value_kind) {
                case 1: kindName = "bool"; break;
                case 2: kindName = "number"; break;
                case 3: kindName = "string"; break;
                case 4: kindName = "vector"; break;
                case 5: kindName = "entity"; break;
            }
            arr.push_back({
                {"seq", rec.seq},
                {"key", rec.key},
                {"hash", HexPtr(reinterpret_cast<const void*>(rec.key_hash))},
                {"type", kindName},
                {"value", rec.value},
                {"from_lua", rec.from_lua != 0},
                {"tid", rec.tid},
                {"frame", rec.frame},
            });
        }
    }
    out["count"] = arr.size();
    out["facts"] = std::move(arr);
    return out.dump();
}

std::string NorthlightLua::CompactStateSummaryJson() {
    WorldHandles mw{};
    ResolveWorldHandles(aw2::offsets::kGlobalMainWorldPtr, mw);
    const uintptr_t activeL = ActiveLuaState();
    nlohmann::json j = {
        {"has_vm", activeL != 0},
        {"vm_count", LiveVmCount()},
        {"lua_state", HexPtr(reinterpret_cast<const void*>(activeL))},
        {"main_lua_state", HexPtr(reinterpret_cast<const void*>(mw.lua_state))},
        {"vm_tid", ActiveVmTid()},
        {"eval_count", eval_count_.load(std::memory_order_relaxed)},
        {"fact_writes_total", fact_writes_total_.load(std::memory_order_relaxed)},
        {"level_events_total", level_events_total_.load(std::memory_order_relaxed)},
        {"hooks_active", ActiveHookCount()},
        {"offsets_verified", offsets_verified_},
    };
    return j.dump();
}

}  // namespace aw2::core
