#include "core/coop_debug_overlay.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <vector>

namespace aw2::core {

namespace {

constexpr wchar_t kOverlayClassName[] = L"AW2CoopDebugOverlayWnd";
constexpr int kFullWidth = 368;
constexpr int kFullHeight = 294;
constexpr int kPillWidth = 368;
constexpr int kPillHeight = 34;

// Premultiply straight ARGB pixel into BGRA for UpdateLayeredWindow (AC_SRC_ALPHA)
inline uint32_t PackPremul(uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    const uint32_t pr = (static_cast<uint32_t>(r) * a + 127u) / 255u;
    const uint32_t pg = (static_cast<uint32_t>(g) * a + 127u) / 255u;
    const uint32_t pb = (static_cast<uint32_t>(b) * a + 127u) / 255u;
    return (static_cast<uint32_t>(a) << 24) | (pr << 16) | (pg << 8) | pb;
}

void FillRectAlpha(uint32_t* px, int bw, int bh, int x0, int y0, int x1, int y1,
                   uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    x0 = std::max(0, x0);
    y0 = std::max(0, y0);
    x1 = std::min(bw, x1);
    y1 = std::min(bh, y1);
    if (x0 >= x1 || y0 >= y1) return;
    const uint32_t c = PackPremul(r, g, b, a);
    for (int y = y0; y < y1; ++y) {
        uint32_t* row = px + y * bw;
        for (int x = x0; x < x1; ++x) {
            row[x] = c;
        }
    }
}

void DrawBorderAlpha(uint32_t* px, int bw, int bh, int x0, int y0, int x1, int y1,
                     uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    FillRectAlpha(px, bw, bh, x0, y0, x1, y0 + 1, r, g, b, a);
    FillRectAlpha(px, bw, bh, x0, y1 - 1, x1, y1, r, g, b, a);
    FillRectAlpha(px, bw, bh, x0, y0, x0 + 1, y1, r, g, b, a);
    FillRectAlpha(px, bw, bh, x1 - 1, y0, x1, y1, r, g, b, a);
}

void FillCircleAlpha(uint32_t* px, int bw, int bh, int cx, int cy, int rad,
                     uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    const uint32_t c = PackPremul(r, g, b, a);
    const int r2 = rad * rad;
    for (int y = cy - rad; y <= cy + rad; ++y) {
        if (y < 0 || y >= bh) continue;
        for (int x = cx - rad; x <= cx + rad; ++x) {
            if (x < 0 || x >= bw) continue;
            const int dx = x - cx;
            const int dy = y - cy;
            if (dx * dx + dy * dy <= r2) {
                px[y * bw + x] = c;
            }
        }
    }
}

// Draw crisp opaque text onto a premultiplied BGRA DIB without GDI clobbering alpha to 0.
// Technique: render GDI text on a temporary black scratch bitmap, measure luminance/channel,
// and alpha-blend crisp anti-aliased glyphs into the destination premultiplied BGRA buffer!
void DrawTextCrisp(uint32_t* dstPx, int bw, int bh, HFONT font,
                   int x, int y, int maxW, int maxH,
                   const std::wstring& text,
                   uint8_t tr, uint8_t tg, uint8_t tb,
                   UINT align = DT_LEFT) {
    if (text.empty() || maxW <= 0 || maxH <= 0) return;

    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = maxW;
    bmi.bmiHeader.biHeight = -maxH;  // top-down
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    void* tmpBits = nullptr;
    HDC memDC = ::CreateCompatibleDC(nullptr);
    HBITMAP tmpBmp = ::CreateDIBSection(memDC, &bmi, DIB_RGB_COLORS, &tmpBits, nullptr, 0);
    if (!tmpBmp || !tmpBits) {
        if (tmpBmp) ::DeleteObject(tmpBmp);
        ::DeleteDC(memDC);
        return;
    }

    std::memset(tmpBits, 0, static_cast<size_t>(maxW) * static_cast<size_t>(maxH) * 4u);
    HGDIOBJ oldBmp = ::SelectObject(memDC, tmpBmp);
    HGDIOBJ oldFont = ::SelectObject(memDC, font);
    ::SetBkMode(memDC, TRANSPARENT);
    ::SetTextColor(memDC, RGB(255, 255, 255));

    RECT rc{0, 0, maxW, maxH};
    ::DrawTextW(memDC, text.c_str(), static_cast<int>(text.size()), &rc,
                align | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
    ::GdiFlush();

    const auto* srcPx = reinterpret_cast<const uint32_t*>(tmpBits);
    for (int sy = 0; sy < maxH; ++sy) {
        const int dy = y + sy;
        if (dy < 0 || dy >= bh) continue;
        uint32_t* drow = dstPx + dy * bw;
        const uint32_t* srow = srcPx + sy * maxW;
        for (int sx = 0; sx < maxW; ++sx) {
            const int dx = x + sx;
            if (dx < 0 || dx >= bw) continue;
            const uint32_t sp = srow[sx];
            const uint32_t sb = sp & 0xFFu;
            const uint32_t sg = (sp >> 8) & 0xFFu;
            const uint32_t sr = (sp >> 16) & 0xFFu;
            const uint32_t cov = (sr * 77u + sg * 150u + sb * 29u) >> 8;  // glyph coverage 0..255
            if (cov == 0) continue;

            // Source-over blend of (tr, tg, tb, cov) onto premultiplied dst
            const uint32_t dp = drow[dx];
            const uint32_t da = (dp >> 24) & 0xFFu;
            const uint32_t dr = (dp >> 16) & 0xFFu;
            const uint32_t dg = (dp >> 8) & 0xFFu;
            const uint32_t db = dp & 0xFFu;

            const uint32_t inv = 255u - cov;
            const uint32_t outA = std::min<uint32_t>(255u, cov + ((da * inv + 127u) / 255u));
            const uint32_t outR = std::min<uint32_t>(255u, ((tr * cov + 127u) / 255u) + ((dr * inv + 127u) / 255u));
            const uint32_t outG = std::min<uint32_t>(255u, ((tg * cov + 127u) / 255u) + ((dg * inv + 127u) / 255u));
            const uint32_t outB = std::min<uint32_t>(255u, ((tb * cov + 127u) / 255u) + ((db * inv + 127u) / 255u));
            drow[dx] = (outA << 24) | (outR << 16) | (outG << 8) | outB;
        }
    }

    ::SelectObject(memDC, oldFont);
    ::SelectObject(memDC, oldBmp);
    ::DeleteObject(tmpBmp);
    ::DeleteDC(memDC);
}

std::wstring ToWide(const std::string& s) {
    if (s.empty()) return {};
    int need = ::MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), nullptr, 0);
    if (need <= 0) return {};
    std::wstring out(static_cast<size_t>(need), L'\0');
    ::MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), out.data(), need);
    return out;
}

std::string UpperAscii(std::string s) {
    for (char& c : s) {
        if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 'a' + 'A');
    }
    return s;
}

struct FindWinCtx {
    DWORD pid = 0;
    HWND best = nullptr;
};

}  // namespace

CoopDebugOverlay::~CoopDebugOverlay() {
    Stop();
}

void CoopDebugOverlay::Start() {
    if (thread_) return;
    stop_requested_.store(false, std::memory_order_release);
    thread_ = ::CreateThread(nullptr, 0, &CoopDebugOverlay::ThreadEntry, this, 0, &thread_id_);
}

void CoopDebugOverlay::Stop() {
    if (!thread_) return;
    stop_requested_.store(true, std::memory_order_release);
    if (thread_id_ != 0) {
        ::PostThreadMessageW(thread_id_, WM_QUIT, 0, 0);
    }
    ::WaitForSingleObject(thread_, 2500);
    ::CloseHandle(thread_);
    thread_ = nullptr;
    thread_id_ = 0;
    overlay_hwnd_.store(0, std::memory_order_release);
}

void CoopDebugOverlay::UpdateSnapshot(const CoopDebugOverlaySnapshot& snap) {
    std::lock_guard<std::mutex> lock(mu_);
    snap_ = snap;
    dirty_ = true;
}

uint64_t CoopDebugOverlay::OverlayHwndValue() const {
    return overlay_hwnd_.load(std::memory_order_acquire);
}

DWORD WINAPI CoopDebugOverlay::ThreadEntry(LPVOID param) {
    auto* self = reinterpret_cast<CoopDebugOverlay*>(param);
    if (self) self->ThreadMain();
    return 0;
}

LRESULT CALLBACK CoopDebugOverlay::WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (msg == WM_NCHITTEST) return HTTRANSPARENT;
    if (msg == WM_MOUSEACTIVATE) return MA_NOACTIVATE;
    return ::DefWindowProcW(hwnd, msg, wParam, lParam);
}

BOOL CALLBACK CoopDebugOverlay::EnumGameWindowProc(HWND hwnd, LPARAM lParam) {
    auto* ctx = reinterpret_cast<FindWinCtx*>(lParam);
    if (!ctx) return FALSE;
    DWORD pid = 0;
    ::GetWindowThreadProcessId(hwnd, &pid);
    if (pid != ctx->pid) return TRUE;
    if (!::IsWindowVisible(hwnd)) return TRUE;

    wchar_t cls[128]{};
    ::GetClassNameW(hwnd, cls, 128);
    if (std::wcscmp(cls, kOverlayClassName) == 0) return TRUE;

    RECT r{};
    if (!::GetWindowRect(hwnd, &r)) return TRUE;
    if ((r.right - r.left) < 320 || (r.bottom - r.top) < 200) return TRUE;

    if (std::wcscmp(cls, L"AppWindowClass") == 0) {
        ctx->best = hwnd;
        return FALSE;
    }
    if (!ctx->best) {
        ctx->best = hwnd;
    }
    return TRUE;
}

HWND CoopDebugOverlay::FindOwnGameWindow() {
    FindWinCtx ctx{};
    ctx.pid = ::GetCurrentProcessId();
    ::EnumWindows(&CoopDebugOverlay::EnumGameWindowProc, reinterpret_cast<LPARAM>(&ctx));
    return ctx.best;
}

void CoopDebugOverlay::ThreadMain() {
    HINSTANCE hInst = ::GetModuleHandleW(nullptr);
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = &CoopDebugOverlay::WndProc;
    wc.hInstance = hInst;
    wc.lpszClassName = kOverlayClassName;
    ::RegisterClassExW(&wc);

    HWND overlay = ::CreateWindowExW(
        WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW,
        kOverlayClassName,
        L"AW2CoopDebugOverlay",
        WS_POPUP,
        0, 0, kFullWidth, kFullHeight,
        nullptr, nullptr, hInst, nullptr);

    if (!overlay) {
        return;
    }
    overlay_hwnd_.store(reinterpret_cast<uint64_t>(overlay), std::memory_order_release);

    // Optional read-only mirror of the exact rendered premultiplied BGRA overlay framebuffer
    // so video capture tools can composite the real live overlay even when recording occluded windows.
    wchar_t shmName[96]{};
    std::swprintf(shmName, 96, L"Local\\AW2CoopOverlay_%lu", static_cast<unsigned long>(::GetCurrentProcessId()));
    constexpr DWORD kShmBytes = 16u + static_cast<DWORD>(kFullWidth * kFullHeight * 4);
    shm_handle_ = ::CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, kShmBytes, shmName);
    if (shm_handle_) {
        shm_view_ = reinterpret_cast<uint8_t*>(::MapViewOfFile(shm_handle_, FILE_MAP_ALL_ACCESS, 0, 0, kShmBytes));
        if (shm_view_) {
            std::memset(shm_view_, 0, 16);
        }
    }

    ::SetTimer(overlay, 1, 100, nullptr);  // 10 Hz crisp HUD refresh

    MSG msg{};
    while (!stop_requested_.load(std::memory_order_acquire)) {
        while (::PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) {
                stop_requested_.store(true, std::memory_order_release);
                break;
            }
            if (msg.message == WM_TIMER) {
                RenderAndPosition(overlay);
            }
            ::TranslateMessage(&msg);
            ::DispatchMessageW(&msg);
        }
        if (stop_requested_.load(std::memory_order_acquire)) break;
        ::MsgWaitForMultipleObjects(0, nullptr, FALSE, 40, QS_ALLINPUT);
    }

    ::KillTimer(overlay, 1);
    if (shm_view_) {
        std::memset(shm_view_, 0, 16);
        ::UnmapViewOfFile(shm_view_);
        shm_view_ = nullptr;
    }
    if (shm_handle_) {
        ::CloseHandle(shm_handle_);
        shm_handle_ = nullptr;
    }
    ::DestroyWindow(overlay);
    ::UnregisterClassW(kOverlayClassName, hInst);
    overlay_hwnd_.store(0, std::memory_order_release);
}

void CoopDebugOverlay::RenderAndPosition(HWND overlayHwnd) {
    CoopDebugOverlaySnapshot s;
    {
        std::lock_guard<std::mutex> lock(mu_);
        s = snap_;
        dirty_ = false;
    }

    HWND gameHwnd = FindOwnGameWindow();
    const bool shouldShow = (gameHwnd != nullptr) &&
                            !::IsIconic(gameHwnd) &&
                            s.session_active &&
                            (s.debug_menu_open || s.hud_enabled);

    if (!shouldShow) {
        if (::IsWindowVisible(overlayHwnd)) {
            ::ShowWindow(overlayHwnd, SW_HIDE);
        }
        if (shm_view_) {
            uint32_t hdr[4] = {0, 0, 0, ++shm_seq_};
            std::memcpy(shm_view_, hdr, 16);
        }
        return;
    }

    if (gameHwnd != last_owner_hwnd_) {
        ::SetWindowLongPtrW(overlayHwnd, GWLP_HWNDPARENT, reinterpret_cast<LONG_PTR>(gameHwnd));
        last_owner_hwnd_ = gameHwnd;
    }

    POINT clientTL{0, 0};
    ::ClientToScreen(gameHwnd, &clientTL);
    RECT clientRc{};
    ::GetClientRect(gameHwnd, &clientRc);
    const int cw = clientRc.right - clientRc.left;
    const int ch = clientRc.bottom - clientRc.top;
    if (cw < 320 || ch < 200) {
        if (::IsWindowVisible(overlayHwnd)) ::ShowWindow(overlayHwnd, SW_HIDE);
        return;
    }

    const bool full = s.debug_menu_open;
    const int bw = full ? kFullWidth : kPillWidth;
    const int bh = full ? kFullHeight : kPillHeight;
    const int dstX = clientTL.x + 14;
    const int dstY = clientTL.y + 14;

    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = bw;
    bmi.bmiHeader.biHeight = -bh;
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    void* bits = nullptr;
    HDC screenDC = ::GetDC(nullptr);
    HDC memDC = ::CreateCompatibleDC(screenDC);
    HBITMAP bmp = ::CreateDIBSection(memDC, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!bmp || !bits) {
        if (bmp) ::DeleteObject(bmp);
        ::DeleteDC(memDC);
        ::ReleaseDC(nullptr, screenDC);
        return;
    }
    HGDIOBJ oldBmp = ::SelectObject(memDC, bmp);
    auto* px = reinterpret_cast<uint32_t*>(bits);
    std::memset(px, 0, static_cast<size_t>(bw) * static_cast<size_t>(bh) * 4u);

    HFONT fTitle = ::CreateFontW(-14, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                                 OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY,
                                 DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
    HFONT fBig = ::CreateFontW(-22, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                               OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY,
                               FIXED_PITCH | FF_MODERN, L"Consolas");
    HFONT fMono = ::CreateFontW(-12, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                                OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY,
                                FIXED_PITCH | FF_MODERN, L"Consolas");
    HFONT fSmall = ::CreateFontW(-11, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                                 OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY,
                                 DEFAULT_PITCH | FF_SWISS, L"Segoe UI");

    // Color palette (Alan Wake 2 dark noir glass + warm flashlight amber + emerald/cyan telemetry)
    const uint8_t stR = s.connected ? 52 : 251;
    const uint8_t stG = s.connected ? 211 : 191;
    const uint8_t stB = s.connected ? 153 : 36;

    uint8_t rttR = 148, rttG = 163, rttB = 184;
    if (s.rtt_samples > 0 && s.rtt_last_ms >= 0.0) {
        if (s.rtt_last_ms < 45.0) { rttR = 52; rttG = 211; rttB = 153; }
        else if (s.rtt_last_ms < 100.0) { rttR = 251; rttG = 191; rttB = 36; }
        else { rttR = 248; rttG = 113; rttB = 113; }
    }

    const std::string tLabel = (s.transport == "steam") ? "STEAM SPACEWAR 480" : "DIRECT UDP";
    const std::string rLabel = UpperAscii(s.role.empty() ? "IDLE" : s.role);

    if (!full) {
        // Minimal Alan Wake 2 Noir top-left partner strip (F8 toggle)
        FillRectAlpha(px, bw, bh, 0, 0, bw, bh, 8, 8, 10, 218);
        FillRectAlpha(px, bw, bh, 0, 0, 2, bh, 214, 177, 106, 255);
        DrawBorderAlpha(px, bw, bh, 0, 0, bw, bh, 255, 255, 255, 28);
        FillCircleAlpha(px, bw, bh, 15, 17, 4, stR, stG, stB, 255);

        char pillBuf[160]{};
        if (!s.reject_reason.empty()) {
            std::snprintf(pillBuf, sizeof(pillBuf), "CO-OP  ·  %s", s.reject_reason.c_str());
            DrawTextCrisp(px, bw, bh, fMono, 27, 10, bw - 34, 18, ToWide(pillBuf), 220, 96, 96);
        } else if (!s.status_banner.empty()) {
            std::snprintf(pillBuf, sizeof(pillBuf), "CO-OP  ·  %s", s.status_banner.c_str());
            DrawTextCrisp(px, bw, bh, fMono, 27, 10, bw - 34, 18, ToWide(pillBuf), 214, 177, 106);
        } else if (s.connected && s.partner_in_mind_place) {
            std::snprintf(pillBuf, sizeof(pillBuf), "CO-OP  ·  PARTNER IN MIND PLACE");
            DrawTextCrisp(px, bw, bh, fMono, 27, 10, bw - 34, 18, ToWide(pillBuf), 214, 177, 106);
        } else if (s.connected && s.local_in_world && s.partner_dist_m >= 0.0f) {
            if (s.partner_dist_m >= 25.0f) {
                std::snprintf(pillBuf, sizeof(pillBuf), "CO-OP  ·  PARTNER %.0fm  ·  [F7] WARP", s.partner_dist_m);
            } else if (s.rtt_samples > 0 && s.rtt_last_ms >= 0.0) {
                std::snprintf(pillBuf, sizeof(pillBuf), "CO-OP  ·  PARTNER %.1fm  ·  %.0fms", s.partner_dist_m, s.rtt_last_ms);
            } else {
                std::snprintf(pillBuf, sizeof(pillBuf), "CO-OP  ·  PARTNER %.1fm", s.partner_dist_m);
            }
            DrawTextCrisp(px, bw, bh, fMono, 27, 10, bw - 34, 18, ToWide(pillBuf), 242, 239, 233);
        } else if (s.rtt_samples > 0 && s.rtt_last_ms >= 0.0) {
            std::snprintf(pillBuf, sizeof(pillBuf), "CO-OP  ·  %s  ·  %.0fms",
                          (s.transport == "steam") ? "STEAM" : "LAN", s.rtt_last_ms);
            DrawTextCrisp(px, bw, bh, fMono, 27, 10, bw - 34, 18, ToWide(pillBuf), 242, 239, 233);
        } else {
            std::snprintf(pillBuf, sizeof(pillBuf), "CO-OP  ·  %s",
                          s.connected ? "PARTNER CONNECTED" : "WAITING FOR PARTNER");
            DrawTextCrisp(px, bw, bh, fMono, 27, 10, bw - 34, 18, ToWide(pillBuf), 186, 184, 178);
        }
    } else {
        // Full Co-op Debug Menu (F9 mode)
        FillRectAlpha(px, bw, bh, 0, 0, bw, bh, 10, 13, 19, 224);
        // Top warm amber flashlight accent bar
        FillRectAlpha(px, bw, bh, 0, 0, bw, 3, 232, 168, 56, 255);
        DrawBorderAlpha(px, bw, bh, 0, 0, bw, bh, 255, 255, 255, 42);

        // Header row
        DrawTextCrisp(px, bw, bh, fTitle, 14, 10, 215, 20, L"ALAN WAKE 2 CO-OP DEBUG", 245, 247, 250);
        const bool rejected = !s.reject_reason.empty();
        const uint8_t badgeR = rejected ? 248 : stR;
        const uint8_t badgeG = rejected ? 113 : stG;
        const uint8_t badgeB = rejected ? 113 : stB;
        FillCircleAlpha(px, bw, bh, bw - 102, 19, 4, badgeR, badgeG, badgeB, 255);
        DrawTextCrisp(px, bw, bh, fSmall, bw - 93, 12, 86, 16,
                      rejected ? L"REJECTED" : (s.connected ? L"CONNECTED" : L"WAITING"),
                      badgeR, badgeG, badgeB);

        // Transport & endpoint line
        char transBuf[160]{};
        std::snprintf(transBuf, sizeof(transBuf), "%s  •  %s%s",
                      tLabel.c_str(), rLabel.c_str(),
                      s.password_protected ? "  •  PW LOCKED" : "");
        DrawTextCrisp(px, bw, bh, fSmall, 14, 30, bw - 28, 16, ToWide(transBuf), 232, 168, 56);

        char epBuf[160]{};
        if (rejected) {
            std::snprintf(epBuf, sizeof(epBuf), "Error: %s", s.reject_reason.c_str());
            DrawTextCrisp(px, bw, bh, fMono, 14, 48, bw - 28, 16, ToWide(epBuf), 248, 113, 113);
        } else {
            std::snprintf(epBuf, sizeof(epBuf), "Session: %s   (Peers: %u)",
                          s.endpoint_label.empty() ? "—" : s.endpoint_label.c_str(), s.peer_count);
            DrawTextCrisp(px, bw, bh, fMono, 14, 48, bw - 28, 16, ToWide(epBuf), 186, 198, 214);
        }

        // ---- Live Latency Card (Hero Section) ----
        const int lx0 = 12, ly0 = 70, lx1 = bw - 12, ly1 = 136;
        FillRectAlpha(px, bw, bh, lx0, ly0, lx1, ly1, 18, 24, 36, 236);
        DrawBorderAlpha(px, bw, bh, lx0, ly0, lx1, ly1, 255, 255, 255, 30);

        DrawTextCrisp(px, bw, bh, fSmall, lx0 + 10, ly0 + 6, 195, 14, L"DEVICE-TO-DEVICE LATENCY", 148, 163, 184);

        char rttMain[64]{};
        if (s.rtt_samples > 0 && s.rtt_last_ms >= 0.0) {
            std::snprintf(rttMain, sizeof(rttMain), "%.1f ms", s.rtt_last_ms);
        } else {
            std::snprintf(rttMain, sizeof(rttMain), "--.- ms");
        }
        DrawTextCrisp(px, bw, bh, fBig, lx0 + 10, ly0 + 21, 160, 26, ToWide(rttMain), rttR, rttG, rttB);

        char rttSub[96]{};
        if (s.rtt_samples > 0 && s.rtt_avg_ms >= 0.0) {
            std::snprintf(rttSub, sizeof(rttSub), "avg %.1f | min %.1f | max %.1f | jit %.1f",
                          s.rtt_avg_ms, s.rtt_min_ms, s.rtt_max_ms, s.rtt_jitter_ms);
        } else {
            std::snprintf(rttSub, sizeof(rttSub), "measuring round-trip ping...");
        }
        DrawTextCrisp(px, bw, bh, fMono, lx0 + 10, ly0 + 48, lx1 - lx0 - 16, 15, ToWide(rttSub), 160, 174, 192);

        // Live 28-bar RTT Sparkline on right side of latency card
        const int gx0 = lx1 - 124, gy0 = ly0 + 8, gw = 114, gh = 36;
        FillRectAlpha(px, bw, bh, gx0, gy0, gx0 + gw, gy0 + gh, 10, 14, 22, 240);
        DrawBorderAlpha(px, bw, bh, gx0, gy0, gx0 + gw, gy0 + gh, 255, 255, 255, 24);
        // Mid reference line
        FillRectAlpha(px, bw, bh, gx0 + 1, gy0 + gh / 2, gx0 + gw - 1, gy0 + gh / 2 + 1, 255, 255, 255, 18);

        if (s.rtt_history_count > 0) {
            const uint32_t cnt = std::min<uint32_t>(s.rtt_history_count, 28u);
            float scaleMax = 30.0f;
            for (uint32_t i = 0; i < cnt; ++i) {
                scaleMax = std::max(scaleMax, s.rtt_history[i] * 1.15f);
            }
            const int barW = 3;
            const int gap = 1;
            const int startSlot = 28 - static_cast<int>(cnt);
            for (uint32_t i = 0; i < cnt; ++i) {
                const float v = std::max(0.5f, s.rtt_history[i]);
                const int bhBar = std::clamp(static_cast<int>((v / scaleMax) * (gh - 4)), 2, gh - 4);
                const int bx = gx0 + 2 + (startSlot + static_cast<int>(i)) * (barW + gap);
                uint8_t br = 52, bg = 211, bb = 153;
                if (v >= 100.0f) { br = 248; bg = 113; bb = 113; }
                else if (v >= 45.0f) { br = 251; bg = 191; bb = 36; }
                FillRectAlpha(px, bw, bh, bx, gy0 + gh - 2 - bhBar, bx + barW, gy0 + gh - 2, br, bg, bb, 235);
            }
        }

        // ---- Sync & World Telemetry Rows ----
        int ry = 146;
        const int rowStep = 20;

        char row1[160]{};
        std::snprintf(row1, sizeof(row1), "Episode : %-14s  Avatar: %s",
                      s.episode.empty() ? "(menu)" : s.episode.c_str(),
                      s.local_avatar.empty() ? "—" : s.local_avatar.c_str());
        DrawTextCrisp(px, bw, bh, fMono, 14, ry, bw - 28, 16, ToWide(row1), 220, 228, 238);
        ry += rowStep;

        char row2[160]{};
        if (s.partner_in_mind_place) {
            std::snprintf(row2, sizeof(row2), "Partner : IN MIND PLACE (isolated)");
            DrawTextCrisp(px, bw, bh, fMono, 14, ry, bw - 28, 16, ToWide(row2), 192, 132, 252);
        } else if (s.partner_dist_m >= 0.0f) {
            std::snprintf(row2, sizeof(row2), "Partner : %-18s (%.2f m)",
                          s.partner_label.empty() ? "bound" : s.partner_label.c_str(),
                          s.partner_dist_m);
            DrawTextCrisp(px, bw, bh, fMono, 14, ry, bw - 28, 16, ToWide(row2), 125, 211, 252);
        } else {
            std::snprintf(row2, sizeof(row2), "Partner : waiting for spawn...");
            DrawTextCrisp(px, bw, bh, fMono, 14, ry, bw - 28, 16, ToWide(row2), 148, 163, 184);
        }
        ry += rowStep;

        char row3[160]{};
        std::snprintf(row3, sizeof(row3), "Motion  : %llu smooth  |  %llu snaps",
                      static_cast<unsigned long long>(s.smooth_moves),
                      static_cast<unsigned long long>(s.teleport_snaps));
        DrawTextCrisp(px, bw, bh, fMono, 14, ry, bw - 28, 16, ToWide(row3), 220, 228, 238);
        ry += rowStep;

        char row4[160]{};
        std::snprintf(row4, sizeof(row4), "Packets : TX %-6llu  RX %-6llu  Drop: %llu",
                      static_cast<unsigned long long>(s.packets_sent),
                      static_cast<unsigned long long>(s.packets_received),
                      static_cast<unsigned long long>(s.peer_timeouts));
        DrawTextCrisp(px, bw, bh, fMono, 14, ry, bw - 28, 16, ToWide(row4), 220, 228, 238);
        ry += rowStep;

        char row5[160]{};
        std::snprintf(row5, sizeof(row5), "Story   : %llu keys  |  Synced: %llu facts",
                      static_cast<unsigned long long>(s.seeded_fact_keys),
                      static_cast<unsigned long long>(s.synced_facts));
        DrawTextCrisp(px, bw, bh, fMono, 14, ry, bw - 28, 16, ToWide(row5), 220, 228, 238);
        ry += rowStep;

        char row6[160]{};
        std::snprintf(row6, sizeof(row6), "Combat  : %u/%u enemies  |  Hits: %llu",
                      s.enemies_matched, s.enemies_active,
                      static_cast<unsigned long long>(s.enemy_hits_synced));
        DrawTextCrisp(px, bw, bh, fMono, 14, ry, bw - 28, 16, ToWide(row6), 220, 228, 238);

        // Divider + Hotkey footer
        FillRectAlpha(px, bw, bh, 12, bh - 26, bw - 12, bh - 25, 255, 255, 255, 28);
        DrawTextCrisp(px, bw, bh, fSmall, 14, bh - 21, bw - 28, 16,
                      L"[F6] Sync  [F7] Warp  [F8] HUD  [F9] Debug  [F10] Rejoin", 160, 174, 192);
    }

    if (shm_view_) {
        const size_t nBytes = static_cast<size_t>(bw) * static_cast<size_t>(bh) * 4u;
        std::memcpy(shm_view_ + 16, px, nBytes);
        uint32_t hdr[4] = {1u, static_cast<uint32_t>(bw), static_cast<uint32_t>(bh), ++shm_seq_};
        std::memcpy(shm_view_, hdr, 16);
    }

    POINT ptSrc{0, 0};
    POINT ptDst{dstX, dstY};
    SIZE sz{bw, bh};
    BLENDFUNCTION bf{};
    bf.BlendOp = AC_SRC_OVER;
    bf.BlendFlags = 0;
    bf.SourceConstantAlpha = 255;
    bf.AlphaFormat = AC_SRC_ALPHA;

    ::UpdateLayeredWindow(overlayHwnd, screenDC, &ptDst, &sz, memDC, &ptSrc, 0, &bf, ULW_ALPHA);
    ::SetWindowPos(overlayHwnd, HWND_TOP, dstX, dstY, bw, bh,
                   SWP_NOACTIVATE | SWP_SHOWWINDOW);

    ::DeleteObject(fTitle);
    ::DeleteObject(fBig);
    ::DeleteObject(fMono);
    ::DeleteObject(fSmall);
    ::SelectObject(memDC, oldBmp);
    ::DeleteObject(bmp);
    ::DeleteDC(memDC);
    ::ReleaseDC(nullptr, screenDC);
}

}  // namespace aw2::core
