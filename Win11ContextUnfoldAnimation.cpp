// ==WindhawkMod==
// @id              win11-context-menu-macos-unfold
// @name            Win11 Context Menu macOS Unfold Animation
// @name:fr         Animation de Dépliage style macOS du Menu Contextuel Win11
// @description     Smooth directional macOS-like unfolding animation for Windows 11 context menus with low-CPU caching
// @description:fr  Animation de dépliage directionnelle fluide style macOS pour les menus contextuels Windows 11 avec mise en cache à faible coût CPU
// @version         1.2.1
// @author          ferjaoui
// @github          https://github.com/ademferjaoui
// @include         explorer.exe
// @architecture    x86-64
// @compilerOptions -ldwmapi -lgdi32 -luser32
// @license         MIT
// ==/WindhawkMod==

// ==WindhawkModReadme==
/*
Directional macOS-like unfolding animation for Windows 11 context menus (Command Bar + Main Flyout fused).
- Détecte la position du menu par rapport au curseur (haut, bas, gauche, droite) et le déplie depuis ce bord.
- Maintient une cadence fluide sans surcharge CPU grâce à DwmFlush, au cache de la surface/ombre précalculée et à un rendu rapide.
*/
// ==/WindhawkModReadme==

// ==WindhawkModSettings==
/*
- waveDuration: 280
  $name: Animation duration (ms)
- waveIntensity: 100
  $name: Unfold travel / depth intensity (%)
- rippleRings: 2
  $name: Spring settle / edge sheen strength (1-4)
- maxFps: 144
  $name: Target frame cap (60-240, 0 = vsync only)
- classes: "Microsoft.UI.Content.PopupWindowSiteBridge"
  $name: Target popup window classes (semicolon-separated)
- minPopupWidth: 60
  $name: Minimum popup width (DIPs)
- minPopupHeight: 40
  $name: Minimum popup height (DIPs)
*/
// ==/WindhawkModSettings==

#include <windhawk_utils.h>

#include <windows.h>
#include <dwmapi.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#ifndef PW_RENDERFULLCONTENT
#define PW_RENDERFULLCONTENT 0x00000002
#endif

// ---------------------------------------------------------------------------
// Utility & Settings
// ---------------------------------------------------------------------------

static UINT SafeGetDpiForWindow(HWND hwnd) {
    using GetDpiForWindow_t = UINT(WINAPI*)(HWND);
    static auto pfn = (GetDpiForWindow_t)GetProcAddress(GetModuleHandleW(L"user32.dll"), "GetDpiForWindow");
    if (pfn && hwnd && IsWindow(hwnd)) {
        UINT d = pfn(hwnd);
        if (d) return d;
    }
    return 96;
}

struct Settings {
    int durationMs = 280;
    float intensity = 1.0f;
    int rings = 2;
    int maxFps = 144;
    std::vector<std::wstring> classes;
    int minWidth = 60;
    int minHeight = 40;
};

enum class UnfoldDir {
    FromTop,
    FromBottom,
    FromLeft,
    FromRight
};

static std::mutex g_settingsMutex;
static Settings g_settings;

static LONGLONG g_qpcFreq = 1;

static LONGLONG Now() {
    LARGE_INTEGER n;
    QueryPerformanceCounter(&n);
    return n.QuadPart;
}

static double ElapsedMs(LONGLONG start, LONGLONG end) {
    return (double)(end - start) * 1000.0 / (double)g_qpcFreq;
}

static void LoadSettings() {
    Settings s;

    int dur = Wh_GetIntSetting(L"waveDuration");
    s.durationMs = (dur > 0) ? std::clamp(dur, 120, 1200) : 280;

    int inten = Wh_GetIntSetting(L"waveIntensity");
    s.intensity = (inten > 0) ? (std::clamp(inten, 25, 200) / 100.0f) : 1.0f;

    int rings = Wh_GetIntSetting(L"rippleRings");
    s.rings = (rings > 0) ? std::clamp(rings, 1, 4) : 2;

    int fps = Wh_GetIntSetting(L"maxFps");
    s.maxFps = (fps == 0) ? 0 : std::clamp(fps, 60, 240);

    std::wstring all = WindhawkUtils::StringSetting::make(L"classes").get();

    size_t pos = 0;
    while (pos <= all.size()) {
        size_t end = all.find(L';', pos);
        if (end == std::wstring::npos) end = all.size();
        std::wstring item = all.substr(pos, end - pos);
        size_t a = item.find_first_not_of(L" \t");
        size_t b = item.find_last_not_of(L" \t");
        if (a != std::wstring::npos) s.classes.push_back(item.substr(a, b - a + 1));
        pos = end + 1;
    }

    s.classes.erase(
        std::remove_if(s.classes.begin(), s.classes.end(),
                       [](const std::wstring& c) {
                           return _wcsicmp(c.c_str(), L"Xaml_WindowedPopupClass") == 0 ||
                                  _wcsicmp(c.c_str(), L"TopLevelWindowForOverflowXamlIsland") == 0 ||
                                  _wcsicmp(c.c_str(), L"XamlExplorerHostIslandWindow") == 0;
                       }),
        s.classes.end());
    if (s.classes.empty()) {
        s.classes.push_back(L"Microsoft.UI.Content.PopupWindowSiteBridge");
    }

    int mw = Wh_GetIntSetting(L"minPopupWidth");
    int mh = Wh_GetIntSetting(L"minPopupHeight");
    s.minWidth = std::max(50, mw > 0 ? mw : 60);
    s.minHeight = std::max(35, mh > 0 ? mh : 40);

    std::lock_guard<std::mutex> lock(g_settingsMutex);
    g_settings = std::move(s);
}

// ---------------------------------------------------------------------------
// Window Tracking & Capture State
// ---------------------------------------------------------------------------

struct Anim {
    HWND hwnd = nullptr;
    uint64_t epoch = 0;
    bool armed = false;
    bool addedLayered = false;
    bool hasAppRgn = false;
    std::vector<BYTE> appRgnData;
    POINT cursorPos{};
    RECT lastRect{};
    LONGLONG createdQpc = 0;
    LONGLONG firstSizedQpc = 0;
    LONGLONG lastResizeQpc = 0;
    Settings settings;
};

struct CapturedCard {
    RECT cardScreenRect{};
    int width = 0;
    int height = 0;
    std::vector<uint32_t> pixels; // Premultiplied BGRA (0xAARRGGBB)
    bool valid = false;
    bool hasIcons = false;
    bool hasBackground = false;
};

struct WaveSession {
    bool active = false;
    bool captured = false;
    LONGLONG startQpc = 0;
    LONGLONG lastFrameQpc = 0;
    POINT cursorPos{};
    RECT unionScreenRect{};
    UnfoldDir dir = UnfoldDir::FromTop;
    int width = 0;
    int height = 0;
    UINT dpi = 96;
    Settings settings;
    std::vector<uint32_t> fusedPixels; // Premultiplied BGRA (width * height)
    int captureRetries = 0;
};

static std::mutex g_animMutex;
static std::unordered_map<HWND, Anim> g_anims;
static std::atomic<uint64_t> g_nextEpoch{1};
static std::atomic<int> g_activeAnimCount{0};
static std::unordered_map<HWND, ULONGLONG> g_recent;
static std::atomic<bool> g_resetSession{false};
static std::atomic<bool> g_hooksInstalled{false};
static HANDLE g_wakeEvent = nullptr;
static std::atomic<bool> g_stop{false};
[[clang::no_destroy]] static std::optional<std::thread> g_animThread;

static thread_local bool g_ownCall = false;

using SetWindowRgn_t = int(WINAPI*)(HWND, HRGN, BOOL);
static SetWindowRgn_t SetWindowRgn_Original;

static int MySetWindowRgn(HWND hwnd, HRGN rgn, BOOL redraw) {
    if (!hwnd || !IsWindow(hwnd)) {
        if (rgn) DeleteObject(rgn);
        return 0;
    }
    g_ownCall = true;
    int r = SetWindowRgn_Original ? SetWindowRgn_Original(hwnd, rgn, redraw)
                                  : SetWindowRgn(hwnd, rgn, redraw);
    g_ownCall = false;
    if (!r && rgn) DeleteObject(rgn);
    return r;
}

static bool IsCurrentAnimEpochLocked(HWND hwnd, uint64_t epoch) {
    auto it = g_anims.find(hwnd);
    return it != g_anims.end() && it->second.epoch == epoch;
}

static bool MatchTargetClassAndGetSettings(HWND hwnd, WCHAR* clsOut, int clsLen, Settings& sOut) {
    clsOut[0] = 0;
    if (!hwnd || !IsWindow(hwnd) || !GetClassNameW(hwnd, clsOut, clsLen)) return false;

    if (_wcsicmp(clsOut, L"Xaml_WindowedPopupClass") == 0 ||
        _wcsicmp(clsOut, L"TopLevelWindowForOverflowXamlIsland") == 0 ||
        _wcsicmp(clsOut, L"XamlExplorerHostIslandWindow") == 0 ||
        _wcsicmp(clsOut, L"WindhawkFluentWaveOverlay") == 0) {
        return false;
    }

    std::lock_guard<std::mutex> lock(g_settingsMutex);
    for (const auto& c : g_settings.classes) {
        if (_wcsicmp(c.c_str(), clsOut) == 0) {
            sOut = g_settings;
            return true;
        }
    }
    return false;
}

static void HideWindowForWave(Anim& a) {
    if (!a.hwnd || !IsWindow(a.hwnd)) return;
    MySetWindowRgn(a.hwnd, nullptr, FALSE);
    LONG_PTR ex = GetWindowLongPtrW(a.hwnd, GWL_EXSTYLE);
    if (!(ex & WS_EX_LAYERED)) {
        SetWindowLongPtrW(a.hwnd, GWL_EXSTYLE, ex | WS_EX_LAYERED);
        a.addedLayered = true;
    }
    if (IsWindow(a.hwnd)) {
        SetLayeredWindowAttributes(a.hwnd, 0, 1, LWA_ALPHA);
    }
}

static void RestoreRealWindow(const Anim& a, const wchar_t* why) {
    Wh_Log(L"hwnd=%p restore (%s)", a.hwnd, why);
    if (!a.hwnd || !IsWindow(a.hwnd)) return;

    {
        std::lock_guard<std::mutex> lock(g_animMutex);
        if (!IsCurrentAnimEpochLocked(a.hwnd, a.epoch) && g_anims.contains(a.hwnd)) {
            return;
        }
    }

    HRGN restore = nullptr;
    if (a.hasAppRgn && !a.appRgnData.empty()) {
        restore = ExtCreateRegion(nullptr, (DWORD)a.appRgnData.size(),
                                  (const RGNDATA*)a.appRgnData.data());
    }
    MySetWindowRgn(a.hwnd, restore, TRUE);

    if (IsWindow(a.hwnd)) {
        SetLayeredWindowAttributes(a.hwnd, 0, 255, LWA_ALPHA);
    }

    if (a.addedLayered && IsWindow(a.hwnd) && !IsWindowVisible(a.hwnd)) {
        LONG_PTR ex = GetWindowLongPtrW(a.hwnd, GWL_EXSTYLE);
        SetWindowLongPtrW(a.hwnd, GWL_EXSTYLE, ex & ~WS_EX_LAYERED);
    }
}

static CapturedCard CapturePopupCard(HWND hwnd, int minWidthDip, int minHeightDip) {
    CapturedCard out;
    if (!hwnd || !IsWindow(hwnd) || !IsWindowVisible(hwnd)) return out;

    RECT rc{};
    if (!GetWindowRect(hwnd, &rc)) return out;
    int w = rc.right - rc.left;
    int h = rc.bottom - rc.top;
    UINT dpi = SafeGetDpiForWindow(hwnd);
    if (w < MulDiv(minWidthDip, dpi, 96) || h < MulDiv(minHeightDip, dpi, 96) || w > 2048 || h > 2048) {
        return out;
    }

    HDC hdcScreen = GetDC(nullptr);
    if (!hdcScreen) return out;
    HDC hdcMem = CreateCompatibleDC(hdcScreen);
    if (!hdcMem) {
        ReleaseDC(nullptr, hdcScreen);
        return out;
    }

    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = w;
    bmi.bmiHeader.biHeight = -h;
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    uint32_t* rawBits = nullptr;
    HBITMAP hbm = CreateDIBSection(hdcMem, &bmi, DIB_RGB_COLORS, (void**)&rawBits, nullptr, 0);
    if (!hbm || !rawBits) {
        if (hbm) DeleteObject(hbm);
        DeleteDC(hdcMem);
        ReleaseDC(nullptr, hdcScreen);
        return out;
    }

    HGDIOBJ oldBm = SelectObject(hdcMem, hbm);
    memset(rawBits, 0, (size_t)w * h * 4);

    BOOL ok = IsWindow(hwnd) ? PrintWindow(hwnd, hdcMem, PW_RENDERFULLCONTENT) : FALSE;
    if (!ok && IsWindow(hwnd)) ok = PrintWindow(hwnd, hdcMem, 0);

    int minX = w, minY = h, maxX = -1, maxY = -1;
    uint8_t globalMaxRgb = 0;

    if (ok) {
        for (int y = 0; y < h; y++) {
            const uint32_t* row = rawBits + (size_t)y * w;
            for (int x = 0; x < w; x++) {
                uint32_t px = row[x];
                uint8_t b = (uint8_t)(px & 0xFF);
                uint8_t g = (uint8_t)((px >> 8) & 0xFF);
                uint8_t r = (uint8_t)((px >> 16) & 0xFF);
                uint8_t m = std::max({r, g, b});
                if (m > globalMaxRgb) globalMaxRgb = m;
                if (m > 8) {
                    if (x < minX) minX = x;
                    if (x > maxX) maxX = x;
                    if (y < minY) minY = y;
                    if (y > maxY) maxY = y;
                }
            }
        }
    }

    int cw = maxX - minX + 1;
    int ch = maxY - minY + 1;
    if (!ok || globalMaxRgb <= 12 || cw < 36 || ch < 24) {
        SelectObject(hdcMem, oldBm);
        DeleteObject(hbm);
        DeleteDC(hdcMem);
        ReleaseDC(nullptr, hdcScreen);
        return out;
    }

    out.cardScreenRect.left = rc.left + minX;
    out.cardScreenRect.top = rc.top + minY;
    out.cardScreenRect.right = rc.left + maxX + 1;
    out.cardScreenRect.bottom = rc.top + maxY + 1;
    out.width = cw;
    out.height = ch;
    out.pixels.resize((size_t)cw * ch);

    for (int y = 0; y < ch; y++) {
        const uint32_t* srcRow = rawBits + (size_t)(minY + y) * w + minX;
        uint32_t* dstRow = out.pixels.data() + (size_t)y * cw;
        for (int x = 0; x < cw; x++) {
            uint32_t px = srcRow[x];
            uint8_t b = px & 0xFF;
            uint8_t g = (px >> 8) & 0xFF;
            uint8_t r = (px >> 16) & 0xFF;
            uint8_t m = std::max({r, g, b});

            if (m > 8) {
                dstRow[x] = 0xFF000000u | (r << 16) | (g << 8) | b;
            } else if (m > 1) {
                float alpha = (float)m / 8.0f;
                uint32_t a = (uint32_t)(alpha * 255.0f);
                dstRow[x] = (a << 24) | ((uint8_t)(r * alpha) << 16) |
                            ((uint8_t)(g * alpha) << 8) | (uint8_t)(b * alpha);
            } else {
                dstRow[x] = 0;
            }
        }
    }

    int opaqueOrBgPixels = 0;
    int totalPixels = cw * ch;
    for (uint32_t px : out.pixels) {
        uint8_t a = (uint8_t)(px >> 24);
        uint8_t r = (uint8_t)((px >> 16) & 0xFF);
        uint8_t g = (uint8_t)((px >> 8) & 0xFF);
        uint8_t b = (uint8_t)(px & 0xFF);
        if (a >= 250 && ((int)r + (int)g + (int)b) > 24) opaqueOrBgPixels++;
    }
    out.hasBackground = (totalPixels > 0) && (opaqueOrBgPixels * 4 >= totalPixels);

    bool isCommandBar = (ch <= MulDiv(75, dpi, 96));
    if (isCommandBar) {
        int iconPixels = 0;
        int topH = ch * 55 / 100;
        for (int y = 0; y < topH; y++) {
            const uint32_t* row = out.pixels.data() + (size_t)y * cw;
            for (int x = 0; x < cw; x++) {
                uint32_t px = row[x];
                if (std::max({(px >> 16) & 0xFF, (px >> 8) & 0xFF, px & 0xFF}) > 110) iconPixels++;
            }
        }
        out.hasIcons = (iconPixels >= 100);
    } else {
        int iconPixels = 0;
        int iconColW = std::min(cw, MulDiv(38, dpi, 96));
        for (int y = 0; y < ch; y++) {
            const uint32_t* row = out.pixels.data() + (size_t)y * cw;
            for (int x = 0; x < iconColW; x++) {
                uint32_t px = row[x];
                if (std::max({(px >> 16) & 0xFF, (px >> 8) & 0xFF, px & 0xFF}) > 110) iconPixels++;
            }
        }
        out.hasIcons = (iconPixels >= 60);
    }

    SelectObject(hdcMem, oldBm);
    DeleteObject(hbm);
    DeleteDC(hdcMem);
    ReleaseDC(nullptr, hdcScreen);

    out.valid = true;
    return out;
}

// ---------------------------------------------------------------------------
// Directional macOS-like Unfolding Renderer & Overlay Window
// ---------------------------------------------------------------------------

static std::atomic<HWND> g_hwndOverlay{nullptr};
static HDC g_hdcOverlay = nullptr;
static HBITMAP g_hbmOverlay = nullptr;
static HGDIOBJ g_oldOverlayBm = nullptr;
static uint32_t* g_overlayBits = nullptr;
static int g_overlayAllocW = 0;
static int g_overlayAllocH = 0;
static ATOM g_overlayAtom = 0;

static HINSTANCE GetModInstance() {
    HMODULE hm = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                           GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       (LPCWSTR)&GetModInstance, &hm);
    return hm;
}

static bool IsOverlayWindow(HWND hwnd) {
    HWND ov = g_hwndOverlay.load(std::memory_order_acquire);
    return hwnd != nullptr && ov != nullptr && hwnd == ov;
}

static void EnsureOverlayWindow() {
    HWND cur = g_hwndOverlay.load(std::memory_order_acquire);
    if (cur && IsWindow(cur)) return;

    HINSTANCE hInst = GetModInstance();
    if (g_overlayAtom == 0) {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = DefWindowProcW;
        wc.hInstance = hInst;
        wc.lpszClassName = L"WindhawkFluentWaveOverlay";
        g_overlayAtom = RegisterClassExW(&wc);
    }

    HWND hwnd = CreateWindowExW(
        WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
        L"WindhawkFluentWaveOverlay", L"", WS_POPUP,
        0, 0, 1, 1, nullptr, nullptr, hInst, nullptr);
    g_hwndOverlay.store(hwnd, std::memory_order_release);
}

static bool EnsureOverlaySurface(int outW, int outH) {
    EnsureOverlayWindow();
    HWND overlay = g_hwndOverlay.load(std::memory_order_acquire);
    if (!overlay || !IsWindow(overlay)) return false;

    if (!g_hdcOverlay) {
        HDC hdcScreen = GetDC(nullptr);
        if (!hdcScreen) return false;
        g_hdcOverlay = CreateCompatibleDC(hdcScreen);
        ReleaseDC(nullptr, hdcScreen);
        if (!g_hdcOverlay) return false;
    }

    if (g_hbmOverlay && g_overlayAllocW >= outW && g_overlayAllocH >= outH) return true;

    if (g_hbmOverlay) {
        if (g_oldOverlayBm) {
            SelectObject(g_hdcOverlay, g_oldOverlayBm);
            g_oldOverlayBm = nullptr;
        }
        DeleteObject(g_hbmOverlay);
        g_hbmOverlay = nullptr;
        g_overlayBits = nullptr;
    }

    g_overlayAllocW = std::max(outW, 512);
    g_overlayAllocH = std::max(outH, 640);

    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = g_overlayAllocW;
    bmi.bmiHeader.biHeight = -g_overlayAllocH;
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    g_hbmOverlay = CreateDIBSection(g_hdcOverlay, &bmi, DIB_RGB_COLORS, (void**)&g_overlayBits, nullptr, 0);
    if (!g_hbmOverlay || !g_overlayBits) {
        if (g_hbmOverlay) DeleteObject(g_hbmOverlay);
        g_hbmOverlay = nullptr;
        g_overlayBits = nullptr;
        g_overlayAllocW = 0;
        g_overlayAllocH = 0;
        return false;
    }

    g_oldOverlayBm = SelectObject(g_hdcOverlay, g_hbmOverlay);
    return true;
}

static void DestroyOverlayResources() {
    HWND overlay = g_hwndOverlay.exchange(nullptr, std::memory_order_acq_rel);
    if (overlay && IsWindow(overlay)) DestroyWindow(overlay);
    if (g_hdcOverlay && g_oldOverlayBm) {
        SelectObject(g_hdcOverlay, g_oldOverlayBm);
        g_oldOverlayBm = nullptr;
    }
    if (g_hbmOverlay) {
        DeleteObject(g_hbmOverlay);
        g_hbmOverlay = nullptr;
        g_overlayBits = nullptr;
    }
    if (g_hdcOverlay) {
        DeleteDC(g_hdcOverlay);
        g_hdcOverlay = nullptr;
    }
    if (g_overlayAtom != 0) {
        UnregisterClassW(L"WindhawkFluentWaveOverlay", GetModInstance());
        g_overlayAtom = 0;
    }
    g_overlayAllocW = 0;
    g_overlayAllocH = 0;
}

static UnfoldDir DetectUnfoldDirection(const RECT& rc, POINT cursor) {
    int cx = (rc.left + rc.right) / 2;
    int cy = (rc.top + rc.bottom) / 2;
    int dx = cursor.x - cx;
    int dy = cursor.y - cy;

    if (std::abs(dx) > (rc.right - rc.left) / 2 + 12 && std::abs(dx) > std::abs(dy)) {
        return (dx < 0) ? UnfoldDir::FromRight : UnfoldDir::FromLeft;
    }
    return (dy > 0) ? UnfoldDir::FromBottom : UnfoldDir::FromTop;
}

static float MacSpring(float t, float settleStrength) {
    t = std::clamp(t, 0.0f, 1.0f);
    float inv = 1.0f - t;
    float ease = 1.0f - inv * inv * inv * inv * inv;
    if (settleStrength <= 0.001f) return ease;
    float decay = std::exp(-6.8f * t);
    float osc = std::sin(3.14159265f * 1.3f * t) * settleStrength * 0.03f;
    return std::clamp(ease + decay * osc, 0.0f, 1.035f);
}

inline uint32_t ScalePremulPixel(uint32_t px, uint32_t alphaQ8, uint32_t sheenQ8) {
    uint32_t a = (((px >> 24) & 0xFF) * alphaQ8) >> 8;
    if (a == 0) return 0;
    uint32_t r = (((px >> 16) & 0xFF) * alphaQ8) >> 8;
    uint32_t g = (((px >> 8) & 0xFF) * alphaQ8) >> 8;
    uint32_t b = ((px & 0xFF) * alphaQ8) >> 8;

    if (sheenQ8 > 0 && (r | g | b) != 0) {
        r = std::min(a, r + (((a - r) * sheenQ8) >> 8));
        g = std::min(a, g + (((a - g) * sheenQ8) >> 8));
        b = std::min(a, b + (((a - b) * sheenQ8) >> 8));
    }
    return (a << 24) | (r << 16) | (g << 8) | b;
}

static void RenderMacUnfoldFrame(const WaveSession& ws, float p) {
    const int W = ws.width;
    const int H = ws.height;
    if (W <= 0 || H <= 0 || ws.fusedPixels.size() < (size_t)W * H) return;

    const int pad = 4;
    const int outW = W + pad * 2;
    const int outH = H + pad * 2;
    if (!EnsureOverlaySurface(outW, outH)) return;
    if (g_overlayAllocW < outW || g_overlayAllocH < outH || !g_overlayBits) return;

    for (int y = 0; y < outH; y++) {
        memset(g_overlayBits + (size_t)y * g_overlayAllocW, 0, (size_t)outW * 4);
    }

    p = std::clamp(p, 0.0f, 1.0f);
    const float dpiScale = (float)ws.dpi / 96.0f;
    const float inten = ws.settings.intensity;
    const float settle = (float)ws.settings.rings / 4.0f;

    float prog = MacSpring(p, settle * 0.5f);
    float alphaProg = std::clamp(p / 0.42f, 0.0f, 1.0f);
    alphaProg = alphaProg * alphaProg * (3.0f - 2.0f * alphaProg);
    uint32_t alphaQ8 = (uint32_t)std::clamp(alphaProg * 256.0f, 0.0f, 256.0f);

    float anchorX = std::clamp((float)(ws.cursorPos.x - ws.unionScreenRect.left), 0.0f, (float)W);
    float anchorY = std::clamp((float)(ws.cursorPos.y - ws.unionScreenRect.top), 0.0f, (float)H);

    bool vertical = (ws.dir == UnfoldDir::FromTop || ws.dir == UnfoldDir::FromBottom);
    float mainScale = 0.24f + 0.76f * prog;
    float crossScale = 0.965f + 0.035f * prog;
    float invMain = (mainScale > 0.001f) ? (1.0f / mainScale) : 1.0f;
    float invCross = (crossScale > 0.001f) ? (1.0f / crossScale) : 1.0f;

    float slideTravel = (1.0f - prog) * (10.0f * dpiScale * inten);
    float sheenStrength = (1.0f - p) * 0.12f * inten * settle;

    static thread_local std::vector<int> mapX;
    static thread_local std::vector<int> mapY;
    static thread_local std::vector<uint32_t> sheenRowQ8;
    mapX.resize(W);
    mapY.resize(H);
    sheenRowQ8.resize(H);

    if (vertical) {
        float originY = (ws.dir == UnfoldDir::FromTop) ? 0.0f : (float)(H - 1);
        float slideY = (ws.dir == UnfoldDir::FromTop) ? -slideTravel : slideTravel;

        for (int y = 0; y < H; y++) {
            float sy = originY + (((float)y - originY) - slideY) * invMain;
            mapY[y] = (sy >= 0.0f && sy < (float)H) ? (int)(sy + 0.5f) : -1;

            float edgeDist = (ws.dir == UnfoldDir::FromTop)
                                 ? std::abs((float)y - (float)H * prog * 0.85f)
                                 : std::abs((float)(H - 1 - y) - (float)H * prog * 0.85f);
            float s = std::exp(-std::pow(edgeDist / (18.0f * dpiScale), 2.0f)) * sheenStrength;
            sheenRowQ8[y] = (uint32_t)std::clamp(s * 256.0f, 0.0f, 255.0f);
        }

        for (int x = 0; x < W; x++) {
            float sx = anchorX + ((float)x - anchorX) * invCross;
            mapX[x] = (sx >= 0.0f && sx < (float)W) ? (int)(sx + 0.5f) : -1;
        }

        for (int y = 0; y < H; y++) {
            int sy = mapY[y];
            if (sy < 0 || sy >= H) continue;
            const uint32_t* srcRow = ws.fusedPixels.data() + (size_t)sy * W;
            uint32_t* dstRow = g_overlayBits + (size_t)(y + pad) * g_overlayAllocW + pad;
            uint32_t sQ8 = sheenRowQ8[y];
            float persp = 1.0f + (1.0f - prog) * 0.04f * inten *
                          ((ws.dir == UnfoldDir::FromTop) ? (1.0f - (float)y / std::max(1, H))
                                                          : ((float)y / std::max(1, H)));

            for (int x = 0; x < W; x++) {
                float sxF = anchorX + (((float)x - anchorX) * persp) * invCross;
                int sx = (sxF >= 0.0f && sxF < (float)W) ? (int)(sxF + 0.5f) : -1;
                if (sx < 0 || sx >= W) continue;
                uint32_t px = srcRow[sx];
                if ((px >> 24) == 0) continue;
                dstRow[x] = ScalePremulPixel(px, alphaQ8, sQ8);
            }
        }
    } else {
        float originX = (ws.dir == UnfoldDir::FromLeft) ? 0.0f : (float)(W - 1);
        float slideX = (ws.dir == UnfoldDir::FromLeft) ? -slideTravel : slideTravel;

        for (int x = 0; x < W; x++) {
            float sx = originX + (((float)x - originX) - slideX) * invMain;
            mapX[x] = (sx >= 0.0f && sx < (float)W) ? (int)(sx + 0.5f) : -1;
        }
        for (int y = 0; y < H; y++) {
            float sy = anchorY + ((float)y - anchorY) * invCross;
            mapY[y] = (sy >= 0.0f && sy < (float)H) ? (int)(sy + 0.5f) : -1;
            float s = std::exp(-std::pow(((float)y - anchorY) / (32.0f * dpiScale), 2.0f)) * sheenStrength;
            sheenRowQ8[y] = (uint32_t)std::clamp(s * 256.0f, 0.0f, 255.0f);
        }

        for (int y = 0; y < H; y++) {
            int sy = mapY[y];
            if (sy < 0 || sy >= H) continue;
            const uint32_t* srcRow = ws.fusedPixels.data() + (size_t)sy * W;
            uint32_t* dstRow = g_overlayBits + (size_t)(y + pad) * g_overlayAllocW + pad;
            uint32_t sQ8 = sheenRowQ8[y];

            for (int x = 0; x < W; x++) {
                int sx = mapX[x];
                if (sx < 0 || sx >= W) continue;
                uint32_t px = srcRow[sx];
                if ((px >> 24) == 0) continue;
                dstRow[x] = ScalePremulPixel(px, alphaQ8, sQ8);
            }
        }
    }

    POINT ptPos{ ws.unionScreenRect.left - pad, ws.unionScreenRect.top - pad };
    SIZE szWnd{ outW, outH };
    POINT ptSrc{ 0, 0 };
    BLENDFUNCTION bf{};
    bf.BlendOp = AC_SRC_OVER;
    bf.BlendFlags = 0;
    bf.SourceConstantAlpha = 255;
    bf.AlphaFormat = AC_SRC_ALPHA;

    HWND overlay = g_hwndOverlay.load(std::memory_order_acquire);
    if (overlay && IsWindow(overlay) &&
        UpdateLayeredWindow(overlay, nullptr, &ptPos, &szWnd, g_hdcOverlay, &ptSrc, 0, &bf, ULW_ALPHA)) {
        if (IsWindow(overlay) && !IsWindowVisible(overlay)) {
            SetWindowPos(overlay, HWND_TOPMOST, ptPos.x, ptPos.y, szWnd.cx, szWnd.cy,
                         SWP_NOACTIVATE | SWP_SHOWWINDOW);
        }
    }
}

static void HideWaveOverlay() {
    HWND overlay = g_hwndOverlay.load(std::memory_order_acquire);
    if (overlay && IsWindow(overlay) && IsWindowVisible(overlay)) {
        ShowWindow(overlay, SW_HIDE);
    }
}

// ---------------------------------------------------------------------------
// Animation Thread Loop & Drop Shadow
// ---------------------------------------------------------------------------

static void FastBoxBlur(const float* src, float* dst, float* temp, int w, int h, int radius) {
    if (radius <= 0) {
        memcpy(dst, src, (size_t)w * h * sizeof(float));
        return;
    }
    float invK = 1.0f / (float)(2 * radius + 1);

    for (int y = 0; y < h; y++) {
        const float* rowIn = src + (size_t)y * w;
        float* rowOut = temp + (size_t)y * w;
        float sum = 0.0f;
        for (int x = -radius; x <= radius; x++) sum += rowIn[std::clamp(x, 0, w - 1)];
        rowOut[0] = sum * invK;
        for (int x = 1; x < w; x++) {
            sum += rowIn[std::min(x + radius, w - 1)] - rowIn[std::max(x - radius - 1, 0)];
            rowOut[x] = sum * invK;
        }
    }

    for (int x = 0; x < w; x++) {
        float sum = 0.0f;
        for (int y = -radius; y <= radius; y++) sum += temp[(size_t)std::clamp(y, 0, h - 1) * w + x];
        dst[x] = sum * invK;
        for (int y = 1; y < h; y++) {
            sum += temp[(size_t)std::min(y + radius, h - 1) * w + x] -
                   temp[(size_t)std::max(y - radius - 1, 0) * w + x];
            dst[(size_t)y * w + x] = sum * invK;
        }
    }
}

static void GenerateDropShadow(std::vector<uint32_t>& pixels, int w, int h, int pad, UINT dpi) {
    if (w <= 0 || h <= 0 || pad <= 0 || pixels.size() < (size_t)w * h) return;

    float scale = (dpi > 0) ? ((float)dpi / 96.0f) : 1.0f;
    int radAmb = std::max(1, (int)std::round(6.0f * scale));
    int radDir = std::max(1, (int)std::round(10.0f * scale));
    int yShift = std::max(1, (int)std::round(4.0f * scale));

    const size_t n = (size_t)w * h;
    std::vector<float> mask(n, 0.0f);
    std::vector<uint8_t> isCard(n, 0);
    for (size_t i = 0; i < n; i++) {
        if ((pixels[i] >> 24) > 128) {
            mask[i] = 1.0f;
            isCard[i] = 1;
        }
    }

    std::vector<float> buf1(n, 0.0f), buf2(n, 0.0f), temp(n, 0.0f);
    FastBoxBlur(mask.data(), buf1.data(), temp.data(), w, h, radAmb);
    FastBoxBlur(buf1.data(), buf2.data(), temp.data(), w, h, radAmb);

    // Reuse buf1 as shiftedMask to avoid an extra full-frame allocation
    memset(buf1.data(), 0, n * sizeof(float));
    for (int y = 0; y < h; y++) {
        int srcY = y - yShift;
        if (srcY >= 0 && srcY < h) {
            memcpy(buf1.data() + (size_t)y * w, mask.data() + (size_t)srcY * w, (size_t)w * sizeof(float));
        }
    }
    mask.clear();

    FastBoxBlur(buf1.data(), temp.data(), buf1.data(), w, h, radDir);
    // Note: pass distinct scratch buffer for second blur pass
    std::vector<float> dirFinal(n, 0.0f);
    FastBoxBlur(temp.data(), dirFinal.data(), buf1.data(), w, h, radDir);

    for (size_t i = 0; i < n; i++) {
        if (isCard[i]) continue;
        float totalA = buf2[i] * 26.0f + dirFinal[i] * 50.0f;
        uint8_t sa = (uint8_t)std::clamp(totalA + 0.5f, 0.0f, 255.0f);
        if (sa > 0) pixels[i] = (uint32_t)sa << 24;
    }
}

static void FinishAllActiveAnims(const wchar_t* why, bool flushDwm) {
    std::vector<Anim> toRestore;
    {
        std::lock_guard<std::mutex> lock(g_animMutex);
        for (auto& [h, a] : g_anims) toRestore.push_back(a);
        g_anims.clear();
        g_activeAnimCount.store(0, std::memory_order_release);
    }
    for (const auto& a : toRestore) RestoreRealWindow(a, why);
    if (flushDwm) DwmFlush();
    HideWaveOverlay();
}

static void AnimThreadProc() {
    WaveSession session;

    while (!g_stop.load(std::memory_order_acquire)) {
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }

        if (g_resetSession.exchange(false, std::memory_order_acq_rel)) {
            HideWaveOverlay();
            session = WaveSession{};
        }

        std::vector<Anim> currentAnims;
        bool anyCancelledOrHidden = false;
        LONGLONG now = Now();

        {
            std::lock_guard<std::mutex> lock(g_animMutex);
            if (g_anims.empty()) {
                currentAnims.clear();
            } else {
                currentAnims.reserve(g_anims.size());
                for (auto& [h, a] : g_anims) {
                    if (!h || !IsWindow(h) || !IsWindowVisible(h)) {
                        anyCancelledOrHidden = true;
                    } else {
                        RECT curRc{};
                        if (GetWindowRect(h, &curRc)) {
                            int cw = curRc.right - curRc.left;
                            int ch = curRc.bottom - curRc.top;
                            UINT dpi = SafeGetDpiForWindow(h);
                            if (cw >= MulDiv(a.settings.minWidth, dpi, 96) &&
                                ch >= MulDiv(a.settings.minHeight, dpi, 96) &&
                                a.firstSizedQpc == 0) {
                                a.firstSizedQpc = now;
                                a.lastResizeQpc = now;
                                a.lastRect = curRc;
                            }
                        }
                    }
                    currentAnims.push_back(a);
                }
            }
        }

        if (currentAnims.empty()) {
            if (session.active) {
                HideWaveOverlay();
                session = WaveSession{};
            }
            MsgWaitForMultipleObjectsEx(1, &g_wakeEvent, INFINITE, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
            continue;
        }

        if (anyCancelledOrHidden) {
            FinishAllActiveAnims(L"window hidden or cancelled", false);
            session = WaveSession{};
            continue;
        }

        if (!session.captured) {
            LONGLONG earliestCreated = now;
            LONGLONG mainFirstSized = 0;
            LONGLONG anyFirstSized = 0;
            LONGLONG latestResize = 0;
            int mainWidth = 0;
            UINT mainDpi = 96;
            bool anyArmed = false;

            for (const auto& a : currentAnims) {
                if (!a.armed || !a.hwnd || !IsWindow(a.hwnd)) continue;
                anyArmed = true;
                if (a.createdQpc < earliestCreated) earliestCreated = a.createdQpc;
                if (a.lastResizeQpc > latestResize) latestResize = a.lastResizeQpc;

                RECT rc{};
                if (!GetWindowRect(a.hwnd, &rc)) continue;
                int w = rc.right - rc.left;
                int h = rc.bottom - rc.top;
                UINT dpi = SafeGetDpiForWindow(a.hwnd);

                if (w >= MulDiv(a.settings.minWidth, dpi, 96) &&
                    h >= MulDiv(a.settings.minHeight, dpi, 96)) {
                    LONGLONG fs = a.firstSizedQpc ? a.firstSizedQpc : now;
                    if (anyFirstSized == 0 || fs < anyFirstSized) anyFirstSized = fs;
                    if (h >= MulDiv(130, dpi, 96)) {
                        mainFirstSized = fs;
                        mainWidth = w;
                        mainDpi = dpi;
                    }
                }
            }

            if (!anyArmed) {
                Sleep(3);
                continue;
            }

            double sinceCreateMs = ElapsedMs(earliestCreated, now);
            if (mainFirstSized == 0) {
                if (anyFirstSized == 0 || ElapsedMs(anyFirstSized, now) < 220.0) {
                    if (sinceCreateMs < 500.0) {
                        Sleep(3);
                        continue;
                    }
                }
                mainFirstSized = anyFirstSized ? anyFirstSized : earliestCreated;
            }

            double waitNeededMs = (mainWidth >= MulDiv(340, mainDpi, 96)) ? 36.0 : 58.0;
            double sinceMainSizedMs = ElapsedMs(mainFirstSized, now);
            double sinceResizeMs = ElapsedMs(latestResize, now);

            if (sinceMainSizedMs < waitNeededMs || (sinceResizeMs < 16.0 && sinceMainSizedMs < 110.0)) {
                Sleep(3);
                continue;
            }

            std::vector<CapturedCard> validCards;
            HWND primaryHwnd = nullptr;
            int maxArea = 0;
            Settings activeSettings;
            bool hasActiveSettings = false;
            POINT clickPt{};

            for (const auto& a : currentAnims) {
                if (!a.armed || !a.hwnd || !IsWindow(a.hwnd)) continue;
                CapturedCard card = CapturePopupCard(a.hwnd, a.settings.minWidth, a.settings.minHeight);
                if (card.valid) {
                    int area = card.width * card.height;
                    if (!hasActiveSettings || area > maxArea) {
                        maxArea = area;
                        primaryHwnd = a.hwnd;
                        activeSettings = a.settings;
                        clickPt = a.cursorPos;
                        hasActiveSettings = true;
                    }
                    validCards.push_back(std::move(card));
                }
            }

            if (!hasActiveSettings || validCards.empty()) {
                session.captureRetries++;
                if (sinceMainSizedMs < 260.0 && session.captureRetries < 40) {
                    Sleep(6);
                    continue;
                }
                FinishAllActiveAnims(L"capture empty fallback", false);
                session = WaveSession{};
                continue;
            }

            bool mainFlyoutMissing = false;
            if (mainFirstSized != 0) {
                bool foundMain = false;
                for (const auto& c : validCards) {
                    if (c.height >= MulDiv(100, mainDpi, 96)) {
                        foundMain = true;
                        break;
                    }
                }
                if (!foundMain) mainFlyoutMissing = true;
            }

            bool anyMissingIcons = false;
            bool anyMissingBg = false;
            for (const auto& c : validCards) {
                if (!c.hasIcons) anyMissingIcons = true;
                if (!c.hasBackground) anyMissingBg = true;
            }

            if (mainFlyoutMissing || ((anyMissingIcons || anyMissingBg) && sinceMainSizedMs < 260.0)) {
                session.captureRetries++;
                if (sinceMainSizedMs < 260.0 && session.captureRetries < 40) {
                    Sleep(6);
                    continue;
                }
                if (anyMissingBg) {
                    FinishAllActiveAnims(L"capture missing background fallback", false);
                    session = WaveSession{};
                    continue;
                }
            }

            UINT sessionDpi = SafeGetDpiForWindow(primaryHwnd);
            const int shadowPad = MulDiv(24, sessionDpi, 96);
            RECT unionRc = validCards[0].cardScreenRect;
            for (size_t i = 1; i < validCards.size(); i++) {
                unionRc.left = std::min(unionRc.left, validCards[i].cardScreenRect.left);
                unionRc.top = std::min(unionRc.top, validCards[i].cardScreenRect.top);
                unionRc.right = std::max(unionRc.right, validCards[i].cardScreenRect.right);
                unionRc.bottom = std::max(unionRc.bottom, validCards[i].cardScreenRect.bottom);
            }

            UnfoldDir dir = DetectUnfoldDirection(unionRc, clickPt);

            unionRc.left -= shadowPad;
            unionRc.top -= shadowPad;
            unionRc.right += shadowPad;
            unionRc.bottom += shadowPad;

            int uw = unionRc.right - unionRc.left;
            int uh = unionRc.bottom - unionRc.top;
            if (uw <= 0 || uh <= 0 || uw > 2048 || uh > 2048) {
                FinishAllActiveAnims(L"invalid union size", false);
                session = WaveSession{};
                continue;
            }

            session.active = true;
            session.captured = true;
            session.startQpc = Now();
            session.lastFrameQpc = 0;
            session.cursorPos = clickPt;
            session.unionScreenRect = unionRc;
            session.dir = dir;
            session.width = uw;
            session.height = uh;
            session.dpi = sessionDpi;
            session.settings = activeSettings;
            session.fusedPixels.assign((size_t)uw * uh, 0);

            std::vector<HWND> untracked;
            {
                std::lock_guard<std::mutex> lock(g_animMutex);
                for (const auto& a : currentAnims) {
                    auto it = g_anims.find(a.hwnd);
                    if (it == g_anims.end() || it->second.epoch != a.epoch) {
                        untracked.push_back(a.hwnd);
                    }
                }
            }
            for (const auto& a : currentAnims) {
                if (a.hwnd && IsWindow(a.hwnd)) {
                    SetLayeredWindowAttributes(a.hwnd, 0, 1, LWA_ALPHA);
                }
            }
            for (HWND h : untracked) {
                if (h && IsWindow(h)) SetLayeredWindowAttributes(h, 0, 255, LWA_ALPHA);
            }

            for (const auto& c : validCards) {
                int ox = c.cardScreenRect.left - unionRc.left;
                int oy = c.cardScreenRect.top - unionRc.top;
                for (int y = 0; y < c.height; y++) {
                    if (oy + y < 0 || oy + y >= uh) continue;
                    const uint32_t* src = c.pixels.data() + (size_t)y * c.width;
                    uint32_t* dst = session.fusedPixels.data() + (size_t)(oy + y) * uw + ox;
                    for (int x = 0; x < c.width; x++) {
                        if (ox + x >= 0 && ox + x < uw && (src[x] >> 24) != 0) dst[x] = src[x];
                    }
                }
            }

            GenerateDropShadow(session.fusedPixels, uw, uh, shadowPad, session.dpi);
        }

        LONGLONG frameNow = Now();
        double elapsed = ElapsedMs(session.startQpc, frameNow);
        float p = (float)(elapsed / (double)session.settings.durationMs);

        if (p >= 1.0f) {
            FinishAllActiveAnims(L"mac unfold done", false);
            session = WaveSession{};
            continue;
        }

        if (session.settings.maxFps > 0 && session.lastFrameQpc != 0) {
            double minFrameMs = 1000.0 / (double)session.settings.maxFps;
            double sinceLastMs = ElapsedMs(session.lastFrameQpc, frameNow);
            if (sinceLastMs < minFrameMs) {
                Sleep(1);
                continue;
            }
        }

        RenderMacUnfoldFrame(session, p);
        session.lastFrameQpc = Now();

        if (session.settings.maxFps == 0 && FAILED(DwmFlush())) {
            Sleep(4);
        }
    }

    FinishAllActiveAnims(L"mod unload", false);
    DestroyOverlayResources();
}

// ---------------------------------------------------------------------------
// Lifecycle Helpers & Hooks (UI-thread ownership for HWND mutations)
// ---------------------------------------------------------------------------

static bool WasRecentlyAnimated(HWND hwnd) {
    if (!hwnd) return false;
    std::lock_guard<std::mutex> lock(g_animMutex);
    if (g_anims.count(hwnd)) return true;
    auto it = g_recent.find(hwnd);
    return it != g_recent.end() && GetTickCount64() - it->second < 1200;
}

static RECT CurrentRect(HWND hwnd) {
    RECT rc{};
    if (hwnd && IsWindow(hwnd)) GetWindowRect(hwnd, &rc);
    return rc;
}

static bool PrepareAnim(HWND hwnd, const RECT& finalRect, const wchar_t* source) {
    if (!hwnd || !IsWindow(hwnd) || IsOverlayWindow(hwnd)) return false;
    if (GetAncestor(hwnd, GA_PARENT) != GetDesktopWindow()) return false;

    WCHAR cls[256];
    Settings s;
    if (!MatchTargetClassAndGetSettings(hwnd, cls, ARRAYSIZE(cls), s)) return false;

    int w = finalRect.right - finalRect.left;
    int h = finalRect.bottom - finalRect.top;
    Wh_Log(L"[%s] hwnd=%p class=\"%s\" rect=(%ld,%ld %dx%d)",
           source, hwnd, cls, finalRect.left, finalRect.top, w, h);

    bool isSubmenu = false;
    {
        std::lock_guard<std::mutex> lock(g_animMutex);
        ULONGLONG nowTick = GetTickCount64();
        for (const auto& [recentHwnd, openTime] : g_recent) {
            if (recentHwnd != hwnd && (nowTick - openTime) > 150 && (nowTick - openTime) < 15000) {
                if (recentHwnd && IsWindow(recentHwnd) && IsWindowVisible(recentHwnd)) {
                    isSubmenu = true;
                    break;
                }
            }
        }
    }
    if (isSubmenu) return false;

    LONGLONG now = Now();

    std::vector<Anim> staleToRestore;
    {
        std::lock_guard<std::mutex> lock(g_animMutex);
        for (auto it = g_anims.begin(); it != g_anims.end();) {
            if (it->first != hwnd && ElapsedMs(it->second.createdQpc, now) > 180.0) {
                staleToRestore.push_back(it->second);
                it = g_anims.erase(it);
            } else {
                ++it;
            }
        }
        if (!staleToRestore.empty()) {
            g_activeAnimCount.store((int)g_anims.size(), std::memory_order_release);
            g_resetSession.store(true, std::memory_order_release);
        }
    }
    for (const auto& oldAnim : staleToRestore) RestoreRealWindow(oldAnim, L"superseded by new popup");

    UINT dpi = SafeGetDpiForWindow(hwnd);
    Anim a;
    a.hwnd = hwnd;
    a.epoch = g_nextEpoch.fetch_add(1, std::memory_order_acq_rel);
    a.settings = s;
    a.createdQpc = now;
    a.firstSizedQpc = (w >= MulDiv(s.minWidth, dpi, 96) && h >= MulDiv(s.minHeight, dpi, 96)) ? now : 0;
    a.lastResizeQpc = now;
    a.lastRect = finalRect;
    GetCursorPos(&a.cursorPos);

    HideWindowForWave(a);

    {
        std::lock_guard<std::mutex> lock(g_animMutex);
        g_anims[hwnd] = a;
        g_activeAnimCount.store((int)g_anims.size(), std::memory_order_release);
    }
    return true;
}

static void StartAnim(HWND hwnd) {
    if (!hwnd) return;
    {
        std::lock_guard<std::mutex> lock(g_animMutex);
        auto it = g_anims.find(hwnd);
        if (it == g_anims.end()) return;
        it->second.armed = true;
        g_recent[hwnd] = GetTickCount64();
        if (g_recent.size() > 64) {
            ULONGLONG t = GetTickCount64();
            for (auto itR = g_recent.begin(); itR != g_recent.end();) {
                if (t - itR->second > 5000) itR = g_recent.erase(itR);
                else ++itR;
            }
        }
    }
    if (g_wakeEvent) SetEvent(g_wakeEvent);
}

static void CancelAnim(HWND hwnd, const wchar_t* why) {
    if (!hwnd || g_activeAnimCount.load(std::memory_order_acquire) == 0) return;

    Anim a;
    bool found = false;
    {
        std::lock_guard<std::mutex> lock(g_animMutex);
        auto it = g_anims.find(hwnd);
        if (it != g_anims.end()) {
            a = it->second;
            g_anims.erase(it);
            g_activeAnimCount.store((int)g_anims.size(), std::memory_order_release);
            found = true;
            g_resetSession.store(true, std::memory_order_release);
        }
    }
    if (found) {
        RestoreRealWindow(a, why);
        if (g_wakeEvent) SetEvent(g_wakeEvent);
    }
}

static void OnBeforeResize(HWND hwnd, const RECT& newRect, const wchar_t* source) {
    (void)source;
    if (!hwnd || g_activeAnimCount.load(std::memory_order_acquire) == 0) return;

    std::lock_guard<std::mutex> lock(g_animMutex);
    auto it = g_anims.find(hwnd);
    if (it == g_anims.end()) return;

    int oldW = it->second.lastRect.right - it->second.lastRect.left;
    int oldH = it->second.lastRect.bottom - it->second.lastRect.top;
    int newW = newRect.right - newRect.left;
    int newH = newRect.bottom - newRect.top;

    if (newW != oldW || newH != oldH || newRect.left != it->second.lastRect.left ||
        newRect.top != it->second.lastRect.top) {
        LONGLONG now = Now();
        UINT dpi = SafeGetDpiForWindow(hwnd);
        if (newW >= MulDiv(it->second.settings.minWidth, dpi, 96) &&
            newH >= MulDiv(it->second.settings.minHeight, dpi, 96) &&
            it->second.firstSizedQpc == 0) {
            it->second.firstSizedQpc = now;
        }
        it->second.lastResizeQpc = now;
        it->second.lastRect = newRect;
    }
}

using ShowWindow_t = BOOL(WINAPI*)(HWND, int);
static ShowWindow_t ShowWindow_Original;

static BOOL WINAPI ShowWindow_Hook(HWND hWnd, int nCmdShow) {
    if (!ShowWindow_Original) return FALSE;
    if (IsOverlayWindow(hWnd)) return ShowWindow_Original(hWnd, nCmdShow);
    bool prepared = false;
    if (nCmdShow == SW_HIDE) CancelAnim(hWnd, L"ShowWindow(SW_HIDE)");
    else if (nCmdShow != SW_MINIMIZE && nCmdShow != SW_SHOWMINIMIZED &&
             nCmdShow != SW_FORCEMINIMIZE && hWnd && IsWindow(hWnd) && !IsWindowVisible(hWnd)) {
        prepared = PrepareAnim(hWnd, CurrentRect(hWnd), L"ShowWindow");
    }
    BOOL ret = ShowWindow_Original(hWnd, nCmdShow);
    if (prepared) {
        if (hWnd && IsWindow(hWnd) && IsWindowVisible(hWnd)) StartAnim(hWnd);
        else CancelAnim(hWnd, L"not visible after ShowWindow");
    }
    return ret;
}

using SetWindowPos_t = BOOL(WINAPI*)(HWND, HWND, int, int, int, int, UINT);
static SetWindowPos_t SetWindowPos_Original;

static BOOL WINAPI SetWindowPos_Hook(HWND hWnd, HWND hWndInsertAfter, int X, int Y,
                                     int cx, int cy, UINT uFlags) {
    if (!SetWindowPos_Original) return FALSE;
    if (IsOverlayWindow(hWnd)) {
        return SetWindowPos_Original(hWnd, hWndInsertAfter, X, Y, cx, cy, uFlags);
    }
    bool prepared = false;
    if (uFlags & SWP_HIDEWINDOW) {
        CancelAnim(hWnd, L"SWP_HIDEWINDOW");
    } else if ((uFlags & SWP_SHOWWINDOW) && hWnd && IsWindow(hWnd) && !IsWindowVisible(hWnd)) {
        RECT nr = CurrentRect(hWnd);
        if (!(uFlags & SWP_NOMOVE)) OffsetRect(&nr, X - nr.left, Y - nr.top);
        if (!(uFlags & SWP_NOSIZE)) {
            nr.right = nr.left + cx;
            nr.bottom = nr.top + cy;
        }
        prepared = PrepareAnim(hWnd, nr, L"SetWindowPos");
    } else if ((uFlags & (SWP_NOSIZE | SWP_NOMOVE)) != (SWP_NOSIZE | SWP_NOMOVE) &&
               g_activeAnimCount.load(std::memory_order_acquire) > 0) {
        RECT nr = CurrentRect(hWnd);
        if (!(uFlags & SWP_NOMOVE)) OffsetRect(&nr, X - nr.left, Y - nr.top);
        if (!(uFlags & SWP_NOSIZE)) {
            nr.right = nr.left + cx;
            nr.bottom = nr.top + cy;
        }
        OnBeforeResize(hWnd, nr, L"SetWindowPos");
    }
    BOOL ret = SetWindowPos_Original(hWnd, hWndInsertAfter, X, Y, cx, cy, uFlags);
    if (prepared) {
        if (hWnd && IsWindow(hWnd) && IsWindowVisible(hWnd)) StartAnim(hWnd);
        else CancelAnim(hWnd, L"not visible after SetWindowPos");
    }
    return ret;
}

using DestroyWindow_t = BOOL(WINAPI*)(HWND);
static DestroyWindow_t DestroyWindow_Original;

static BOOL WINAPI DestroyWindow_Hook(HWND hWnd) {
    if (!DestroyWindow_Original) return FALSE;
    if (hWnd && !IsOverlayWindow(hWnd)) CancelAnim(hWnd, L"DestroyWindow");
    return DestroyWindow_Original(hWnd);
}

using MoveWindow_t = BOOL(WINAPI*)(HWND, int, int, int, int, BOOL);
static MoveWindow_t MoveWindow_Original;

static BOOL WINAPI MoveWindow_Hook(HWND hWnd, int X, int Y, int w, int h, BOOL repaint) {
    if (!MoveWindow_Original) return FALSE;
    if (g_activeAnimCount.load(std::memory_order_acquire) > 0) {
        RECT nr{X, Y, X + w, Y + h};
        OnBeforeResize(hWnd, nr, L"MoveWindow");
    }
    return MoveWindow_Original(hWnd, X, Y, w, h, repaint);
}

static int WINAPI SetWindowRgn_Hook(HWND hWnd, HRGN hRgn, BOOL bRedraw) {
    if (!SetWindowRgn_Original) return 0;
    if (g_ownCall || g_activeAnimCount.load(std::memory_order_acquire) == 0) {
        return SetWindowRgn_Original(hWnd, hRgn, bRedraw);
    }
    {
        std::lock_guard<std::mutex> lock(g_animMutex);
        auto it = g_anims.find(hWnd);
        if (it == g_anims.end()) return SetWindowRgn_Original(hWnd, hRgn, bRedraw);
        Anim& a = it->second;
        a.hasAppRgn = hRgn != nullptr;
        a.appRgnData.clear();
        if (hRgn) {
            DWORD size = GetRegionData(hRgn, 0, nullptr);
            if (size) {
                a.appRgnData.resize(size);
                if (!GetRegionData(hRgn, size, (RGNDATA*)a.appRgnData.data())) a.appRgnData.clear();
            }
        }
    }
    if (hRgn) DeleteObject(hRgn);
    MySetWindowRgn(hWnd, nullptr, FALSE);
    return 1;
}

using CreateWindowExW_t = HWND(WINAPI*)(DWORD, LPCWSTR, LPCWSTR, DWORD, int, int, int,
                                        int, HWND, HMENU, HINSTANCE, LPVOID);
static CreateWindowExW_t CreateWindowExW_Original;

static HWND WINAPI CreateWindowExW_Hook(DWORD exStyle, LPCWSTR cls, LPCWSTR name,
                                        DWORD style, int x, int y, int w, int h,
                                        HWND parent, HMENU menu, HINSTANCE inst,
                                        LPVOID param) {
    if (!CreateWindowExW_Original) return nullptr;
    HWND hwnd = CreateWindowExW_Original(exStyle, cls, name, style, x, y, w, h, parent,
                                         menu, inst, param);
    if (hwnd && (style & WS_VISIBLE) && !(style & WS_CHILD) && IsWindow(hwnd) && IsWindowVisible(hwnd)) {
        if (PrepareAnim(hwnd, CurrentRect(hwnd), L"CreateWindowExW")) StartAnim(hwnd);
    }
    return hwnd;
}

using DwmSetWindowAttribute_t = HRESULT(WINAPI*)(HWND, DWORD, LPCVOID, DWORD);
static DwmSetWindowAttribute_t DwmSetWindowAttribute_Original;

static HRESULT WINAPI DwmSetWindowAttribute_Hook(HWND hwnd, DWORD attr, LPCVOID pv,
                                                 DWORD cb) {
    if (!DwmSetWindowAttribute_Original) return E_FAIL;
    if (attr != DWMWA_CLOAK || !pv || cb < sizeof(BOOL))
        return DwmSetWindowAttribute_Original(hwnd, attr, pv, cb);
    bool cloak = *(const BOOL*)pv != FALSE;
    bool prepared = false;
    if (cloak) CancelAnim(hwnd, L"cloak");
    else if (hwnd && IsWindow(hwnd) && IsWindowVisible(hwnd)) {
        prepared = PrepareAnim(hwnd, CurrentRect(hwnd), L"Uncloak");
    }
    HRESULT hr = DwmSetWindowAttribute_Original(hwnd, attr, pv, cb);
    if (prepared) {
        if (SUCCEEDED(hr)) StartAnim(hwnd);
        else CancelAnim(hwnd, L"uncloak failed");
    }
    return hr;
}

// ---------------------------------------------------------------------------
// Fallback: WinEvents (wake-only, no cross-thread HWND style/region mutation)
// ---------------------------------------------------------------------------

#ifndef EVENT_OBJECT_UNCLOAKED
#define EVENT_OBJECT_UNCLOAKED 0x8018
#endif

[[clang::no_destroy]] static std::optional<std::thread> g_eventThread;
static std::atomic<DWORD> g_eventThreadId{0};

static void CALLBACK WinEventProc(HWINEVENTHOOK, DWORD event, HWND hwnd, LONG idObject,
                                  LONG idChild, DWORD, DWORD) {
    if (g_stop.load(std::memory_order_acquire) || !g_hooksInstalled.load(std::memory_order_acquire)) return;
    if (idObject != OBJID_WINDOW || idChild != CHILDID_SELF || !hwnd || IsOverlayWindow(hwnd)) return;
    if (event == EVENT_OBJECT_HIDE) {
        std::lock_guard<std::mutex> lock(g_animMutex);
        if (g_anims.count(hwnd)) {
            g_resetSession.store(true, std::memory_order_release);
            if (g_wakeEvent) SetEvent(g_wakeEvent);
        }
        return;
    }
    if (!WasRecentlyAnimated(hwnd) && g_wakeEvent) {
        SetEvent(g_wakeEvent);
    }
}

static void EventThreadProc() {
    MSG msg;
    PeekMessageW(&msg, nullptr, 0, 0, PM_NOREMOVE);
    g_eventThreadId.store(GetCurrentThreadId(), std::memory_order_release);

    DWORD pid = GetCurrentProcessId();
    HWINEVENTHOOK h1 = SetWinEventHook(EVENT_OBJECT_SHOW, EVENT_OBJECT_SHOW, nullptr,
                                       WinEventProc, pid, 0, WINEVENT_OUTOFCONTEXT);
    HWINEVENTHOOK h2 = SetWinEventHook(EVENT_OBJECT_UNCLOAKED, EVENT_OBJECT_UNCLOAKED,
                                       nullptr, WinEventProc, pid, 0,
                                       WINEVENT_OUTOFCONTEXT);
    HWINEVENTHOOK h3 = SetWinEventHook(EVENT_OBJECT_HIDE, EVENT_OBJECT_HIDE, nullptr,
                                       WinEventProc, pid, 0, WINEVENT_OUTOFCONTEXT);
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    if (h1) UnhookWinEvent(h1);
    if (h2) UnhookWinEvent(h2);
    if (h3) UnhookWinEvent(h3);
}

// ---------------------------------------------------------------------------
// Mod Lifecycle
// ---------------------------------------------------------------------------

BOOL Wh_ModInit() {
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    g_qpcFreq = f.QuadPart ? f.QuadPart : 1;

    LoadSettings();
    Wh_Log(L"==== Init v1.2.1 (Directional macOS Unfold), pid=%lu ====", GetCurrentProcessId());

    g_wakeEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!g_wakeEvent) return FALSE;

    WindhawkUtils::SetFunctionHook(DestroyWindow, DestroyWindow_Hook, &DestroyWindow_Original);
    WindhawkUtils::SetFunctionHook(ShowWindow, ShowWindow_Hook, &ShowWindow_Original);
    WindhawkUtils::SetFunctionHook(SetWindowPos, SetWindowPos_Hook, &SetWindowPos_Original);
    WindhawkUtils::SetFunctionHook(MoveWindow, MoveWindow_Hook, &MoveWindow_Original);
    WindhawkUtils::SetFunctionHook(SetWindowRgn, SetWindowRgn_Hook, &SetWindowRgn_Original);
    WindhawkUtils::SetFunctionHook(CreateWindowExW, CreateWindowExW_Hook, &CreateWindowExW_Original);
    WindhawkUtils::SetFunctionHook(DwmSetWindowAttribute, DwmSetWindowAttribute_Hook,
                                   &DwmSetWindowAttribute_Original);

    g_stop.store(false, std::memory_order_release);
    g_hooksInstalled.store(true, std::memory_order_release);
    g_eventThreadId.store(0, std::memory_order_release);
    g_animThread.emplace(AnimThreadProc);
    g_eventThread.emplace(EventThreadProc);
    return TRUE;
}

void Wh_ModUninit() {
    Wh_Log(L"Uninit");

    g_hooksInstalled.store(false, std::memory_order_release);
    g_stop.store(true, std::memory_order_release);

    if (g_eventThread) {
        DWORD tid = g_eventThreadId.load(std::memory_order_acquire);
        if (tid) PostThreadMessageW(tid, WM_QUIT, 0, 0);
        g_eventThread->join();
        g_eventThread.reset();
        g_eventThreadId.store(0, std::memory_order_release);
    }

    if (g_wakeEvent) SetEvent(g_wakeEvent);
    if (g_animThread) {
        g_animThread->join();
        g_animThread.reset();
    }
    if (g_wakeEvent) {
        CloseHandle(g_wakeEvent);
        g_wakeEvent = nullptr;
    }
}

void Wh_ModSettingsChanged() {
    LoadSettings();
    Wh_Log(L"SettingsChanged");
}
