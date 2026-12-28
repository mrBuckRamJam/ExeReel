/*
 * ExeReel - Standalone MP4 video & audio recorder for Windows executables
 *
 * Launches any Windows executable (.exe), captures real-time video and system
 * audio, and encodes directly to a standard MP4 (H.264 + AAC) file using only
 * built-in Windows 10/11 APIs (zero external dependencies):
 *   - Video capture : DXGI Desktop Duplication (D3D11) with automatic GDI fallback
 *   - Audio capture : WASAPI System Audio Loopback
 *   - MP4 mux/codec : Windows Media Foundation Sink Writer (H.264 + AAC)
 *
 * Build (MSVC x64):
 *   cl /nologo /O2 /MT /EHsc /W3 ExeReel.cpp /Fe:..\ExeReel.exe ^
 *      mfplat.lib mfreadwrite.lib mfuuid.lib d3d11.lib dxgi.lib ole32.lib ^
 *      user32.lib gdi32.lib winmm.lib
 */

#define _CRT_SECURE_NO_WARNINGS
#define NOMINMAX
#include <windows.h>
#include <tlhelp32.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mferror.h>
#include <codecapi.h>
#include <mmsystem.h>

#include <atomic>
#include <cctype>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <io.h>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include "ExeReel_ipc.h"

#pragma comment(lib, "mfplat.lib")
#pragma comment(lib, "mfreadwrite.lib")
#pragma comment(lib, "mfuuid.lib")
#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "winmm.lib")

/* --- Console & timing helpers --- */
static std::atomic<bool> g_stop_requested{false};

static BOOL WINAPI console_ctrl_handler(DWORD ctrl_type) {
    if (ctrl_type == CTRL_C_EVENT || ctrl_type == CTRL_BREAK_EVENT || ctrl_type == CTRL_CLOSE_EVENT) {
        g_stop_requested.store(true);
        return TRUE;
    }
    return FALSE;
}

static double now_sec() {
    static LARGE_INTEGER freq = {0};
    LARGE_INTEGER cnt;
    if (freq.QuadPart == 0) QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&cnt);
    return (double)cnt.QuadPart / (double)freq.QuadPart;
}

static std::string trim_str(std::string s) {
    if (s.size() >= 3 && (unsigned char)s[0] == 0xEF && (unsigned char)s[1] == 0xBB && (unsigned char)s[2] == 0xBF)
        s.erase(0, 3);
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == ' ' || s.back() == '\t'))
        s.pop_back();
    size_t i = 0;
    while (i < s.size() && (s[i] == ' ' || s[i] == '\t')) i++;
    if (i > 0) s.erase(0, i);
    if (s.size() >= 2 && s.front() == '"' && s.back() == '"')
        s = s.substr(1, s.size() - 2);
    return s;
}

static bool read_line_str(std::string &out) {
    char buf[2048];
    if (!fgets(buf, sizeof(buf), stdin)) return false;
    out = trim_str(buf);
    return true;
}

static int ask_choice(const char *prompt, int min_v, int max_v, int def_v) {
    std::string line;
    for (;;) {
        printf("%s [%d]: ", prompt, def_v);
        fflush(stdout);
        if (!read_line_str(line)) return def_v;
        if (line.empty()) return def_v;
        char *endp = nullptr;
        long v = strtol(line.c_str(), &endp, 10);
        if (endp != line.c_str() && *endp == '\0' && v >= min_v && v <= max_v)
            return (int)v;
        printf("  Invalid input. Please enter a number between %d and %d.\n", min_v, max_v);
    }
}

static bool ask_yes_no(const char *prompt, bool def_yes) {
    std::string line;
    for (;;) {
        printf("%s [%s]: ", prompt, def_yes ? "Y/n" : "y/N");
        fflush(stdout);
        if (!read_line_str(line)) return def_yes;
        if (line.empty()) return def_yes;
        char c = (char)tolower((unsigned char)line[0]);
        if (c == 'y') return true;
        if (c == 'n') return false;
        printf("  Please answer Y (yes) or N (no).\n");
    }
}

static bool file_exists(const std::string &path) {
    DWORD a = GetFileAttributesA(path.c_str());
    return (a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY));
}

static std::wstring utf8_to_wide(const std::string &s) {
    if (s.empty()) return L"";
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0);
    if (n <= 0) n = MultiByteToWideChar(CP_ACP, 0, s.c_str(), (int)s.size(), nullptr, 0);
    std::wstring w(n, L'\0');
    if (MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), &w[0], n) <= 0)
        MultiByteToWideChar(CP_ACP, 0, s.c_str(), (int)s.size(), &w[0], n);
    return w;
}

static std::string dirname_of(const std::string &path) {
    size_t p = path.find_last_of("\\/");
    return (p == std::string::npos) ? "" : path.substr(0, p);
}

static std::string stem_of(const std::string &path) {
    size_t p = path.find_last_of("\\/");
    std::string base = (p == std::string::npos) ? path : path.substr(p + 1);
    size_t d = base.find_last_of('.');
    return (d == std::string::npos) ? base : base.substr(0, d);
}

static void pause_if_interactive() {
    if (_isatty(_fileno(stdin))) {
        printf("\nPress ENTER to exit...");
        fflush(stdout);
        char tmp[16];
        fgets(tmp, sizeof(tmp), stdin);
    }
}

/* --- Target Process Window Tracking (supports F11 fullscreen <-> windowed) --- */
struct WinSearchCtx {
    std::vector<DWORD> pids;
    HWND best_hwnd = nullptr;
    int64_t best_area = 0;
};

static bool pid_in_list(const std::vector<DWORD> &pids, DWORD p) {
    for (DWORD x : pids) if (x == p) return true;
    return false;
}

static BOOL CALLBACK enum_target_win_cb(HWND hwnd, LPARAM lp) {
    auto *ctx = (WinSearchCtx *)lp;
    if (!IsWindowVisible(hwnd) || IsIconic(hwnd)) return TRUE;

    DWORD wpid = 0;
    GetWindowThreadProcessId(hwnd, &wpid);
    if (!pid_in_list(ctx->pids, wpid)) return TRUE;

    RECT cr = {};
    if (!GetClientRect(hwnd, &cr)) return TRUE;
    int cw = cr.right - cr.left;
    int ch = cr.bottom - cr.top;
    if (cw < 32 || ch < 32) return TRUE;

    int64_t area = (int64_t)cw * (int64_t)ch;
    if (area > ctx->best_area) {
        ctx->best_area = area;
        ctx->best_hwnd = hwnd;
    }
    return TRUE;
}

/* Finds the largest visible window belonging to root_pid (or its direct child processes) */
static HWND find_target_window(DWORD root_pid) {
    WinSearchCtx ctx;
    ctx.pids.push_back(root_pid);
    EnumWindows(enum_target_win_cb, (LPARAM)&ctx);
    if (ctx.best_hwnd) return ctx.best_hwnd;

    /* Fallback for launcher .exes: include child processes spawned by root_pid */
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap != INVALID_HANDLE_VALUE) {
        PROCESSENTRY32 pe = {};
        pe.dwSize = sizeof(pe);
        if (Process32First(snap, &pe)) {
            do {
                if (pe.th32ParentProcessID == root_pid)
                    ctx.pids.push_back(pe.th32ProcessID);
            } while (Process32Next(snap, &pe));
        }
        CloseHandle(snap);
        if (ctx.pids.size() > 1)
            EnumWindows(enum_target_win_cb, (LPARAM)&ctx);
    }
    return ctx.best_hwnd;
}

/* Checks whether a screen point directly hits the Windows desktop or taskbar */
static bool point_hits_desktop(int x, int y) {
    POINT pt = {x, y};
    HWND hw = WindowFromPoint(pt);
    if (!hw) return true;
    HWND root = GetAncestor(hw, GA_ROOT);
    if (root) hw = root;
    char cls[64] = {};
    if (GetClassNameA(hw, cls, sizeof(cls)) > 0) {
        if (strcmp(cls, "Progman") == 0 ||
            strcmp(cls, "WorkerW") == 0 ||
            strcmp(cls, "Shell_TrayWnd") == 0 ||
            strcmp(cls, "Shell_SecondaryTrayWnd") == 0) {
            return true;
        }
    }
    return false;
}

/* Verifies that the target window's client rect is not exposing the desktop/taskbar */
static bool rect_exposes_desktop(int rx, int ry, int rw, int rh) {
    int pad_x = (rw > 32) ? 8 : 2;
    int pad_y = (rh > 32) ? 8 : 2;
    int pts[5][2] = {
        { rx + rw / 2,         ry + rh / 2         },
        { rx + pad_x,          ry + pad_y          },
        { rx + rw - 1 - pad_x, ry + pad_y          },
        { rx + pad_x,          ry + rh - 1 - pad_y },
        { rx + rw - 1 - pad_x, ry + rh - 1 - pad_y }
    };
    for (int i = 0; i < 5; i++) {
        if (point_hits_desktop(pts[i][0], pts[i][1]))
            return true;
    }
    return false;
}

/* Fast grid check to see if the captured region contains any non-black pixels */
static bool region_has_nonblack_pixels(const uint8_t *bgra, int sw, int sh,
                                       int rx, int ry, int rw, int rh) {
    if (!bgra || rw < 4 || rh < 4) return false;
    const int gx = 32, gy = 18;
    int lit_count = 0;
    for (int iy = 0; iy < gy; iy++) {
        int sy = ry + (int)((int64_t)(iy * 2 + 1) * rh / (gy * 2));
        if (sy < 0) sy = 0;
        if (sy >= sh) sy = sh - 1;
        const uint8_t *row = bgra + (size_t)sy * sw * 4;
        for (int ix = 0; ix < gx; ix++) {
            int sx = rx + (int)((int64_t)(ix * 2 + 1) * rw / (gx * 2));
            if (sx < 0) sx = 0;
            if (sx >= sw) sx = sw - 1;
            int b = row[sx * 4 + 0];
            int g = row[sx * 4 + 1];
            int r = row[sx * 4 + 2];
            if (r > 12 || g > 12 || b > 12) {
                lit_count++;
                if (lit_count >= 3) return true;
            }
        }
    }
    return false;
}

/* Gets the window's client rectangle in screen coordinates, clamped to [0..scr_w, 0..scr_h] */
static bool get_window_client_rect_clamped(HWND hwnd, int scr_w, int scr_h,
                                           int &rx, int &ry, int &rw, int &rh,
                                           LONG &style_out) {
    if (!hwnd || !IsWindow(hwnd) || !IsWindowVisible(hwnd) || IsIconic(hwnd))
        return false;
    RECT cr = {};
    if (!GetClientRect(hwnd, &cr)) return false;
    int cw = cr.right - cr.left;
    int ch = cr.bottom - cr.top;
    if (cw < 16 || ch < 16) return false;

    POINT tl = {cr.left, cr.top};
    if (!ClientToScreen(hwnd, &tl)) return false;

    int x0 = tl.x;
    int y0 = tl.y;
    int x1 = tl.x + cw;
    int y1 = tl.y + ch;

    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > scr_w) x1 = scr_w;
    if (y1 > scr_h) y1 = scr_h;

    if (x1 - x0 < 16 || y1 - y0 < 16) return false;
    rx = x0;
    ry = y0;
    rw = x1 - x0;
    rh = y1 - y0;
    style_out = GetWindowLongA(hwnd, GWL_STYLE);
    return true;
}

/* --- Screen Capture: DXGI Desktop Duplication with automatic GDI fallback --- */
class ScreenCapturer {
public:
    int src_w = 0, src_h = 0;
    bool using_dxgi = false;

    bool init() {
        src_w = GetSystemMetrics(SM_CXSCREEN);
        src_h = GetSystemMetrics(SM_CYSCREEN);
        if (src_w <= 0 || src_h <= 0) return false;

        bgra_frame.assign((size_t)src_w * src_h * 4, 0);
        if (init_dxgi()) {
            using_dxgi = true;
            return true;
        }
        cleanup_dxgi();
        return init_gdi();
    }

    /* Zero-copy capture into internal bgra_frame; returns pointer via data() */
    const uint8_t *frame_ptr() const { return bgra_frame.empty() ? nullptr : bgra_frame.data(); }

    /* Captures/updates internal top-down BGRA frame (src_w x src_h). Holds last valid frame on transient errors. */
    bool capture_inplace() {
        if (using_dxgi) {
            if (capture_dxgi()) return true;
            /* Attempt one DXGI re-acquire (e.g. after a fullscreen mode switch) */
            cleanup_dxgi();
            if (init_dxgi() && capture_dxgi()) return true;
            /* Seamless fallback to GDI */
            cleanup_dxgi();
            using_dxgi = false;
            if (!gdi_ready) init_gdi();
        }
        return capture_gdi();
    }

    ~ScreenCapturer() {
        cleanup_dxgi();
        cleanup_gdi();
    }

private:
    ID3D11Device *dev = nullptr;
    ID3D11DeviceContext *ctx = nullptr;
    IDXGIOutputDuplication *dupl = nullptr;
    ID3D11Texture2D *staging = nullptr;

    HDC hdc_screen = nullptr;
    HDC hdc_mem = nullptr;
    HBITMAP hbmp = nullptr;
    void *dib_bits = nullptr;
    bool gdi_ready = false;

    std::vector<uint8_t> bgra_frame;

    bool init_dxgi() {
        D3D_FEATURE_LEVEL fl;
        HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0,
                                       nullptr, 0, D3D11_SDK_VERSION, &dev, &fl, &ctx);
        if (FAILED(hr)) return false;

        IDXGIDevice *dxgi_dev = nullptr;
        hr = dev->QueryInterface(__uuidof(IDXGIDevice), (void **)&dxgi_dev);
        if (FAILED(hr)) return false;

        IDXGIAdapter *adapter = nullptr;
        hr = dxgi_dev->GetParent(__uuidof(IDXGIAdapter), (void **)&adapter);
        dxgi_dev->Release();
        if (FAILED(hr)) return false;

        IDXGIOutput *output = nullptr;
        hr = adapter->EnumOutputs(0, &output);
        adapter->Release();
        if (FAILED(hr)) return false;

        IDXGIOutput1 *output1 = nullptr;
        hr = output->QueryInterface(__uuidof(IDXGIOutput1), (void **)&output1);
        output->Release();
        if (FAILED(hr)) return false;

        hr = output1->DuplicateOutput(dev, &dupl);
        output1->Release();
        if (FAILED(hr)) return false;

        DXGI_OUTDUPL_DESC ddesc;
        dupl->GetDesc(&ddesc);
        src_w = (int)ddesc.ModeDesc.Width;
        src_h = (int)ddesc.ModeDesc.Height;
        bgra_frame.resize((size_t)src_w * src_h * 4);

        D3D11_TEXTURE2D_DESC td = {};
        td.Width = (UINT)src_w;
        td.Height = (UINT)src_h;
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_STAGING;
        td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        hr = dev->CreateTexture2D(&td, nullptr, &staging);
        return SUCCEEDED(hr);
    }

    bool capture_dxgi() {
        DXGI_OUTDUPL_FRAME_INFO info = {};
        IDXGIResource *res = nullptr;
        /* Non-blocking acquire (0ms timeout) so 60 FPS pacing never stalls waiting for desktop dirties */
        HRESULT hr = dupl->AcquireNextFrame(0, &info, &res);
        if (hr == DXGI_ERROR_WAIT_TIMEOUT) {
            /* No desktop update since last frame: reuse existing buffer immediately */
            return true;
        }
        if (FAILED(hr)) return false;

        ID3D11Texture2D *tex = nullptr;
        hr = res->QueryInterface(__uuidof(ID3D11Texture2D), (void **)&tex);
        res->Release();
        if (SUCCEEDED(hr)) {
            ctx->CopyResource(staging, tex);
            tex->Release();

            D3D11_MAPPED_SUBRESOURCE map = {};
            if (SUCCEEDED(ctx->Map(staging, 0, D3D11_MAP_READ, 0, &map))) {
                const uint8_t *src = (const uint8_t *)map.pData;
                uint8_t *dst = bgra_frame.data();
                size_t row_bytes = (size_t)src_w * 4;
                for (int y = 0; y < src_h; y++) {
                    memcpy(dst + (size_t)y * row_bytes, src + (size_t)y * map.RowPitch, row_bytes);
                }
                ctx->Unmap(staging, 0);
            }
        }
        dupl->ReleaseFrame();
        return true;
    }

    void cleanup_dxgi() {
        if (staging) { staging->Release(); staging = nullptr; }
        if (dupl) { dupl->Release(); dupl = nullptr; }
        if (ctx) { ctx->Release(); ctx = nullptr; }
        if (dev) { dev->Release(); dev = nullptr; }
    }

    bool init_gdi() {
        hdc_screen = GetDC(nullptr);
        if (!hdc_screen) return false;
        hdc_mem = CreateCompatibleDC(hdc_screen);
        BITMAPINFO bmi = {};
        bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bmi.bmiHeader.biWidth = src_w;
        bmi.bmiHeader.biHeight = -src_h; /* top-down */
        bmi.bmiHeader.biPlanes = 1;
        bmi.bmiHeader.biBitCount = 32;
        bmi.bmiHeader.biCompression = BI_RGB;
        hbmp = CreateDIBSection(hdc_screen, &bmi, DIB_RGB_COLORS, &dib_bits, nullptr, 0);
        if (!hbmp || !dib_bits) return false;
        SelectObject(hdc_mem, hbmp);
        gdi_ready = true;
        return true;
    }

    bool capture_gdi() {
        if (!gdi_ready) return false;
        if (!BitBlt(hdc_mem, 0, 0, src_w, src_h, hdc_screen, 0, 0, SRCCOPY))
            return false;
        memcpy(bgra_frame.data(), dib_bits, (size_t)src_w * src_h * 4);
        return true;
    }

    void cleanup_gdi() {
        if (hbmp) { DeleteObject(hbmp); hbmp = nullptr; }
        if (hdc_mem) { DeleteDC(hdc_mem); hdc_mem = nullptr; }
        if (hdc_screen) { ReleaseDC(nullptr, hdc_screen); hdc_screen = nullptr; }
        gdi_ready = false;
    }
};

/* --- Ultra-fast BGRA (optional crop) -> NV12 (BT.709), zero inner-loop divisions + 2-thread split --- */
static void bgra_crop_to_nv12_slice(const uint8_t *src, int sw, int sh,
                                    int rx, int ry, int rw, int rh,
                                    uint8_t *y_plane, uint8_t *uv_plane,
                                    int dw, int dx0, int dy0, int dvw, int dvh,
                                    int y_start, int y_end, int g_fix, bool fast_1to1) {
    if (fast_1to1) {
        for (int y = y_start; y < y_end; y += 2) {
            const uint8_t *r0 = src + (size_t)y * sw * 4;
            const uint8_t *r1 = src + (size_t)(y + 1) * sw * 4;
            uint8_t *yd0 = y_plane + (size_t)y * dw;
            uint8_t *yd1 = y_plane + (size_t)(y + 1) * dw;
            uint8_t *uvd = uv_plane + (size_t)(y >> 1) * dw;
            for (int x = 0; x < dw; x += 2) {
                int x0 = x * 4, x1 = x0 + 4;
                int b00 = r0[x0], g00 = r0[x0 + 1], rr00 = r0[x0 + 2];
                int b01 = r0[x1], g01 = r0[x1 + 1], rr01 = r0[x1 + 2];
                int b10 = r1[x0], g10 = r1[x0 + 1], rr10 = r1[x0 + 2];
                int b11 = r1[x1], g11 = r1[x1 + 1], rr11 = r1[x1 + 2];

                yd0[x]     = (uint8_t)(((47 * rr00 + 157 * g00 + 16 * b00 + 128) >> 8) + 16);
                yd0[x + 1] = (uint8_t)(((47 * rr01 + 157 * g01 + 16 * b01 + 128) >> 8) + 16);
                yd1[x]     = (uint8_t)(((47 * rr10 + 157 * g10 + 16 * b10 + 128) >> 8) + 16);
                yd1[x + 1] = (uint8_t)(((47 * rr11 + 157 * g11 + 16 * b11 + 128) >> 8) + 16);

                int b = (b00 + b01 + b10 + b11 + 2) >> 2;
                int g = (g00 + g01 + g10 + g11 + 2) >> 2;
                int r = (rr00 + rr01 + rr10 + rr11 + 2) >> 2;
                uvd[x]     = (uint8_t)(((-26 * r - 87 * g + 112 * b + 128) >> 8) + 128);
                uvd[x + 1] = (uint8_t)(((112 * r - 102 * g - 10 * b + 128) >> 8) + 128);
            }
        }
        return;
    }

    const uint32_t step_x = (uint32_t)(((uint64_t)rw << 16) / (uint32_t)dvw);
    const uint32_t step_y = (uint32_t)(((uint64_t)rh << 16) / (uint32_t)dvh);
    const int max_sx = sw - 1;
    const int max_sy = sh - 1;

    for (int y = y_start; y < y_end; y += 2) {
        int sy0 = ry + (int)(((uint64_t)y * step_y) >> 16);
        int sy1 = ry + (int)(((uint64_t)(y + 1) * step_y) >> 16);
        if (sy0 > max_sy) sy0 = max_sy;
        if (sy1 > max_sy) sy1 = max_sy;
        const uint8_t *r0 = src + (size_t)sy0 * sw * 4;
        const uint8_t *r1 = src + (size_t)sy1 * sw * 4;
        uint8_t *yd0 = y_plane + (size_t)(dy0 + y) * dw + dx0;
        uint8_t *yd1 = y_plane + (size_t)(dy0 + y + 1) * dw + dx0;
        uint8_t *uvd = uv_plane + (size_t)((dy0 + y) >> 1) * dw + dx0;

        uint32_t sx_fp = 0;
        for (int x = 0; x < dvw; x += 2) {
            int sx0 = rx + (int)(sx_fp >> 16); sx_fp += step_x;
            int sx1 = rx + (int)(sx_fp >> 16); sx_fp += step_x;
            if (sx0 > max_sx) sx0 = max_sx;
            if (sx1 > max_sx) sx1 = max_sx;
            int p0 = sx0 * 4, p1 = sx1 * 4;

            int b00 = (r0[p0] * g_fix) >> 8, g00 = (r0[p0 + 1] * g_fix) >> 8, rr00 = (r0[p0 + 2] * g_fix) >> 8;
            int b01 = (r0[p1] * g_fix) >> 8, g01 = (r0[p1 + 1] * g_fix) >> 8, rr01 = (r0[p1 + 2] * g_fix) >> 8;
            int b10 = (r1[p0] * g_fix) >> 8, g10 = (r1[p0 + 1] * g_fix) >> 8, rr10 = (r1[p0 + 2] * g_fix) >> 8;
            int b11 = (r1[p1] * g_fix) >> 8, g11 = (r1[p1 + 1] * g_fix) >> 8, rr11 = (r1[p1 + 2] * g_fix) >> 8;

            yd0[x]     = (uint8_t)(((47 * rr00 + 157 * g00 + 16 * b00 + 128) >> 8) + 16);
            yd0[x + 1] = (uint8_t)(((47 * rr01 + 157 * g01 + 16 * b01 + 128) >> 8) + 16);
            yd1[x]     = (uint8_t)(((47 * rr10 + 157 * g10 + 16 * b10 + 128) >> 8) + 16);
            yd1[x + 1] = (uint8_t)(((47 * rr11 + 157 * g11 + 16 * b11 + 128) >> 8) + 16);

            int b = (b00 + b01 + b10 + b11 + 2) >> 2;
            int g = (g00 + g01 + g10 + g11 + 2) >> 2;
            int r = (rr00 + rr01 + rr10 + rr11 + 2) >> 2;
            uvd[x]     = (uint8_t)(((-26 * r - 87 * g + 112 * b + 128) >> 8) + 128);
            uvd[x + 1] = (uint8_t)(((112 * r - 102 * g - 10 * b + 128) >> 8) + 128);
        }
    }
}

static void bgra_crop_to_nv12(const uint8_t *src, int sw, int sh,
                              int rx, int ry, int rw, int rh,
                              uint8_t *dst_nv12, int dw, int dh,
                              float gain) {
    uint8_t *y_plane = dst_nv12;
    uint8_t *uv_plane = dst_nv12 + (size_t)dw * dh;
    const int g_fix = (int)std::lround(gain * 256.0f);
    const bool fast_1to1 = (rx == 0 && ry == 0 && rw == sw && rh == sh && sw == dw && sh == dh && g_fix >= 256);

    int dvw = dw, dvh = dh, dx0 = 0, dy0 = 0;
    if (!fast_1to1) {
        if ((int64_t)rw * dh > (int64_t)dw * rh) {
            dvw = dw;
            dvh = (int)((int64_t)dw * rh / rw);
        } else if ((int64_t)rw * dh < (int64_t)dw * rh) {
            dvh = dh;
            dvw = (int)((int64_t)dh * rw / rh);
        }
        dvw = (dvw & ~1); if (dvw < 2) dvw = 2; if (dvw > dw) dvw = dw;
        dvh = (dvh & ~1); if (dvh < 2) dvh = 2; if (dvh > dh) dvh = dh;
        dx0 = ((dw - dvw) / 2) & ~1;
        dy0 = ((dh - dvh) / 2) & ~1;

        if (dvw != dw || dvh != dh) {
            memset(y_plane, 16, (size_t)dw * dh);
            memset(uv_plane, 128, (size_t)dw * dh / 2);
        }
    }

    if (dvw * dvh >= 2560 * 1440 && dvh >= 8) {
        /* Parallel 4-slice conversion for 2K/4K on multi-core CPUs */
        int q1 = (dvh / 4) & ~1;
        int q2 = (dvh / 2) & ~1;
        int q3 = ((dvh * 3) / 4) & ~1;
        std::thread t1([&]() { bgra_crop_to_nv12_slice(src, sw, sh, rx, ry, rw, rh, y_plane, uv_plane, dw, dx0, dy0, dvw, dvh, q1, q2, g_fix, fast_1to1); });
        std::thread t2([&]() { bgra_crop_to_nv12_slice(src, sw, sh, rx, ry, rw, rh, y_plane, uv_plane, dw, dx0, dy0, dvw, dvh, q2, q3, g_fix, fast_1to1); });
        std::thread t3([&]() { bgra_crop_to_nv12_slice(src, sw, sh, rx, ry, rw, rh, y_plane, uv_plane, dw, dx0, dy0, dvw, dvh, q3, dvh, g_fix, fast_1to1); });
        bgra_crop_to_nv12_slice(src, sw, sh, rx, ry, rw, rh, y_plane, uv_plane, dw, dx0, dy0, dvw, dvh, 0, q1, g_fix, fast_1to1);
        t1.join(); t2.join(); t3.join();
    } else if (dvw * dvh >= 1280 * 720 && dvh >= 4) {
        /* Parallel top/bottom conversion on 2 cores */
        int mid = (dvh / 2) & ~1;
        std::thread t_bot([&]() {
            bgra_crop_to_nv12_slice(src, sw, sh, rx, ry, rw, rh,
                                    y_plane, uv_plane, dw, dx0, dy0, dvw, dvh,
                                    mid, dvh, g_fix, fast_1to1);
        });
        bgra_crop_to_nv12_slice(src, sw, sh, rx, ry, rw, rh,
                                y_plane, uv_plane, dw, dx0, dy0, dvw, dvh,
                                0, mid, g_fix, fast_1to1);
        t_bot.join();
    } else {
        bgra_crop_to_nv12_slice(src, sw, sh, rx, ry, rw, rh,
                                y_plane, uv_plane, dw, dx0, dy0, dvw, dvh,
                                0, dvh, g_fix, fast_1to1);
    }
}

/* --- Windows Media Foundation MP4 Sink Writer (Hardware H.264 + automatic SW fallback + AAC) --- */
class Mp4Writer {
public:
    DWORD video_stream = 0;
    DWORD audio_stream = 0;
    bool has_audio = false;
    bool using_hw_encoder = false;
    std::mutex mtx;

    bool open(const std::string &path, int w, int h, int fps, int v_bitrate,
              bool enable_audio, UINT32 audio_sr, UINT32 audio_br, bool high_quality_offline = false) {
        /* Try GPU hardware H.264 encoder first (Intel QSV / NVENC / AMD AMF) */
        if (open_internal(path, w, h, fps, v_bitrate, enable_audio, audio_sr, audio_br, true, high_quality_offline)) {
            using_hw_encoder = true;
            return true;
        }
        /* Clean fallback to built-in Windows software H.264 encoder */
        close_abort();
        using_hw_encoder = false;
        return open_internal(path, w, h, fps, v_bitrate, enable_audio, audio_sr, audio_br, false, high_quality_offline);
    }

private:
    void close_abort() {
        if (writer) {
            writer->Release();
            writer = nullptr;
        }
        has_audio = false;
    }

    bool open_internal(const std::string &path, int w, int h, int fps, int v_bitrate,
                       bool enable_audio, UINT32 audio_sr, UINT32 audio_br, bool try_hw, bool high_quality_offline) {
        std::wstring wpath = utf8_to_wide(path);

        IMFAttributes *attrs = nullptr;
        MFCreateAttributes(&attrs, 3);
        attrs->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, try_hw ? TRUE : FALSE);
        attrs->SetUINT32(MF_SINK_WRITER_DISABLE_THROTTLING, TRUE);
        attrs->SetUINT32(MF_LOW_LATENCY, high_quality_offline ? FALSE : TRUE);

        HRESULT hr = MFCreateSinkWriterFromURL(wpath.c_str(), nullptr, attrs, &writer);
        attrs->Release();
        if (FAILED(hr)) {
            if (!try_hw) fprintf(stderr, "Error creating MP4 SinkWriter (0x%08lX)\n", (unsigned long)hr);
            return false;
        }

        /* Video Output: H.264 */
        IMFMediaType *vout = nullptr;
        MFCreateMediaType(&vout);
        vout->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        vout->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
        vout->SetUINT32(MF_MT_AVG_BITRATE, (UINT32)v_bitrate);
        vout->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        UINT32 h264_prof = (v_bitrate >= 20000000 || w > 1920 || h > 1080 || fps > 60)
                           ? eAVEncH264VProfile_High
                           : eAVEncH264VProfile_Main;
        vout->SetUINT32(MF_MT_MPEG2_PROFILE, h264_prof);
        MFSetAttributeSize(vout, MF_MT_FRAME_SIZE, (UINT32)w, (UINT32)h);
        MFSetAttributeRatio(vout, MF_MT_FRAME_RATE, (UINT32)fps, 1);
        MFSetAttributeRatio(vout, MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
        hr = writer->AddStream(vout, &video_stream);
        vout->Release();
        if (FAILED(hr)) {
            if (!try_hw) fprintf(stderr, "Error configuring H.264 video stream (0x%08lX)\n", (unsigned long)hr);
            return false;
        }

        /* Video Input: NV12 */
        IMFMediaType *vin = nullptr;
        MFCreateMediaType(&vin);
        vin->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        vin->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
        vin->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        vin->SetUINT32(MF_MT_DEFAULT_STRIDE, (UINT32)w);
        MFSetAttributeSize(vin, MF_MT_FRAME_SIZE, (UINT32)w, (UINT32)h);
        MFSetAttributeRatio(vin, MF_MT_FRAME_RATE, (UINT32)fps, 1);
        MFSetAttributeRatio(vin, MF_MT_PIXEL_ASPECT_RATIO, 1, 1);

        /* Tune encoder: max quality in Offline Mode, fast low-latency in Real-Time Mode */
        IMFAttributes *enc_params = nullptr;
        MFCreateAttributes(&enc_params, 2);
        enc_params->SetUINT32(CODECAPI_AVEncCommonLowLatency, high_quality_offline ? FALSE : TRUE);
        enc_params->SetUINT32(CODECAPI_AVEncCommonQualityVsSpeed, high_quality_offline ? 85 : 35);
        hr = writer->SetInputMediaType(video_stream, vin, enc_params);
        enc_params->Release();
        if (FAILED(hr)) {
            /* Retry without optional encoder attributes */
            hr = writer->SetInputMediaType(video_stream, vin, nullptr);
        }
        vin->Release();
        if (FAILED(hr)) {
            if (!try_hw) fprintf(stderr, "Error configuring NV12 video input (0x%08lX)\n", (unsigned long)hr);
            return false;
        }

        /* Audio Output: AAC stereo 44100/48000 Hz */
        if (enable_audio) {
            IMFMediaType *aout = nullptr;
            MFCreateMediaType(&aout);
            aout->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
            aout->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_AAC);
            aout->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
            aout->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, audio_sr);
            aout->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, 2);
            aout->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, audio_br / 8);
            hr = writer->AddStream(aout, &audio_stream);
            aout->Release();

            if (SUCCEEDED(hr)) {
                IMFMediaType *ain = nullptr;
                MFCreateMediaType(&ain);
                ain->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
                ain->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM);
                ain->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
                ain->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, audio_sr);
                ain->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, 2);
                ain->SetUINT32(MF_MT_AUDIO_BLOCK_ALIGNMENT, 4);
                ain->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, audio_sr * 4);
                hr = writer->SetInputMediaType(audio_stream, ain, nullptr);
                ain->Release();
                if (SUCCEEDED(hr)) has_audio = true;
            }
            if (!has_audio && !try_hw) {
                fprintf(stderr, "Warning: failed to initialize AAC encoder (0x%08lX), recording video only.\n", (unsigned long)hr);
            }
        }

        hr = writer->BeginWriting();
        if (FAILED(hr)) {
            if (!try_hw) fprintf(stderr, "Error starting MP4 writer (0x%08lX)\n", (unsigned long)hr);
            return false;
        }
        return true;
    }

public:

    bool write_video_nv12(const uint8_t *nv12, size_t bytes, LONGLONG ts_100ns, LONGLONG dur_100ns) {
        IMFMediaBuffer *buf = nullptr;
        if (FAILED(MFCreateMemoryBuffer((DWORD)bytes, &buf))) return false;
        BYTE *ptr = nullptr;
        if (SUCCEEDED(buf->Lock(&ptr, nullptr, nullptr))) {
            memcpy(ptr, nv12, bytes);
            buf->Unlock();
            buf->SetCurrentLength((DWORD)bytes);
        }
        IMFSample *sample = nullptr;
        MFCreateSample(&sample);
        sample->AddBuffer(buf);
        sample->SetSampleTime(ts_100ns);
        sample->SetSampleDuration(dur_100ns);
        buf->Release();

        std::lock_guard<std::mutex> lk(mtx);
        HRESULT hr = writer->WriteSample(video_stream, sample);
        sample->Release();
        return SUCCEEDED(hr);
    }

    bool write_audio_pcm16(const int16_t *pcm, size_t frames, UINT32 sr, LONGLONG ts_100ns) {
        if (!has_audio || frames == 0) return true;
        DWORD bytes = (DWORD)(frames * 4);
        IMFMediaBuffer *buf = nullptr;
        if (FAILED(MFCreateMemoryBuffer(bytes, &buf))) return false;
        BYTE *ptr = nullptr;
        if (SUCCEEDED(buf->Lock(&ptr, nullptr, nullptr))) {
            memcpy(ptr, pcm, bytes);
            buf->Unlock();
            buf->SetCurrentLength(bytes);
        }
        IMFSample *sample = nullptr;
        MFCreateSample(&sample);
        sample->AddBuffer(buf);
        sample->SetSampleTime(ts_100ns);
        LONGLONG dur = (LONGLONG)((double)frames * 10000000.0 / (double)sr);
        sample->SetSampleDuration(dur);
        buf->Release();

        std::lock_guard<std::mutex> lk(mtx);
        HRESULT hr = writer->WriteSample(audio_stream, sample);
        sample->Release();
        return SUCCEEDED(hr);
    }

    bool close() {
        if (!writer) return true;
        std::lock_guard<std::mutex> lk(mtx);
        HRESULT hr = writer->Finalize();
        if (FAILED(hr)) fprintf(stderr, "Error finalizing MP4 file (0x%08lX)\n", (unsigned long)hr);
        writer->Release();
        writer = nullptr;
        return SUCCEEDED(hr);
    }

    ~Mp4Writer() { close(); }

private:
    IMFSinkWriter *writer = nullptr;
};

/* --- Asynchronous Video Encode Queue (decouples capture pacing from H.264 encoding) --- */
class AsyncVideoQueue {
public:
    struct Item {
        std::vector<uint8_t> *buf = nullptr;
        LONGLONG ts = 0;
        LONGLONG dur = 0;
    };

    std::atomic<uint64_t> encoded_frames{0};
    std::atomic<uint64_t> dropped_frames{0};

    void start(Mp4Writer *w, size_t nv12_bytes, int pool_size = 6) {
        writer = w;
        pool.resize(pool_size);
        for (int i = 0; i < pool_size; i++) {
            pool[i].resize(nv12_bytes);
            free_list.push_back(&pool[i]);
        }
        done = false;
        worker = std::thread([this]() {
            CoInitializeEx(nullptr, COINIT_MULTITHREADED);
            for (;;) {
                Item it;
                {
                    std::unique_lock<std::mutex> lk(mtx);
                    cv.wait(lk, [this]() { return done || !ready_q.empty(); });
                    if (ready_q.empty()) {
                        if (done) break;
                        continue;
                    }
                    it = ready_q.front();
                    ready_q.pop_front();
                }
                if (writer->write_video_nv12(it.buf->data(), it.buf->size(), it.ts, it.dur)) {
                    encoded_frames.fetch_add(1, std::memory_order_relaxed);
                }
                {
                    std::lock_guard<std::mutex> lk(mtx);
                    free_list.push_back(it.buf);
                }
            }
            CoUninitialize();
        });
    }

    std::vector<uint8_t> *acquire_buffer() {
        std::lock_guard<std::mutex> lk(mtx);
        if (free_list.empty()) {
            dropped_frames.fetch_add(1, std::memory_order_relaxed);
            return nullptr;
        }
        auto *b = free_list.back();
        free_list.pop_back();
        return b;
    }

    void submit(std::vector<uint8_t> *b, LONGLONG ts, LONGLONG dur) {
        {
            std::lock_guard<std::mutex> lk(mtx);
            ready_q.push_back({b, ts, dur});
        }
        cv.notify_one();
    }

    void finish() {
        {
            std::lock_guard<std::mutex> lk(mtx);
            done = true;
        }
        cv.notify_all();
        if (worker.joinable()) worker.join();
    }

    ~AsyncVideoQueue() { finish(); }

private:
    Mp4Writer *writer = nullptr;
    std::vector<std::vector<uint8_t>> pool;
    std::vector<std::vector<uint8_t> *> free_list;
    std::deque<Item> ready_q;
    std::mutex mtx;
    std::condition_variable cv;
    std::thread worker;
    bool done = false;
};

/* --- System Audio Capture via WASAPI Loopback --- */
class WasapiLoopback {
public:
    UINT32 sample_rate = 48000;
    WORD channels = 2;
    bool is_float = true;
    WORD bits_per_sample = 32;
    bool ready = false;

    bool init() {
        IMMDeviceEnumerator *en = nullptr;
        HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                      __uuidof(IMMDeviceEnumerator), (void **)&en);
        if (FAILED(hr)) return false;

        hr = en->GetDefaultAudioEndpoint(eRender, eConsole, &device);
        en->Release();
        if (FAILED(hr)) return false;

        hr = device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, (void **)&client);
        if (FAILED(hr)) return false;

        hr = client->GetMixFormat(&wf);
        if (FAILED(hr) || !wf) return false;

        sample_rate = wf->nSamplesPerSec;
        channels = wf->nChannels;
        bits_per_sample = wf->wBitsPerSample;
        if (wf->wFormatTag == WAVE_FORMAT_IEEE_FLOAT) {
            is_float = true;
        } else if (wf->wFormatTag == WAVE_FORMAT_EXTENSIBLE) {
            auto *wfe = (WAVEFORMATEXTENSIBLE *)wf;
            is_float = (IsEqualGUID(wfe->SubFormat, KSDATAFORMAT_SUBTYPE_IEEE_FLOAT) != 0);
        } else {
            is_float = false;
        }

        /* Windows Media Foundation AAC encoder supports 44100 Hz and 48000 Hz */
        if (sample_rate != 44100 && sample_rate != 48000) {
            fprintf(stderr, "Warning: system sample rate %u Hz is not supported by AAC, disabling audio.\n", sample_rate);
            return false;
        }

        hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_LOOPBACK,
                                10000000 /* 1s buffer */, 0, wf, nullptr);
        if (FAILED(hr)) return false;

        hr = client->GetService(__uuidof(IAudioCaptureClient), (void **)&capture);
        if (FAILED(hr)) return false;

        ready = true;
        return true;
    }

    void start_thread(Mp4Writer *writer, std::atomic<double> *t0_ptr,
                      std::atomic<bool> *recording_started,
                      std::atomic<bool> *audio_activity_flag,
                      std::atomic<bool> *stop_flag,
                      double fixed_dur_sec, bool fade_out, double fade_len_sec) {
        if (!ready) return;
        client->Start();
        worker = std::thread([=]() {
            CoInitializeEx(nullptr, COINIT_MULTITHREADED);
            std::vector<int16_t> pcm_out;
            uint64_t samples_written = 0;

            while (!stop_flag->load()) {
                bool is_rec = recording_started->load();
                double t0 = t0_ptr->load();
                double elapsed = is_rec ? (now_sec() - t0) : 0.0;
                if (is_rec && fixed_dur_sec > 0.0 && elapsed >= fixed_dur_sec) break;

                UINT32 pkt_len = 0;
                if (FAILED(capture->GetNextPacketSize(&pkt_len))) break;

                if (pkt_len == 0) {
                    if (is_rec) {
                        /* Feed synchronized silence while the audio endpoint is idle */
                        uint64_t target_samples = (uint64_t)(elapsed * (double)sample_rate);
                        if (target_samples > samples_written + (sample_rate / 25)) {
                            uint64_t gap = target_samples - samples_written;
                            if (gap > sample_rate / 10) gap = sample_rate / 10;
                            pcm_out.assign((size_t)gap * 2, 0);
                            LONGLONG ts = (LONGLONG)((double)samples_written * 10000000.0 / (double)sample_rate);
                            writer->write_audio_pcm16(pcm_out.data(), (size_t)gap, sample_rate, ts);
                            samples_written += gap;
                        }
                    }
                    Sleep(5);
                    continue;
                }

                while (pkt_len > 0) {
                    BYTE *data = nullptr;
                    UINT32 num_frames = 0;
                    DWORD flags = 0;
                    if (FAILED(capture->GetBuffer(&data, &num_frames, &flags, nullptr, nullptr)))
                        break;

                    float peak = 0.0f;
                    pcm_out.resize((size_t)num_frames * 2);
                    if (flags & AUDCLNT_BUFFERFLAGS_SILENT) {
                        memset(pcm_out.data(), 0, (size_t)num_frames * 4);
                    } else if (is_float && bits_per_sample == 32) {
                        const float *f = (const float *)data;
                        for (UINT32 i = 0; i < num_frames; i++) {
                            float l = f[i * channels + 0];
                            float r = (channels > 1) ? f[i * channels + 1] : l;
                            float al = fabsf(l), ar = fabsf(r);
                            if (al > peak) peak = al;
                            if (ar > peak) peak = ar;
                            if (l > 1.0f) l = 1.0f; else if (l < -1.0f) l = -1.0f;
                            if (r > 1.0f) r = 1.0f; else if (r < -1.0f) r = -1.0f;
                            pcm_out[i * 2 + 0] = (int16_t)std::lround(l * 32767.0f);
                            pcm_out[i * 2 + 1] = (int16_t)std::lround(r * 32767.0f);
                        }
                    } else if (!is_float && bits_per_sample == 16) {
                        const int16_t *s = (const int16_t *)data;
                        for (UINT32 i = 0; i < num_frames; i++) {
                            int16_t l = s[i * channels + 0];
                            int16_t r = (channels > 1) ? s[i * channels + 1] : l;
                            float al = fabsf((float)l) / 32768.0f;
                            float ar = fabsf((float)r) / 32768.0f;
                            if (al > peak) peak = al;
                            if (ar > peak) peak = ar;
                            pcm_out[i * 2 + 0] = l;
                            pcm_out[i * 2 + 1] = r;
                        }
                    } else {
                        memset(pcm_out.data(), 0, (size_t)num_frames * 4);
                    }

                    /* Audible threshold (~ -54 dBFS) triggers immediate recording even on black audio intros */
                    if (peak > 0.002f) {
                        audio_activity_flag->store(true);
                    }

                    /* Re-check recording state: if this very packet triggered audio start, write it immediately! */
                    if (!is_rec && audio_activity_flag->load()) {
                        double expected_t0 = 0.0;
                        double now = now_sec();
                        if (t0_ptr->compare_exchange_strong(expected_t0, now)) {
                            recording_started->store(true);
                        }
                        is_rec = recording_started->load();
                    }

                    if (is_rec) {
                        /* Apply smooth audio fade-out over the final fade_len_sec when duration is fixed */
                        if (fade_out && fixed_dur_sec > 0.0 && fade_len_sec > 0.0) {
                            double fade_start = fixed_dur_sec - fade_len_sec;
                            for (UINT32 i = 0; i < num_frames; i++) {
                                double st = (double)(samples_written + i) / (double)sample_rate;
                                if (st >= fade_start) {
                                    float g = (float)((fixed_dur_sec - st) / fade_len_sec);
                                    if (g < 0.0f) g = 0.0f; else if (g > 1.0f) g = 1.0f;
                                    pcm_out[i * 2 + 0] = (int16_t)std::lround(pcm_out[i * 2 + 0] * g);
                                    pcm_out[i * 2 + 1] = (int16_t)std::lround(pcm_out[i * 2 + 1] * g);
                                }
                            }
                        }

                        LONGLONG ts = (LONGLONG)((double)samples_written * 10000000.0 / (double)sample_rate);
                        writer->write_audio_pcm16(pcm_out.data(), num_frames, sample_rate, ts);
                        samples_written += num_frames;
                    }

                    capture->ReleaseBuffer(num_frames);
                    if (FAILED(capture->GetNextPacketSize(&pkt_len))) break;
                }
            }
            client->Stop();
            CoUninitialize();
        });
    }

    void join() {
        if (worker.joinable()) worker.join();
    }

    ~WasapiLoopback() {
        join();
        if (capture) capture->Release();
        if (wf) CoTaskMemFree(wf);
        if (client) client->Release();
        if (device) device->Release();
    }

private:
    IMMDevice *device = nullptr;
    IAudioClient *client = nullptr;
    IAudioCaptureClient *capture = nullptr;
    WAVEFORMATEX *wf = nullptr;
    std::thread worker;
};

/* --- Ties the target process lifetime to ExeReel: if ExeReel exits or is closed, the target is killed too --- */
static HANDLE g_target_job = NULL;

static void bind_target_to_job(HANDLE hProcess) {
    if (!g_target_job) {
        g_target_job = CreateJobObjectA(NULL, NULL);
        if (g_target_job) {
            JOBOBJECT_EXTENDED_LIMIT_INFORMATION li = {};
            li.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
            SetInformationJobObject(g_target_job, JobObjectExtendedLimitInformation, &li, sizeof(li));
        }
    }
    if (g_target_job && hProcess) AssignProcessToJobObject(g_target_job, hProcess);
}

/* --- Helpers for Frame-Exact Offline Capture (PE arch check, embedded RCDATA extraction, IPC pipe) --- */
static int detect_pe_bits(const std::string &exe_path) {
    FILE *f = fopen(exe_path.c_str(), "rb");
    if (!f) return 0;
    IMAGE_DOS_HEADER dos = {};
    if (fread(&dos, 1, sizeof(dos), f) != sizeof(dos) || dos.e_magic != IMAGE_DOS_SIGNATURE) {
        fclose(f);
        return 0;
    }
    if (fseek(f, dos.e_lfanew, SEEK_SET) != 0) { fclose(f); return 0; }
    DWORD sig = 0;
    IMAGE_FILE_HEADER fh = {};
    if (fread(&sig, 1, 4, f) != 4 || sig != IMAGE_NT_SIGNATURE || fread(&fh, 1, sizeof(fh), f) != sizeof(fh)) {
        fclose(f);
        return 0;
    }
    fclose(f);
    if (fh.Machine == IMAGE_FILE_MACHINE_AMD64) return 64;
    if (fh.Machine == IMAGE_FILE_MACHINE_I386)  return 32;
    return 0;
}

static bool extract_rcdata(int res_id, const std::string &out_path) {
    HRSRC hr = FindResourceA(NULL, MAKEINTRESOURCEA(res_id), RT_RCDATA);
    if (!hr) return false;
    HGLOBAL hg = LoadResource(NULL, hr);
    if (!hg) return false;
    DWORD sz = SizeofResource(NULL, hr);
    const void *ptr = LockResource(hg);
    if (!ptr || sz == 0) return false;
    FILE *f = fopen(out_path.c_str(), "wb");
    if (!f) return false;
    bool ok = (fwrite(ptr, 1, sz, f) == sz);
    fclose(f);
    return ok;
}

static bool pipe_read_all(HANDLE h, void *dst, size_t len) {
    uint8_t *p = (uint8_t *)dst;
    while (len > 0) {
        DWORD chunk = (len > 0x1000000u) ? 0x1000000u : (DWORD)len;
        DWORD rd = 0;
        if (!ReadFile(h, p, chunk, &rd, NULL) || rd == 0) return false;
        p += rd;
        len -= rd;
    }
    return true;
}

static bool inject_dll_64(HANDLE hProc, const std::string &dll_path) {
    size_t len = dll_path.size() + 1;
    void *rmem = VirtualAllocEx(hProc, NULL, len, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!rmem) return false;
    if (!WriteProcessMemory(hProc, rmem, dll_path.c_str(), len, NULL)) {
        VirtualFreeEx(hProc, rmem, 0, MEM_RELEASE);
        return false;
    }
    HMODULE hk32 = GetModuleHandleA("kernel32.dll");
    auto pLoad = (LPTHREAD_START_ROUTINE)GetProcAddress(hk32, "LoadLibraryA");
    HANDLE ht = CreateRemoteThread(hProc, NULL, 0, pLoad, rmem, 0, NULL);
    if (!ht) {
        VirtualFreeEx(hProc, rmem, 0, MEM_RELEASE);
        return false;
    }
    WaitForSingleObject(ht, 15000);
    CloseHandle(ht);
    VirtualFreeEx(hProc, rmem, 0, MEM_RELEASE);
    return true;
}

static bool inject_dll_32(const std::string &inject32_exe, DWORD pid, const std::string &dll_path) {
    std::string cmd = "\"" + inject32_exe + "\" " + std::to_string(pid) + " \"" + dll_path + "\"";
    std::vector<char> buf(cmd.begin(), cmd.end());
    buf.push_back('\0');
    STARTUPINFOA si = {};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi = {};
    if (!CreateProcessA(NULL, buf.data(), NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi))
        return false;
    WaitForSingleObject(pi.hProcess, 15000);
    DWORD rc = 1;
    GetExitCodeProcess(pi.hProcess, &rc);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    return (rc == 0);
}

static void write_live_preview_bmp(const std::string &out_mp4, const uint8_t *bgra,
                                   int sw, int sh, int rx, int ry, int rw, int rh) {
    if (!bgra || sw <= 0 || sh <= 0 || rw <= 1 || rh <= 1) return;
    if (rx < 0) rx = 0;
    if (ry < 0) ry = 0;
    if (rx + rw > sw) rw = sw - rx;
    if (ry + rh > sh) rh = sh - ry;
    if (rw <= 1 || rh <= 1) return;

    int dw = 480;
    int dh = (int)((double)rh * (double)dw / (double)rw);
    if (dh < 2) dh = 2;

    size_t sl = out_mp4.find_last_of("\\/");
    std::string dir = (sl != std::string::npos) ? out_mp4.substr(0, sl + 1) : "";
    std::string bmp_path = dir + "live_preview.bmp";
    std::string tmp_path = dir + "live_preview.bmp.tmp";

    FILE *bf = fopen(tmp_path.c_str(), "wb");
    if (!bf) return;

    uint32_t row_bytes = (uint32_t)(dw * 3);
    uint32_t pad = (4 - (row_bytes % 4)) % 4;
    uint32_t img_sz = (row_bytes + pad) * (uint32_t)dh;
    uint32_t fsz = 54 + img_sz;
    unsigned char hdr[54] = {0};
    hdr[0] = 'B'; hdr[1] = 'M';
    memcpy(hdr + 2, &fsz, 4);
    uint32_t off = 54; memcpy(hdr + 10, &off, 4);
    uint32_t bisz = 40; memcpy(hdr + 14, &bisz, 4);
    int32_t w32 = dw, h32 = -dh;
    memcpy(hdr + 18, &w32, 4);
    memcpy(hdr + 22, &h32, 4);
    uint16_t pl = 1, bpp = 24;
    memcpy(hdr + 26, &pl, 2);
    memcpy(hdr + 28, &bpp, 2);
    memcpy(hdr + 34, &img_sz, 4);
    fwrite(hdr, 1, 54, bf);

    std::vector<unsigned char> row(row_bytes + pad, 0);
    for (int y = 0; y < dh; y++) {
        int sy = ry + (int)((uint64_t)y * (uint64_t)rh / (uint64_t)dh);
        if (sy >= sh) sy = sh - 1;
        const uint8_t *src_row = bgra + (size_t)sy * (size_t)sw * 4;
        for (int x = 0; x < dw; x++) {
            int sx = rx + (int)((uint64_t)x * (uint64_t)rw / (uint64_t)dw);
            if (sx >= sw) sx = sw - 1;
            row[x * 3 + 0] = src_row[sx * 4 + 0];
            row[x * 3 + 1] = src_row[sx * 4 + 1];
            row[x * 3 + 2] = src_row[sx * 4 + 2];
        }
        fwrite(row.data(), 1, row.size(), bf);
    }
    fclose(bf);
    MoveFileExA(tmp_path.c_str(), bmp_path.c_str(), MOVEFILE_REPLACE_EXISTING);
}

static int run_offline_capture(const std::string &target_exe, const std::string &target_args,
                               const std::string &out_mp4, int out_w, int out_h, int fps,
                               int v_bitrate, UINT32 a_bitrate, bool rec_audio,
                               bool skip_black_silent, double fixed_dur, bool kill_on_done,
                               bool fade_out, double fade_len, bool force_res,
                               double expected_dur = 0.0) {
    int bits = detect_pe_bits(target_exe);
    if (bits != 32 && bits != 64) {
        fprintf(stderr, "ERROR: Unsupported or invalid PE executable: %s\n", target_exe.c_str());
        return 1;
    }

    char sys_temp[MAX_PATH];
    GetTempPathA(MAX_PATH, sys_temp);
    std::string prefix = std::string(sys_temp) + "exereel_" + std::to_string(GetCurrentProcessId()) + "_";
    std::string hook_dll = prefix + (bits == 32 ? "hook32.dll" : "hook64.dll");
    std::string inj32_exe = prefix + "inject32.exe";

    if (!extract_rcdata(bits == 32 ? 101 : 102, hook_dll)) {
        fprintf(stderr, "ERROR: Embedded hook DLL resource missing.\n");
        return 1;
    }
    if (bits == 32 && !extract_rcdata(103, inj32_exe)) {
        DeleteFileA(hook_dll.c_str());
        fprintf(stderr, "ERROR: Embedded 32-bit injector resource missing.\n");
        return 1;
    }

    char full_exe[MAX_PATH];
    GetFullPathNameA(target_exe.c_str(), MAX_PATH, full_exe, nullptr);
    std::string exe_dir = dirname_of(full_exe);

    std::string cmdline = "\"" + std::string(full_exe) + "\"";
    if (!target_args.empty()) cmdline += " " + target_args;
    std::vector<char> cmd_buf(cmdline.begin(), cmdline.end());
    cmd_buf.push_back('\0');

    STARTUPINFOA si = {};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi = {};
    if (!CreateProcessA(nullptr, cmd_buf.data(), nullptr, nullptr, FALSE, CREATE_SUSPENDED, nullptr,
                        exe_dir.empty() ? nullptr : exe_dir.c_str(), &si, &pi)) {
        fprintf(stderr, "ERROR: Failed to launch '%s' (Win32 error %lu)\n", full_exe, GetLastError());
        DeleteFileA(hook_dll.c_str());
        if (bits == 32) DeleteFileA(inj32_exe.c_str());
        return 1;
    }
    bind_target_to_job(pi.hProcess);

    char pipe_name[128];
    snprintf(pipe_name, sizeof(pipe_name), "\\\\.\\pipe\\ExeReel_%lu", pi.dwProcessId);
    HANDLE hPipe = CreateNamedPipeA(pipe_name, PIPE_ACCESS_DUPLEX,
                                    PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT,
                                    1, 16 * 1024 * 1024, 16 * 1024 * 1024, 0, NULL);
    if (hPipe == INVALID_HANDLE_VALUE) {
        fprintf(stderr, "ERROR: Failed to create IPC pipe.\n");
        TerminateProcess(pi.hProcess, 1);
        CloseHandle(pi.hProcess); CloseHandle(pi.hThread);
        DeleteFileA(hook_dll.c_str());
        if (bits == 32) DeleteFileA(inj32_exe.c_str());
        return 1;
    }

    /* Connect pipe & send config asynchronously while LoadLibraryA runs DllMain */
    ExeReelConfig cfg = {};
    cfg.magic = EXEREEL_IPC_MAGIC;
    cfg.target_fps = (uint32_t)fps;
    cfg.force_w = force_res ? (uint32_t)out_w : 0;
    cfg.force_h = force_res ? (uint32_t)out_h : 0;
    cfg.max_frames = (fixed_dur > 0.0) ? (uint32_t)std::llround(fixed_dur * (double)fps) : 0;
    cfg.capture_audio = rec_audio ? 1u : 0u;

    std::atomic<bool> pipe_connected{false};
    std::thread pipe_srv([&]() {
        if (ConnectNamedPipe(hPipe, NULL) || GetLastError() == ERROR_PIPE_CONNECTED) {
            DWORD wr = 0;
            if (WriteFile(hPipe, &cfg, sizeof(cfg), &wr, NULL) && wr == sizeof(cfg)) {
                FlushFileBuffers(hPipe);
                pipe_connected.store(true);
            }
        }
    });

    bool inj_ok = (bits == 32) ? inject_dll_32(inj32_exe, pi.dwProcessId, hook_dll)
                               : inject_dll_64(pi.hProcess, hook_dll);
    if (!inj_ok) {
        CancelIoEx(hPipe, NULL);
        CloseHandle(hPipe);
        pipe_srv.join();
        fprintf(stderr, "ERROR: Failed to attach offline capture hook to %d-bit process.\n", bits);
        TerminateProcess(pi.hProcess, 1);
        CloseHandle(pi.hProcess); CloseHandle(pi.hThread);
        DeleteFileA(hook_dll.c_str());
        if (bits == 32) DeleteFileA(inj32_exe.c_str());
        return 1;
    }

    pipe_srv.join();
    if (!pipe_connected.load()) {
        fprintf(stderr, "ERROR: Hook DLL did not connect to IPC pipe.\n");
        CloseHandle(hPipe);
        TerminateProcess(pi.hProcess, 1);
        CloseHandle(pi.hProcess); CloseHandle(pi.hThread);
        DeleteFileA(hook_dll.c_str());
        if (bits == 32) DeleteFileA(inj32_exe.c_str());
        return 1;
    }

    printf("\n-------------------------------------------------------------------\n");
    printf(" OFFLINE BACKGROUND CAPTURE RUNNING (%d-bit, PID %lu)\n", bits, pi.dwProcessId);
    printf("  - The target program runs invisibly in the background (normal).\n");
    printf("  - Every GPU frame is captured at locked %d.00 FPS + exact audio.\n", fps);
    printf("  - You can keep using your PC; do NOT close this console window.\n");
    printf("  - Press F9 at any time to stop early and save the MP4.\n");
    printf("-------------------------------------------------------------------\n");
    printf("Initializing target executable...\n");
    fflush(stdout);

    ResumeThread(pi.hThread);

    Mp4Writer writer;
    bool writer_open = false;
    ExeReelAudioFormat afmt = {44100, 2, 16, 0, 4};
    bool have_audio_fmt = false;
    std::vector<int16_t> audio_pcm; /* interleaved stereo 16-bit PCM */
    bool audio_looped = false;
    uint64_t audio_samples_written = 0;

    const size_t nv12_bytes = (size_t)out_w * out_h * 3 / 2;
    std::vector<uint8_t> nv12(nv12_bytes);
    std::vector<uint8_t> frame_raw;
    std::vector<uint8_t> frame_flipped;

    bool rec_started = !skip_black_silent;
    uint64_t written_frames = 0;
    const LONGLONG frame_dur_100ns = (LONGLONG)std::llround(10000000.0 / (double)fps);
    double wall_t0 = now_sec();
    double last_print = wall_t0;

    auto flush_audio_up_to = [&](double target_sec) {
        if (!writer_open || !writer.has_audio || audio_pcm.empty()) return;
        uint64_t loop_frames = audio_pcm.size() / 2;
        if (loop_frames == 0) return;
        uint64_t target_samples = (uint64_t)std::llround(target_sec * (double)afmt.sample_rate);
        if (!audio_looped && target_samples > loop_frames) target_samples = loop_frames;

        const uint64_t CHUNK = 4096;
        std::vector<int16_t> chunk_buf;
        while (audio_samples_written < target_samples) {
            uint64_t todo = target_samples - audio_samples_written;
            if (todo > CHUNK) todo = CHUNK;
            chunk_buf.resize((size_t)todo * 2);
            for (uint64_t i = 0; i < todo; i++) {
                uint64_t pos = audio_samples_written + i;
                uint64_t idx = audio_looped ? (pos % loop_frames) : pos;
                int16_t l = (idx < loop_frames) ? audio_pcm[(size_t)idx * 2 + 0] : 0;
                int16_t r = (idx < loop_frames) ? audio_pcm[(size_t)idx * 2 + 1] : 0;
                if (fade_out && fixed_dur > 0.0 && fade_len > 0.0) {
                    double st = (double)pos / (double)afmt.sample_rate;
                    double fs = fixed_dur - fade_len;
                    if (st >= fs) {
                        float g = (float)((fixed_dur - st) / fade_len);
                        if (g < 0.0f) g = 0.0f; else if (g > 1.0f) g = 1.0f;
                        l = (int16_t)std::lround(l * g);
                        r = (int16_t)std::lround(r * g);
                    }
                }
                chunk_buf[(size_t)i * 2 + 0] = l;
                chunk_buf[(size_t)i * 2 + 1] = r;
            }
            LONGLONG ts = (LONGLONG)std::llround((double)audio_samples_written * 10000000.0 / (double)afmt.sample_rate);
            writer.write_audio_pcm16(chunk_buf.data(), (size_t)todo, afmt.sample_rate, ts);
            audio_samples_written += todo;
        }
    };

    bool printed_audio_msg = false;

    while (!g_stop_requested.load()) {
        if (GetAsyncKeyState(VK_F9) & 0x8000) {
            printf("\nManual stop requested (F9)...\n");
            break;
        }
        ExeReelPacketHeader pkt = {};
        if (!pipe_read_all(hPipe, &pkt, sizeof(pkt))) break;
        if (pkt.magic != EXEREEL_IPC_MAGIC) break;

        if (pkt.type == MSG_AUDIO_FORMAT && pkt.payload_bytes == sizeof(ExeReelAudioFormat)) {
            if (!pipe_read_all(hPipe, &afmt, sizeof(afmt))) break;
            have_audio_fmt = true;
            printf("Hooked WinMM audio: %u Hz, %u ch, %u-bit %s\n",
                   afmt.sample_rate, afmt.channels, afmt.bits_per_sample,
                   afmt.is_float ? "IEEE float" : "PCM");
            fflush(stdout);
        } else if (pkt.type == MSG_AUDIO_DATA && pkt.payload_bytes >= sizeof(ExeReelAudioChunk)) {
            ExeReelAudioChunk ch = {};
            if (!pipe_read_all(hPipe, &ch, sizeof(ch))) break;
            std::vector<uint8_t> raw(ch.data_bytes);
            if (ch.data_bytes > 0 && !pipe_read_all(hPipe, raw.data(), ch.data_bytes)) break;
            if ((ch.flags & (WHDR_BEGINLOOP | WHDR_ENDLOOP)) && ch.loops != 0)
                audio_looped = true;

            /* Convert incoming audio buffer to stereo 16-bit PCM */
            if (afmt.block_align > 0) {
                size_t nframes = ch.data_bytes / afmt.block_align;
                size_t old_sz = audio_pcm.size();
                audio_pcm.resize(old_sz + nframes * 2);
                int16_t *dst = audio_pcm.data() + old_sz;
                if (afmt.is_float && afmt.bits_per_sample == 32) {
                    const float *f = (const float *)raw.data();
                    for (size_t i = 0; i < nframes; i++) {
                        float l = f[i * afmt.channels + 0];
                        float r = (afmt.channels > 1) ? f[i * afmt.channels + 1] : l;
                        if (l > 1.0f) l = 1.0f; else if (l < -1.0f) l = -1.0f;
                        if (r > 1.0f) r = 1.0f; else if (r < -1.0f) r = -1.0f;
                        dst[i * 2 + 0] = (int16_t)std::lround(l * 32767.0f);
                        dst[i * 2 + 1] = (int16_t)std::lround(r * 32767.0f);
                    }
                } else if (!afmt.is_float && afmt.bits_per_sample == 16) {
                    const int16_t *s = (const int16_t *)raw.data();
                    for (size_t i = 0; i < nframes; i++) {
                        int16_t l = s[i * afmt.channels + 0];
                        int16_t r = (afmt.channels > 1) ? s[i * afmt.channels + 1] : l;
                        dst[i * 2 + 0] = l;
                        dst[i * 2 + 1] = r;
                    }
                } else {
                    memset(dst, 0, nframes * 4);
                }
            }
            if (!printed_audio_msg) {
                printf("\nCaptured exact WinMM audio buffer (%.2fs%s).\n",
                       (double)(audio_pcm.size() / 2) / (double)afmt.sample_rate,
                       audio_looped ? ", looped" : "");
                fflush(stdout);
                printed_audio_msg = true;
            }
        } else if (pkt.type == MSG_VIDEO_FRAME && pkt.payload_bytes >= sizeof(ExeReelVideoHeader)) {
            ExeReelVideoHeader vh = {};
            if (!pipe_read_all(hPipe, &vh, sizeof(vh))) break;
            size_t pbytes = (size_t)vh.width * vh.height * 4u;
            if (frame_raw.size() != pbytes) frame_raw.resize(pbytes);
            if (!pipe_read_all(hPipe, frame_raw.data(), pbytes)) break;

            const uint8_t *bgra_topdown = frame_raw.data();
            if (vh.bottom_up) {
                if (frame_flipped.size() != pbytes) frame_flipped.resize(pbytes);
                size_t row = (size_t)vh.width * 4u;
                for (uint32_t y = 0; y < vh.height; y++) {
                    memcpy(frame_flipped.data() + (size_t)y * row,
                           frame_raw.data() + (size_t)(vh.height - 1 - y) * row, row);
                }
                bgra_topdown = frame_flipped.data();
            }

            if (!rec_started) {
                bool has_vis = region_has_nonblack_pixels(bgra_topdown, (int)vh.width, (int)vh.height, 0, 0, (int)vh.width, (int)vh.height);
                bool has_aud = !audio_pcm.empty();
                if (!has_vis && !has_aud) continue;
                rec_started = true;
                wall_t0 = now_sec();
                last_print = wall_t0;
            }

            if (!writer_open) {
                bool enable_aud = rec_audio && have_audio_fmt && (afmt.sample_rate == 44100 || afmt.sample_rate == 48000);
                if (!writer.open(out_mp4, out_w, out_h, fps, v_bitrate, enable_aud, afmt.sample_rate, a_bitrate, true /* high_quality_offline */))
                    break;
                writer_open = true;
                printf("Encoder: %s H.264 | Source: %ux%u -> %dx%d @ %d FPS | Audio: %s\n",
                       writer.using_hw_encoder ? "Hardware (GPU)" : "Software (CPU)",
                       vh.width, vh.height, out_w, out_h, fps,
                       writer.has_audio ? "Exact WinMM -> AAC" : "None (no waveOut detected)");
                fflush(stdout);
            }

            double vtime = (double)written_frames / (double)fps;
            float gain = 1.0f;
            if (fade_out && fixed_dur > 0.0 && vtime >= fixed_dur - fade_len) {
                gain = (float)((fixed_dur - vtime) / fade_len);
                if (gain < 0.0f) gain = 0.0f; else if (gain > 1.0f) gain = 1.0f;
            }

            bgra_crop_to_nv12(bgra_topdown, (int)vh.width, (int)vh.height,
                              0, 0, (int)vh.width, (int)vh.height,
                              nv12.data(), out_w, out_h, gain);
            LONGLONG ts = (LONGLONG)std::llround(vtime * 10000000.0);
            writer.write_video_nv12(nv12.data(), nv12.size(), ts, frame_dur_100ns);
            written_frames++;

            flush_audio_up_to((double)written_frames / (double)fps);

            double now = now_sec();
            if (written_frames == 1 || written_frames == 5 || (now - last_print) >= 0.5 || (cfg.max_frames > 0 && written_frames >= cfg.max_frames)) {
                double el = now - wall_t0;
                double rfps = (el > 0.05) ? ((double)written_frames / el) : 0.0;
                double cur_sec = (double)written_frames / (double)fps;

                uint64_t total_est = cfg.max_frames;
                bool is_est = false;
                if (total_est == 0 && expected_dur > 0.5) {
                    total_est = (uint64_t)std::llround(expected_dur * (double)fps);
                    is_est = false;
                } else if (total_est == 0 && !audio_looped && !audio_pcm.empty() && afmt.sample_rate > 0) {
                    double asec = (double)(audio_pcm.size() / 2) / (double)afmt.sample_rate;
                    if (asec > cur_sec + 5.0) {
                        total_est = (uint64_t)std::llround(asec * (double)fps);
                        is_est = true;
                    }
                }

                const int BAR_W = 24;
                char bar[BAR_W + 1];
                if (total_est > 0) {
                    double frac = (double)written_frames / (double)total_est;
                    if (frac > 1.0) frac = 1.0;
                    int filled = (int)std::lround(frac * BAR_W);
                    for (int b = 0; b < BAR_W; b++) bar[b] = (b < filled) ? '#' : '.';
                    bar[BAR_W] = '\0';
                    double eta_s = (rfps > 0.05 && total_est > written_frames)
                                   ? ((double)(total_est - written_frames) / rfps) : 0.0;
                    printf("\r  [%s] %5.1f%% | %llu/%s%llu | %.1fs | %.1f fps | ETA %.1f min   ",
                           bar, frac * 100.0,
                           (unsigned long long)written_frames, is_est ? "~" : "", (unsigned long long)total_est,
                           cur_sec, rfps, eta_s / 60.0);
                } else {
                    int pos = (int)((written_frames / 3) % (BAR_W - 4));
                    for (int b = 0; b < BAR_W; b++) bar[b] = (b >= pos && b < pos + 4) ? '=' : '.';
                    bar[BAR_W] = '\0';
                    printf("\r  [%s] frame %llu | %.1fs video | %.1f fps (F9 to stop)   ",
                           bar, (unsigned long long)written_frames, cur_sec, rfps);
                }
                fflush(stdout);
                last_print = now;

                /* Live preview snapshot BMP (480px wide) next to output MP4 for web editor preview */
                write_live_preview_bmp(out_mp4, bgra_topdown, (int)vh.width, (int)vh.height, 0, 0, (int)vh.width, (int)vh.height);
            }

            if (cfg.max_frames > 0 && written_frames >= cfg.max_frames)
                break;
        } else {
            /* Skip unknown payload */
            std::vector<uint8_t> skip(pkt.payload_bytes);
            if (pkt.payload_bytes > 0 && !pipe_read_all(hPipe, skip.data(), pkt.payload_bytes)) break;
        }
    }

    CloseHandle(hPipe);
    if (kill_on_done || g_stop_requested.load() || (cfg.max_frames > 0 && written_frames >= cfg.max_frames)) {
        TerminateProcess(pi.hProcess, 0);
    }
    WaitForSingleObject(pi.hProcess, 3000);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);

    DeleteFileA(hook_dll.c_str());
    if (bits == 32) DeleteFileA(inj32_exe.c_str());

    if (writer_open && written_frames > 0) {
        flush_audio_up_to((double)written_frames / (double)fps);
        printf("\nFinalizing MP4...\n");
    fflush(stdout);
        bool ok_final = writer.close();
        if (ok_final) {
            WIN32_FILE_ATTRIBUTE_DATA fad;
            double mb = 0.0;
            if (GetFileAttributesExA(out_mp4.c_str(), GetFileExInfoStandard, &fad)) {
                ULONGLONG sz = ((ULONGLONG)fad.nFileSizeHigh << 32) | fad.nFileSizeLow;
                mb = (double)sz / (1024.0 * 1024.0);
            }
            double vdur = (double)written_frames / (double)fps;
            printf("\n===================================================================\n");
            printf(" OFFLINE CAPTURE COMPLETE!\n");
            printf("   File     : %s (%.2f MB)\n", out_mp4.c_str(), mb);
            printf("   Video    : %.2fs (%llu frames @ locked %d.00 FPS)\n",
                   vdur, (unsigned long long)written_frames, fps);
            printf("   Elapsed  : %.1fs (%.2fm)\n", now_sec() - wall_t0, (now_sec() - wall_t0) / 60.0);
            printf("===================================================================\n");
            return 0;
        }
    }

    fprintf(stderr, "\nERROR: No OpenGL/D3D11 frames were captured in Offline Mode.\n");
    fprintf(stderr, "Tip: For Vulkan/D3D9/GDI apps or games with anti-cheat, use Mode [2] Real-Time Capture.\n");
    return 1;
}

int main(int argc, char **argv) {
    SetProcessDPIAware();
    SetConsoleOutputCP(CP_UTF8);
    SetConsoleCP(CP_UTF8);
    SetConsoleCtrlHandler(console_ctrl_handler, TRUE);
    timeBeginPeriod(1);

    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    MFStartup(MF_VERSION);

    printf("===================================================================\n");
    printf("   ExeReel v2.0 - Standalone MP4 Recorder for Windows Executables  \n");
    printf("   (Frame-Exact Offline Capture + Real-Time HW H.264/AAC)          \n");
    printf("===================================================================\n\n");

    /* Batch CLI mode (--batch): skips all interactive prompts for AI_SisterScene_3D integration */
    bool batch_mode = false;
    std::string target_exe;
    std::string target_args;
    std::string out_mp4;
    int engine_mode = 1;
    bool offline_mode = true;
    bool window_only = true;
    int stop_mode = 1;
    double fixed_dur = 0.0;
    double expected_dur = 0.0;
    bool kill_on_done = true;
    int start_delay = 0;
    int scr_w = GetSystemMetrics(SM_CXSCREEN);
    int scr_h = GetSystemMetrics(SM_CYSCREEN);
    int out_w = scr_w & ~1, out_h = scr_h & ~1;
    int fps = 60;
    int v_bitrate = 10000000;
    UINT32 a_bitrate = 192000;
    bool rec_audio = true;
    bool skip_black_silent = true;
    bool fade_out = false;
    double fade_len = 3.0;

    for (int i = 1; i < argc; i++) {
        std::string a = argv[i];
        if (a == "--batch") { batch_mode = true; }
        else if (a == "--exe" && i + 1 < argc) { target_exe = trim_str(argv[++i]); }
        else if (a == "--args" && i + 1 < argc) { target_args = argv[++i]; }
        else if (a == "--out" && i + 1 < argc) { out_mp4 = trim_str(argv[++i]); }
        else if (a == "--engine" && i + 1 < argc) { engine_mode = atoi(argv[++i]); offline_mode = (engine_mode == 1); }
        else if (a == "--window-only" && i + 1 < argc) { window_only = (atoi(argv[++i]) != 0); }
        else if (a == "--stop" && i + 1 < argc) {
            std::string sm = argv[++i];
            if (sm == "fixed") stop_mode = 2;
            else if (sm == "loop") stop_mode = 3;
            else stop_mode = 1;
        }
        else if (a == "--duration" && i + 1 < argc) { fixed_dur = atof(argv[++i]); }
        else if (a == "--expected-duration" && i + 1 < argc) { expected_dur = atof(argv[++i]); }
        else if (a == "--width" && i + 1 < argc) { out_w = (atoi(argv[++i]) & ~1); }
        else if (a == "--height" && i + 1 < argc) { out_h = (atoi(argv[++i]) & ~1); }
        else if (a == "--fps" && i + 1 < argc) { fps = atoi(argv[++i]); }
        else if (a == "--bitrate" && i + 1 < argc) {
            int mbps = atoi(argv[++i]);
            if (mbps < 1) mbps = 1;
            if (mbps > 100) mbps = 100;
            v_bitrate = mbps * 1000000;
            a_bitrate = (mbps <= 4) ? 128000 : 192000;
        }
        else if (a == "--audio" && i + 1 < argc) { rec_audio = (atoi(argv[++i]) != 0); }
        else if (a == "--skip-leadin" && i + 1 < argc) { skip_black_silent = (atoi(argv[++i]) != 0); }
        else if (a == "--fadeout" && i + 1 < argc) { fade_out = (atoi(argv[++i]) != 0); }
    }

    if (batch_mode) {
        if (target_exe.empty() || !file_exists(target_exe)) {
            fprintf(stderr, "ERROR: Target exe not found: %s\n", target_exe.c_str());
            MFShutdown(); CoUninitialize();
            return 1;
        }
        if (out_mp4.empty()) out_mp4 = stem_of(target_exe) + "_reel.mp4";
        if (out_w < 320) out_w = scr_w & ~1;
        if (out_h < 240) out_h = scr_h & ~1;
        if (fps < 10) fps = 60;
        if (fps > 240) fps = 240;
        if (stop_mode == 1) fixed_dur = 0.0;
        if (fixed_dur < 6.0) fade_out = false;
        printf("[BATCH] Exe=%s Out=%s Engine=%d %dx%d@%d %dMbps Audio=%d Skip=%d Fade=%d Dur=%.1f\n",
               target_exe.c_str(), out_mp4.c_str(), engine_mode, out_w, out_h, fps,
               v_bitrate / 1000000, rec_audio ? 1 : 0, skip_black_silent ? 1 : 0, fade_out ? 1 : 0, fixed_dur);
        fflush(stdout);
        goto run_capture_summary;
    }

    /* 1. Target executable */
    if (argc >= 2 && argv[1][0] != '\0') {
        target_exe = trim_str(argv[1]);
        printf("Target executable: %s\n", target_exe.c_str());
    } else {
        for (;;) {
            printf("Path to executable (.exe) to launch and record (or drag & drop here): ");
            fflush(stdout);
            if (!read_line_str(target_exe)) { MFShutdown(); CoUninitialize(); return 0; }
            if (!target_exe.empty() && file_exists(target_exe)) break;
            printf("  File '%s' not found. Please try again.\n", target_exe.c_str());
        }
    }
    if (!file_exists(target_exe)) {
        fprintf(stderr, "ERROR: File '%s' not found.\n", target_exe.c_str());
        pause_if_interactive();
        MFShutdown(); CoUninitialize();
        return 1;
    }

    printf("Optional command-line arguments for the target .exe [none]: ");
    fflush(stdout);
    read_line_str(target_args);

    /* 2. Output MP4 filename */
    {
        std::string def_out = stem_of(target_exe) + "_reel.mp4";
        printf("\nOutput MP4 filename [%s]: ", def_out.c_str());
        fflush(stdout);
        read_line_str(out_mp4);
        if (out_mp4.empty()) out_mp4 = def_out;
    }
    {
        size_t d = out_mp4.find_last_of('.');
        size_t s = out_mp4.find_last_of("\\/");
        if (d == std::string::npos || (s != std::string::npos && d < s))
            out_mp4 += ".mp4";
    }
    if (file_exists(out_mp4)) {
        printf("  Warning: '%s' already exists.\n", out_mp4.c_str());
        if (!ask_yes_no("  Overwrite?", true)) {
            printf("Cancelled.\n");
            pause_if_interactive();
            MFShutdown(); CoUninitialize();
            return 0;
        }
    }

    /* 3. Capture engine: Frame-Exact Offline vs Real-Time */
    printf("\nCapture engine:\n");
    printf("  1) Frame-Exact Offline Capture (virtual clock -> locked 60 FPS even on slow GPUs; OpenGL/D3D11) [Best Quality]\n");
    printf("  2) Real-Time Capture (DXGI + WASAPI Loopback + GPU H.264 -> works with any game/engine)\n");
    engine_mode = ask_choice("Choice", 1, 2, 1);
    offline_mode = (engine_mode == 1);

    /* 3b. Capture source (Real-Time mode only; Offline mode captures GPU framebuffer directly) */
    window_only = true;
    if (!offline_mode) {
        printf("\nCapture source:\n");
        printf("  1) Target application window only (auto-tracks F11 fullscreen/windowed, hides desktop) [Recommended]\n");
        printf("  2) Full screen (entire primary monitor)\n");
        int cap_src = ask_choice("Choice", 1, 2, 1);
        window_only = (cap_src == 1);
    }

    /* 4. Stop / duration mode */
    printf("\nRecording stop mode:\n");
    printf("  1) Until target .exe closes (automatic + manual F9 stop) [Recommended]\n");
    printf("  2) Fixed duration (seconds)\n");
    printf("  3) Timed loop (single cycle duration x number of loops)\n");
    stop_mode = ask_choice("Choice", 1, 3, 1);

    fixed_dur = 0.0;
    kill_on_done = true;
    if (stop_mode == 2) {
        int sec = ask_choice("  Recording duration in seconds (3-7200)", 3, 7200, 60);
        fixed_dur = (double)sec;
        kill_on_done = ask_yes_no("  Automatically close the target .exe when finished?", true);
    } else if (stop_mode == 3) {
        int cycle_sec = ask_choice("  Duration of 1 cycle in seconds (3-3600)", 3, 3600, 120);
        int num_loops = ask_choice("  Number of loops to record (1-10)", 1, 10, 2);
        fixed_dur = (double)cycle_sec * (double)num_loops;
        kill_on_done = ask_yes_no("  Automatically close the target .exe when finished?", true);
    }

    start_delay = 0;
    if (!offline_mode) {
        start_delay = ask_choice("\nStartup delay before recording starts (seconds, 0-30)", 0, 30, 0);
    }

    /* 4. Output resolution */
    printf("\nOutput video resolution (current monitor: %dx%d):\n", scr_w, scr_h);
    printf("  1) Native screen resolution (%dx%d) [Recommended]\n", scr_w, scr_h);
    printf("  2) 3840x2160 (4K UHD 16:9 - high-end GPUs / YouTube 4K)\n");
    printf("  3) 2560x1440 (2K QHD 16:9 - high-end GPUs / YouTube 1440p)\n");
    printf("  4) 1920x1080 (Full HD 16:9)\n");
    printf("  5) 1280x720  (HD 16:9 - fast / lightweight)\n");
    printf("  6) 960x540   (qHD 16:9 - compact)\n");
    printf("  7) Custom resolution (any width x height)\n");
    {
        int res_c = ask_choice("Choice", 1, 7, 1);
        out_w = scr_w & ~1; out_h = scr_h & ~1;
        if (res_c == 2)      { out_w = 3840; out_h = 2160; }
        else if (res_c == 3) { out_w = 2560; out_h = 1440; }
        else if (res_c == 4) { out_w = 1920; out_h = 1080; }
        else if (res_c == 5) { out_w = 1280; out_h = 720;  }
        else if (res_c == 6) { out_w = 960;  out_h = 540;  }
        else if (res_c == 7) {
            out_w = ask_choice("  Width (px, 320-7680)", 320, 7680, 1920) & ~1;
            out_h = ask_choice("  Height (px, 240-4320)", 240, 4320, 1080) & ~1;
        }
    }

    /* 5. Framerate */
    printf("\nFramerate (FPS):\n");
    printf("  1) 60 FPS%s\n", offline_mode ? " [Recommended for Offline Mode]" : " [Recommended]");
    printf("  2) 120 FPS (high-refresh monitors / high-end GPUs / slow-mo)\n");
    printf("  3) 30 FPS%s\n", offline_mode ? " (2x faster offline render)" : " (lighter on older GPUs)");
    printf("  4) 24 FPS (cinematic)\n");
    printf("  5) Custom FPS (10-240)\n");
    {
        int fps_c = ask_choice("Choice", 1, 5, 1);
        fps = 60;
        if (fps_c == 2)      fps = 120;
        else if (fps_c == 3) fps = 30;
        else if (fps_c == 4) fps = 24;
        else if (fps_c == 5) fps = ask_choice("  Custom FPS (10-240)", 10, 240, 60);
    }

    /* 6. Video quality / bitrate */
    printf("\nVideo quality (H.264):\n");
    printf("  1) Ultra / 4K60 Master (45 Mbps, High Profile, AAC 192 kbps)\n");
    printf("  2) High / 1440p-1080p60 Master (20 Mbps, High Profile, AAC 192 kbps)\n");
    printf("  3) YouTube Balanced (10 Mbps, AAC 192 kbps) [Recommended]\n");
    printf("  4) Compact / Sharing (4 Mbps, AAC 128 kbps)\n");
    printf("  5) Custom bitrate (1-100 Mbps)\n");
    {
        int q_c = ask_choice("Choice", 1, 5, (out_w >= 3840) ? 1 : (out_w >= 2560 ? 2 : 3));
        v_bitrate = 10000000;
        a_bitrate = 192000;
        if (q_c == 1)      { v_bitrate = 45000000; a_bitrate = 192000; }
        else if (q_c == 2) { v_bitrate = 20000000; a_bitrate = 192000; }
        else if (q_c == 3) { v_bitrate = 10000000; a_bitrate = 192000; }
        else if (q_c == 4) { v_bitrate = 4000000;  a_bitrate = 128000; }
        else if (q_c == 5) {
            int mbps = ask_choice("  Bitrate in Mbps (1-100)", 1, 100, 16);
            v_bitrate = mbps * 1000000;
            a_bitrate = (mbps <= 4) ? 128000 : 192000;
        }
    }

    /* 7. Audio, Smart black/silent skip & Fade-out */
    printf("\n");
    rec_audio = ask_yes_no(offline_mode ? "Record audio (exact WinMM waveOut capture)?"
                                        : "Record system audio (WASAPI Loopback)?", true);
    skip_black_silent = ask_yes_no("Skip initial black & silent loading frames before starting?", true);
    fade_out = false;
    if (fixed_dur >= 6.0) {
        fade_out = ask_yes_no("Apply final fade-out (last 3s video + audio)?", true);
    }

run_capture_summary:
    printf("\n-------------------------------------------------------------------\n");
    printf(" Summary:\n");
    printf("   Target      : %s %s\n", target_exe.c_str(), target_args.c_str());
    printf("   Output MP4  : %s\n", out_mp4.c_str());
    if (offline_mode)
        printf("   Engine      : Frame-Exact Offline Capture (virtual clock, OpenGL/D3D11)\n");
    else
        printf("   Engine      : Real-Time (%s)\n", window_only ? "Target window only, auto-tracking F11" : "Full screen");
    printf("   Video       : %dx%d @ %d FPS (%d Mbps)\n", out_w, out_h, fps, v_bitrate / 1000000);
    printf("   Audio       : %s\n", rec_audio ? (offline_mode ? "Yes (Exact WinMM -> AAC)" : "Yes (WASAPI Loopback -> AAC)") : "No");
    printf("   Skip black  : %s\n", skip_black_silent ? "Yes (waits for video or audio activity)" : "No");
    if (fixed_dur > 0.0)
        printf("   Duration    : %.0fs (%dm %02ds)%s\n", fixed_dur, (int)fixed_dur / 60, (int)fixed_dur % 60, fade_out ? " + 3s fade-out" : "");
    else
        printf("   Duration    : Until target .exe exits (or F9 pressed)\n");
    printf("-------------------------------------------------------------------\n");

    if (!batch_mode && !ask_yes_no("Launch target executable and start recording?", true)) {
        printf("Cancelled.\n");
        pause_if_interactive();
        MFShutdown(); CoUninitialize();
        return 0;
    }

    if (offline_mode) {
        bool force_res = (out_w != (scr_w & ~1) || out_h != (scr_h & ~1));
        int rc = run_offline_capture(target_exe, target_args, out_mp4, out_w, out_h, fps,
                                     v_bitrate, a_bitrate, rec_audio, skip_black_silent,
                                     fixed_dur, kill_on_done, fade_out, fade_len, force_res,
                                     expected_dur);
        timeEndPeriod(1);
        MFShutdown();
        CoUninitialize();
        if (!batch_mode) pause_if_interactive();
        return rc;
    }

    /* Initialize screen & audio capture */
    ScreenCapturer screen;
    if (!screen.init()) {
        fprintf(stderr, "ERROR: Failed to initialize screen capture.\n");
        pause_if_interactive();
        MFShutdown(); CoUninitialize();
        return 1;
    }

    WasapiLoopback audio;
    bool audio_ok = false;
    if (rec_audio) {
        audio_ok = audio.init();
        if (!audio_ok)
            printf("Warning: no WASAPI loopback device available, recording video only.\n");
    }

    Mp4Writer writer;
    if (!writer.open(out_mp4, out_w, out_h, fps, v_bitrate, audio_ok, audio.sample_rate, a_bitrate)) {
        pause_if_interactive();
        MFShutdown(); CoUninitialize();
        return 1;
    }

    /* Launch target executable in its own working directory */
    char full_exe[MAX_PATH];
    GetFullPathNameA(target_exe.c_str(), MAX_PATH, full_exe, nullptr);
    std::string exe_dir = dirname_of(full_exe);

    std::string cmdline = "\"" + std::string(full_exe) + "\"";
    if (!target_args.empty()) cmdline += " " + target_args;
    std::vector<char> cmd_buf(cmdline.begin(), cmdline.end());
    cmd_buf.push_back('\0');

    STARTUPINFOA si = {};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi = {};
    if (!CreateProcessA(nullptr, cmd_buf.data(), nullptr, nullptr, FALSE, 0, nullptr,
                        exe_dir.empty() ? nullptr : exe_dir.c_str(), &si, &pi)) {
        fprintf(stderr, "ERROR: Failed to launch '%s' (Win32 error %lu)\n", full_exe, GetLastError());
        writer.close();
        DeleteFileA(out_mp4.c_str());
        pause_if_interactive();
        MFShutdown(); CoUninitialize();
        return 1;
    }
    bind_target_to_job(pi.hProcess);

    printf("\nLaunched '%s' (PID %lu).\n", target_exe.c_str(), pi.dwProcessId);
    printf("Capture: %s | Encoder: %s H.264 | Audio: %s\n",
           screen.using_dxgi ? "DXGI" : "GDI",
           writer.using_hw_encoder ? "Hardware (GPU)" : "Software (CPU)",
           writer.has_audio ? "WASAPI Loopback (AAC)" : "Disabled");
    printf("Press F9 at any time (or close the target .exe) to stop and save.\n");
    fflush(stdout);

    if (start_delay > 0) {
        printf("Waiting %d seconds before recording...\n", start_delay);
        for (int s = 0; s < start_delay * 10; s++) {
            if (g_stop_requested.load() || WaitForSingleObject(pi.hProcess, 0) == WAIT_OBJECT_0) break;
            Sleep(100);
        }
    }

    /* Main QPC-synchronized capture loop with dedicated async video encode thread */
    std::atomic<bool> rec_stop{false};
    std::atomic<bool> audio_activity{false};
    std::atomic<bool> recording_started{!skip_black_silent};
    std::atomic<double> t0_atomic{skip_black_silent ? 0.0 : now_sec()};

    if (writer.has_audio) {
        audio.start_thread(&writer, &t0_atomic, &recording_started, &audio_activity,
                           &rec_stop, fixed_dur, fade_out, fade_len);
    }

    const size_t nv12_bytes = (size_t)out_w * out_h * 3 / 2;
    AsyncVideoQueue vqueue;
    vqueue.start(&writer, nv12_bytes, 6);

    const double frame_dt = 1.0 / (double)fps;
    const LONGLONG frame_dur_100ns = (LONGLONG)std::llround(10000000.0 / (double)fps);
    std::vector<uint8_t> last_clean_nv12(nv12_bytes);
    /* Initialize clean hold buffer to BT.709 black */
    memset(last_clean_nv12.data(), 16, (size_t)out_w * out_h);
    memset(last_clean_nv12.data() + (size_t)out_w * out_h, 128, (size_t)out_w * out_h / 2);

    HWND target_hwnd = nullptr;
    bool has_prev_geom = false;
    int prev_rx = 0, prev_ry = 0, prev_rw = 0, prev_rh = 0;
    LONG prev_style = 0;
    double settle_until = 0.0;

    /* Pre-roll wait: skip initial black & silent frames until video OR audio starts */
    if (skip_black_silent) {
        printf("Waiting for video or audio activity (skipping initial black & silent frames)...\n");
        fflush(stdout);
        while (!g_stop_requested.load() && !recording_started.load()) {
            if (WaitForSingleObject(pi.hProcess, 0) == WAIT_OBJECT_0) {
                break;
            }
            if (GetAsyncKeyState(VK_F9) & 0x8000) {
                printf("Manual stop requested (F9)...\n");
                g_stop_requested.store(true);
                break;
            }

            if (audio_activity.load()) {
                double expected = 0.0;
                double now = now_sec();
                if (t0_atomic.compare_exchange_strong(expected, now))
                    recording_started.store(true);
                printf("Audio activity detected -> Recording started!\n");
                fflush(stdout);
                break;
            }

            bool cap_ok = screen.capture_inplace();
            const uint8_t *src_ptr = screen.frame_ptr();
            if (cap_ok && src_ptr) {
                int rx = 0, ry = 0, rw = screen.src_w, rh = screen.src_h;
                LONG st = 0;
                bool region_ready = true;
                if (window_only) {
                    region_ready = get_window_client_rect_clamped(target_hwnd, screen.src_w, screen.src_h, rx, ry, rw, rh, st);
                    if (!region_ready) {
                        target_hwnd = find_target_window(pi.dwProcessId);
                        region_ready = get_window_client_rect_clamped(target_hwnd, screen.src_w, screen.src_h, rx, ry, rw, rh, st);
                    }
                    if (region_ready && rect_exposes_desktop(rx, ry, rw, rh))
                        region_ready = false;
                }
                if (region_ready && region_has_nonblack_pixels(src_ptr, screen.src_w, screen.src_h, rx, ry, rw, rh)) {
                    double expected = 0.0;
                    double now = now_sec();
                    if (t0_atomic.compare_exchange_strong(expected, now))
                        recording_started.store(true);
                    if (window_only) {
                        has_prev_geom = true;
                        prev_rx = rx; prev_ry = ry; prev_rw = rw; prev_rh = rh; prev_style = st;
                    }
                    printf("Video activity detected -> Recording started!\n");
                    fflush(stdout);
                    break;
                }
            }
            Sleep(10);
        }
    }

    double t0 = t0_atomic.load();
    if (t0 <= 0.0) t0 = now_sec();

    uint64_t slot_idx = 0;
    double last_print = t0;
    bool child_exited = false;

    while (!g_stop_requested.load() && recording_started.load()) {
        double now = now_sec();
        double elapsed = now - t0;

        if (WaitForSingleObject(pi.hProcess, 0) == WAIT_OBJECT_0) {
            child_exited = true;
            if (stop_mode == 1) break;
        }

        if (fixed_dur > 0.0 && elapsed >= fixed_dur) {
            break;
        }

        if (GetAsyncKeyState(VK_F9) & 0x8000) {
            printf("\nManual stop requested (F9)...\n");
            break;
        }

        /* Proactive settle guard on F11 or Alt+Enter fullscreen toggles (prevents even 1-frame desktop flashes) */
        if (window_only) {
            bool f11 = (GetAsyncKeyState(VK_F11) & 0x8000) != 0;
            bool alt_enter = ((GetAsyncKeyState(VK_MENU) & 0x8000) != 0) && ((GetAsyncKeyState(VK_RETURN) & 0x8000) != 0);
            if (f11 || alt_enter) {
                if (now + 0.50 > settle_until) settle_until = now + 0.50;
            }
        }

        float gain = 1.0f;
        if (fade_out && fixed_dur > 0.0 && elapsed >= fixed_dur - fade_len) {
            gain = (float)((fixed_dur - elapsed) / fade_len);
            if (gain < 0.0f) gain = 0.0f;
            if (gain > 1.0f) gain = 1.0f;
        }

        screen.capture_inplace();
        const uint8_t *src_ptr = screen.frame_ptr();
        if (src_ptr) {
            auto *dst_buf = vqueue.acquire_buffer();
            if (dst_buf) {
                bool updated = false;
                if (!window_only) {
                    bgra_crop_to_nv12(src_ptr, screen.src_w, screen.src_h,
                                      0, 0, screen.src_w, screen.src_h,
                                      dst_buf->data(), out_w, out_h, gain);
                    updated = true;
                } else {
                    int rx = 0, ry = 0, rw = 0, rh = 0;
                    LONG st = 0;
                    bool has_rect = get_window_client_rect_clamped(target_hwnd, screen.src_w, screen.src_h, rx, ry, rw, rh, st);
                    if (!has_rect) {
                        target_hwnd = find_target_window(pi.dwProcessId);
                        has_rect = get_window_client_rect_clamped(target_hwnd, screen.src_w, screen.src_h, rx, ry, rw, rh, st);
                    }
                    if (has_rect) {
                        if (has_prev_geom && (rx != prev_rx || ry != prev_ry || rw != prev_rw || rh != prev_rh || st != prev_style)) {
                            settle_until = now + 0.45;
                        }
                        has_prev_geom = true;
                        prev_rx = rx; prev_ry = ry; prev_rw = rw; prev_rh = rh; prev_style = st;

                        if (now >= settle_until && !rect_exposes_desktop(rx, ry, rw, rh)) {
                            bgra_crop_to_nv12(src_ptr, screen.src_w, screen.src_h,
                                              rx, ry, rw, rh,
                                              dst_buf->data(), out_w, out_h, gain);
                            memcpy(last_clean_nv12.data(), dst_buf->data(), nv12_bytes);
                            updated = true;
                        }
                    }
                }
                if (!updated) {
                    memcpy(dst_buf->data(), last_clean_nv12.data(), nv12_bytes);
                }
                LONGLONG ts = (LONGLONG)std::llround(elapsed * 10000000.0);
                vqueue.submit(dst_buf, ts, frame_dur_100ns);
            }
        }

        slot_idx++;
        if (elapsed - last_print >= 1.0) {
            uint64_t enc = vqueue.encoded_frames.load(std::memory_order_relaxed);
            double cur_fps = (elapsed > 0.1) ? ((double)enc / elapsed) : 0.0;
            if (fixed_dur > 0.0) {
                if (window_only && prev_rw > 0)
                    printf("\r  [REC] %5.1fs / %.0fs | %llu frames (%4.1f fps) | win %dx%d   ",
                           elapsed, fixed_dur, (unsigned long long)enc, cur_fps, prev_rw, prev_rh);
                else
                    printf("\r  [REC] %5.1fs / %.0fs | %llu frames (%4.1f fps)   ",
                           elapsed, fixed_dur, (unsigned long long)enc, cur_fps);
            } else {
                if (window_only && prev_rw > 0)
                    printf("\r  [REC] %5.1fs | %llu frames (%4.1f fps) | win %dx%d (F9 to stop)   ",
                           elapsed, (unsigned long long)enc, cur_fps, prev_rw, prev_rh);
                else
                    printf("\r  [REC] %5.1fs | %llu frames (%4.1f fps) (F9 to stop)   ",
                           elapsed, (unsigned long long)enc, cur_fps);
            }
            fflush(stdout);
            if (src_ptr) {
                if (window_only && prev_rw > 0 && prev_rh > 0)
                    write_live_preview_bmp(out_mp4, src_ptr, screen.src_w, screen.src_h, prev_rx, prev_ry, prev_rw, prev_rh);
                else
                    write_live_preview_bmp(out_mp4, src_ptr, screen.src_w, screen.src_h, 0, 0, screen.src_w, screen.src_h);
            }
            last_print = elapsed;
        }

        /* Accurate wall-clock frame pacing (never falls into spiral-of-death) */
        double target_t = (double)slot_idx * frame_dt;
        double cur_el = now_sec() - t0;
        if (cur_el > target_t + frame_dt) {
            slot_idx = (uint64_t)std::floor(cur_el / frame_dt);
            target_t = (double)(slot_idx + 1) * frame_dt;
        }
        double wait_ms = (target_t - cur_el) * 1000.0;
        if (wait_ms >= 2.0) Sleep((DWORD)(wait_ms - 1.0));
        while ((now_sec() - t0) < target_t) {
            /* Sub-millisecond spin for locked 60 FPS cadence */
            if ((target_t - (now_sec() - t0)) > 0.002) Sleep(1);
        }
    }

    rec_stop.store(true);
    vqueue.finish();
    audio.join();

    if (!child_exited && fixed_dur > 0.0 && kill_on_done) {
        TerminateProcess(pi.hProcess, 0);
        WaitForSingleObject(pi.hProcess, 2000);
    }
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);

    double total_rec = now_sec() - t0;
    uint64_t total_frames = vqueue.encoded_frames.load();
    uint64_t dropped = vqueue.dropped_frames.load();
    printf("\nFinalizing MP4...\n");
    fflush(stdout);
    bool ok_final = writer.close();

    if (ok_final && total_frames > 0) {
        WIN32_FILE_ATTRIBUTE_DATA fad;
        double mb = 0.0;
        if (GetFileAttributesExA(out_mp4.c_str(), GetFileExInfoStandard, &fad)) {
            ULONGLONG sz = ((ULONGLONG)fad.nFileSizeHigh << 32) | fad.nFileSizeLow;
            mb = (double)sz / (1024.0 * 1024.0);
        }
        double avg_fps = (total_rec > 0.05) ? ((double)total_frames / total_rec) : 0.0;
        printf("\n===================================================================\n");
        printf(" RECORDING COMPLETE!\n");
        printf("   File     : %s (%.2f MB)\n", out_mp4.c_str(), mb);
        printf("   Duration : %.1fs (%llu frames, avg %.1f fps%s)\n",
               total_rec, (unsigned long long)total_frames, avg_fps,
               dropped > 0 ? ", some frames dropped" : "");
        printf("===================================================================\n");
    } else {
        fprintf(stderr, "ERROR: Failed to save video file.\n");
    }

    timeEndPeriod(1);
    MFShutdown();
    CoUninitialize();
    if (!batch_mode) pause_if_interactive();
    return ok_final ? 0 : 1;
}
