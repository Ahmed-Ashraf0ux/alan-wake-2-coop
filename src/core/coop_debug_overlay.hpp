#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

namespace aw2::core {

struct CoopDebugOverlaySnapshot {
    bool session_active = false;
    bool hud_enabled = true;
    bool debug_menu_open = false;
    bool connected = false;
    bool password_protected = false;
    bool partner_in_mind_place = false;
    bool local_in_world = false;

    std::string transport;      // "steam" or "udp"
    std::string role;           // "host" or "client"
    std::string endpoint_label; // e.g. "Lobby 10977524..." or "127.0.0.1:27015"
    std::string reject_reason;  // non-empty if Host rejected (e.g. wrong password)
    std::string episode;
    std::string local_avatar;
    std::string partner_label;
    std::string status_banner;

    uint32_t peer_count = 0;
    float partner_dist_m = -1.0f;

    double rtt_last_ms = -1.0;
    double rtt_avg_ms = -1.0;
    double rtt_min_ms = -1.0;
    double rtt_max_ms = -1.0;
    double rtt_jitter_ms = 0.0;
    uint64_t rtt_samples = 0;
    uint32_t rtt_history_count = 0;
    std::array<float, 32> rtt_history{};

    uint64_t packets_sent = 0;
    uint64_t packets_received = 0;
    uint64_t peer_timeouts = 0;
    uint64_t smooth_moves = 0;
    uint64_t teleport_snaps = 0;
    uint64_t seeded_fact_keys = 0;
    uint64_t synced_facts = 0;
    uint32_t enemies_active = 0;
    uint32_t enemies_matched = 0;
    uint64_t enemy_hits_synced = 0;
};

// Lightweight, zero-DX12-hook, zero-static-TLS Win32 layered overlay window that tracks
// AlanWake2.exe's main window and renders either a compact latency pill (F8) or the full
// real-time Co-op Debug Menu with RTT sparkline graph (F9).
class CoopDebugOverlay {
public:
    CoopDebugOverlay() = default;
    ~CoopDebugOverlay();

    CoopDebugOverlay(const CoopDebugOverlay&) = delete;
    CoopDebugOverlay& operator=(const CoopDebugOverlay&) = delete;

    void Start();
    void Stop();
    void UpdateSnapshot(const CoopDebugOverlaySnapshot& snap);
    uint64_t OverlayHwndValue() const;

private:
    static DWORD WINAPI ThreadEntry(LPVOID param);
    static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    static BOOL CALLBACK EnumGameWindowProc(HWND hwnd, LPARAM lParam);

    void ThreadMain();
    void RenderAndPosition(HWND overlayHwnd);
    HWND FindOwnGameWindow();

    mutable std::mutex mu_;
    CoopDebugOverlaySnapshot snap_{};
    bool dirty_ = true;

    HANDLE thread_ = nullptr;
    DWORD thread_id_ = 0;
    HANDLE shm_handle_ = nullptr;
    uint8_t* shm_view_ = nullptr;
    uint32_t shm_seq_ = 0;
    HWND last_owner_hwnd_ = nullptr;
    std::atomic<bool> stop_requested_{false};
    std::atomic<uint64_t> overlay_hwnd_{0};
};

}  // namespace aw2::core
