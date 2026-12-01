#pragma once

#include <cstdint>

#ifdef __cplusplus
extern "C" {
#endif

#define AW2_LOADER_CTX_ABI_VERSION 1u

// Plain-C RPC bridge callback table exposed by aw2_coop_core.dll to permanent version.dll.
// Strings passed back via `out_buf` must be NUL-terminated UTF-8 JSON (or plain text for exec output).
typedef struct Aw2CoreBridgeCallbacks {
    uint32_t size;
    // Returns 1 on success, 0 on error (error text placed in err_buf).
    int (*exec)(const char* cmd, const char* ref, int* out_ok, char* out_buf, uint32_t out_cap, char* err_buf, uint32_t err_cap);
    int (*eval)(const char* expr, const char* ref, char* out_json_buf, uint32_t out_cap, char* err_buf, uint32_t err_cap);
    int (*state)(const char* sections_csv, char* out_json_buf, uint32_t out_cap, char* err_buf, uint32_t err_cap);
} Aw2CoreBridgeCallbacks;

// Passed via HrLoaderApi::user_context from version.dll -> aw2_coop_core.dll.
// Plain C types only across the DLL boundary!
typedef struct Aw2LoaderContext {
    uint32_t abi_version;
    uint32_t size;

    uintptr_t exe_base;
    uint32_t main_thread_id;
    uint32_t slot_index;
    uint64_t loader_frame_count;

    uint32_t build_verified;
    uint32_t cmdline_patched;
    uint32_t appdata_isolated;
    uint32_t mutex_isolated;
    uint64_t appdata_redirect_count;
    uint64_t mutex_redirect_count;

    uint32_t mut_wrong_thread_id;
    uint32_t mut_skip_state_save;

    char instance_dir[512];
    char redirected_appdata_local[512];

    void (*push_event)(const char* event_type, const char* json_data_or_null);
    void (*set_core_bridge)(const Aw2CoreBridgeCallbacks* callbacks);
    void (*log_msg)(const char* msg);
} Aw2LoaderContext;

#ifdef __cplusplus
}
#endif
