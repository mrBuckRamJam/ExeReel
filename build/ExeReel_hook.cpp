/*
 * ExeReel_hook.cpp - Frame-exact offline capture hook DLL (compiles for both x86 and x64)
 *
 * Intercepts:
 *   - Virtual clock : timeGetTime, GetTickCount, GetTickCount64, QueryPerformanceCounter, Sleep
 *   - OpenGL        : opengl32!wglSwapBuffers / gdi32!SwapBuffers (glReadPixels backbuffer)
 *   - Direct3D 11   : IDXGISwapChain::Present (backbuffer staging copy)
 *   - Audio (WinMM) : waveOutOpen, waveOutPrepareHeader, waveOutWrite, waveOutGetPosition,
 *                     waveOutUnprepareHeader, waveOutReset, waveOutClose
 *   - Resolution    : optional GetSystemMetrics(SM_CXSCREEN/SM_CYSCREEN) matching
 */

#define _CRT_SECURE_NO_WARNINGS
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <mmsystem.h>
#include <mmreg.h>
#include <gl/GL.h>
#include <d3d11.h>
#include <dxgi.h>
#include <stdint.h>
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <vector>
#include <atomic>
#include "ExeReel_ipc.h"

#ifndef GL_BGRA
#define GL_BGRA 0x80E1
#endif

/* --- Global state --- */
static HANDLE g_pipe = INVALID_HANDLE_VALUE;
static CRITICAL_SECTION g_cs;
static ExeReelConfig g_cfg = {};
static std::atomic<uint64_t> g_frame_index{0};
static std::atomic<bool> g_active{false};
static LARGE_INTEGER g_qpc_freq = {10000000};
static LARGE_INTEGER g_qpc_base = {0};
static DWORD g_tick_base = 1000;

static ExeReelAudioFormat g_afmt = {44100, 2, 16, 0, 4};
static bool g_have_audio_fmt = false;
static const HWAVEOUT DUMMY_WAVEOUT = (HWAVEOUT)(uintptr_t)0x00001337u;
static DWORD_PTR g_wo_cb = 0;
static DWORD_PTR g_wo_inst = 0;
static DWORD g_wo_fdw = 0;
static std::atomic<uint64_t> g_audio_bytes_written{0};
static std::atomic<bool> g_wo_stopping{false};

static std::vector<uint8_t> g_gl_buf;
static ID3D11Texture2D *g_d3d_staging = nullptr;
static UINT g_d3d_w = 0, g_d3d_h = 0;

/* --- Pipe helpers --- */
static bool pipe_write_all(const void *data, size_t len) {
    if (g_pipe == INVALID_HANDLE_VALUE) return false;
    const uint8_t *p = (const uint8_t *)data;
    while (len > 0) {
        DWORD chunk = (len > 0x1000000u) ? 0x1000000u : (DWORD)len;
        DWORD wr = 0;
        if (!WriteFile(g_pipe, p, chunk, &wr, NULL) || wr == 0) {
            g_active.store(false);
            return false;
        }
        p += wr;
        len -= wr;
    }
    return true;
}

static void send_video_frame(uint32_t w, uint32_t h, uint32_t bottom_up, const void *bgra) {
    EnterCriticalSection(&g_cs);
    if (!g_active.load()) {
        LeaveCriticalSection(&g_cs);
        return;
    }
    uint32_t fidx = (uint32_t)g_frame_index.load();
    uint32_t pixel_bytes = w * h * 4u;

    ExeReelPacketHeader pkt;
    pkt.magic = EXEREEL_IPC_MAGIC;
    pkt.type = MSG_VIDEO_FRAME;
    pkt.payload_bytes = (uint32_t)sizeof(ExeReelVideoHeader) + pixel_bytes;

    ExeReelVideoHeader vh;
    vh.width = w;
    vh.height = h;
    vh.frame_index = fidx;
    vh.bottom_up = bottom_up;

    bool ok = pipe_write_all(&pkt, sizeof(pkt)) &&
              pipe_write_all(&vh, sizeof(vh)) &&
              pipe_write_all(bgra, pixel_bytes);

    if (ok) {
        g_frame_index.fetch_add(1);
    }
    LeaveCriticalSection(&g_cs);

    if (!ok || (g_cfg.max_frames > 0 && (fidx + 1) >= g_cfg.max_frames)) {
        g_active.store(false);
        ExitProcess(0);
    }
}

/* --- Virtual time calculation (exact frame_index / target_fps) --- */
static double get_virtual_sec() {
    uint64_t f = g_frame_index.load();
    double fps = (g_cfg.target_fps > 0) ? (double)g_cfg.target_fps : 60.0;
    return (double)f / fps;
}

/* --- Minimal safe inline/stub detour engine (x86 & x64) --- */
static size_t calc_copy_len(const uint8_t *code, size_t min_bytes) {
    size_t pos = 0;
#ifdef _WIN64
    while (pos < min_bytes) {
        uint8_t b = code[pos];
        if (b == 0x48 || b == 0x4C || b == 0x40 || b == 0x41 || b == 0x44 || b == 0x49) {
            uint8_t op = code[pos + 1];
            if (op == 0x89 || op == 0x8B || op == 0x8D) {
                uint8_t modrm = code[pos + 2];
                uint8_t mod = modrm >> 6;
                uint8_t rm = modrm & 7;
                size_t len = 3;
                if (mod != 3 && rm == 4) len++; /* SIB */
                if (mod == 1) len += 1;
                else if (mod == 2) len += 4;
                else if (mod == 0 && rm == 5) return 0; /* RIP-relative: cannot relocate naively */
                pos += len;
                continue;
            }
            if (op == 0x83 && (code[pos + 2] & 0xC0) == 0xC0) { pos += 4; continue; }
            if (op == 0x81 && (code[pos + 2] & 0xC0) == 0xC0) { pos += 7; continue; }
            if (op == 0xC1 && (code[pos + 2] & 0xC0) == 0xC0) { pos += 4; continue; }
            if (op == 0x63) {
                uint8_t modrm = code[pos + 2];
                size_t len = 3;
                if ((modrm >> 6) == 1) len += 1;
                else if ((modrm >> 6) == 2) len += 4;
                pos += len;
                continue;
            }
            if (op >= 0x50 && op <= 0x5F) { pos += 2; continue; }
            return 0;
        }
        if (b >= 0x50 && b <= 0x5F) { pos += 1; continue; }
        if (b == 0x90 || b == 0xCC) { pos += 1; continue; }
        if (b >= 0xB8 && b <= 0xBF) { pos += 5; continue; }
        if (b == 0x8B || b == 0x89 || b == 0x33 || b == 0x31) {
            uint8_t modrm = code[pos + 1];
            uint8_t mod = modrm >> 6;
            uint8_t rm = modrm & 7;
            size_t len = 2;
            if (mod != 3 && rm == 4) len++;
            if (mod == 1) len += 1;
            else if (mod == 2) len += 4;
            else if (mod == 0 && rm == 5) return 0;
            pos += len;
            continue;
        }
        if (b == 0x83 && (code[pos + 1] & 0xC0) == 0xC0) { pos += 3; continue; }
        return 0;
    }
#else
    while (pos < min_bytes) {
        uint8_t b = code[pos];
        if (b == 0x8B && code[pos + 1] == 0xFF) { pos += 2; continue; } /* mov edi, edi */
        if (b == 0x55 || (b >= 0x50 && b <= 0x5F) || b == 0x90) { pos += 1; continue; }
        if (b == 0x8B || b == 0x89 || b == 0x33 || b == 0x31) {
            uint8_t modrm = code[pos + 1];
            uint8_t mod = modrm >> 6;
            uint8_t rm = modrm & 7;
            size_t len = 2;
            if (mod != 3 && rm == 4) len++;
            if (mod == 1) len += 1;
            else if (mod == 2 || (mod == 0 && rm == 5)) len += 4;
            pos += len;
            continue;
        }
        if (b == 0x83 && (code[pos + 1] & 0xC0) == 0xC0) { pos += 3; continue; }
        if (b == 0x81 && (code[pos + 1] & 0xC0) == 0xC0) { pos += 6; continue; }
        if (b == 0x6A) { pos += 2; continue; }
        if (b == 0x68) { pos += 5; continue; }
        if (b >= 0xB8 && b <= 0xBF) { pos += 5; continue; }
        if (b == 0xA1) { pos += 5; continue; }
        if (b == 0xFF && (code[pos + 1] == 0x15 || code[pos + 1] == 0x25)) { pos += 6; continue; }
        return 0;
    }
#endif
    return pos;
}

static bool install_hook(void *target, void *detour, void **out_orig, bool need_orig) {
    if (!target || !detour) return false;
    uint8_t *p = (uint8_t *)target;

#ifdef _WIN64
    /* Case 1: Windows 10 x64 forwarder stub: 48 FF 25 disp32 OR FF 25 disp32 -> swap IAT slot atomically! */
    if ((p[0] == 0x48 && p[1] == 0xFF && p[2] == 0x25) || (p[0] == 0xFF && p[1] == 0x25)) {
        size_t hdr = (p[0] == 0x48) ? 3 : 2;
        int32_t disp = *(int32_t *)(p + hdr);
        void **slot = (void **)(p + hdr + 4 + disp);
        DWORD old_prot = 0;
        if (VirtualProtect(slot, sizeof(void *), PAGE_READWRITE, &old_prot)) {
            if (out_orig) *out_orig = *slot;
            *slot = detour;
            VirtualProtect(slot, sizeof(void *), old_prot, &old_prot);
            return true;
        }
        return false;
    }

    /* Case 2: Standard x64 function -> 14-byte absolute jump (FF 25 00 00 00 00 <addr64>) */
    uint8_t *tramp = nullptr;
    if (need_orig) {
        size_t copy_len = calc_copy_len(p, 14);
        if (copy_len == 0) return false;
        tramp = (uint8_t *)VirtualAlloc(NULL, 64, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
        if (!tramp) return false;
        memcpy(tramp, p, copy_len);
        tramp[copy_len + 0] = 0xFF;
        tramp[copy_len + 1] = 0x25;
        *(uint32_t *)(tramp + copy_len + 2) = 0;
        *(uint64_t *)(tramp + copy_len + 6) = (uint64_t)(p + copy_len);
        FlushInstructionCache(GetCurrentProcess(), tramp, 64);
        if (out_orig) *out_orig = tramp;
    }

    DWORD old_prot = 0;
    if (!VirtualProtect(p, 14, PAGE_EXECUTE_READWRITE, &old_prot)) return false;
    p[0] = 0xFF;
    p[1] = 0x25;
    *(uint32_t *)(p + 2) = 0;
    *(uint64_t *)(p + 6) = (uint64_t)detour;
    VirtualProtect(p, 14, old_prot, &old_prot);
    FlushInstructionCache(GetCurrentProcess(), p, 14);
    return true;
#else
    /* Case 1: Windows x86 forwarder stub: FF 25 imm32 -> swap IAT slot atomically! */
    if (p[0] == 0xFF && p[1] == 0x25) {
        void **slot = *(void ***)(p + 2);
        DWORD old_prot = 0;
        if (VirtualProtect(slot, sizeof(void *), PAGE_READWRITE, &old_prot)) {
            if (out_orig) *out_orig = *slot;
            *slot = detour;
            VirtualProtect(slot, sizeof(void *), old_prot, &old_prot);
            return true;
        }
        return false;
    }

    /* Case 2: Standard x86 function -> 5-byte E9 rel32 jump */
    uint8_t *tramp = nullptr;
    if (need_orig) {
        size_t copy_len = calc_copy_len(p, 5);
        if (copy_len == 0) return false;
        tramp = (uint8_t *)VirtualAlloc(NULL, 64, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
        if (!tramp) return false;
        memcpy(tramp, p, copy_len);
        tramp[copy_len] = 0xE9;
        *(int32_t *)(tramp + copy_len + 1) = (int32_t)((p + copy_len) - (tramp + copy_len + 5));
        FlushInstructionCache(GetCurrentProcess(), tramp, 64);
        if (out_orig) *out_orig = tramp;
    }

    DWORD old_prot = 0;
    if (!VirtualProtect(p, 5, PAGE_EXECUTE_READWRITE, &old_prot)) return false;
    p[0] = 0xE9;
    *(int32_t *)(p + 1) = (int32_t)((uint8_t *)detour - (p + 5));
    VirtualProtect(p, 5, old_prot, &old_prot);
    FlushInstructionCache(GetCurrentProcess(), p, 5);
    return true;
#endif
}

/* --- Hooked Time APIs (virtual clock on app thread; real clock inside driver/SwapBuffers/worker threads!) --- */
typedef DWORD (WINAPI *PFN_timeGetTime)(void);
typedef DWORD (WINAPI *PFN_GetTickCount)(void);
typedef ULONGLONG (WINAPI *PFN_GetTickCount64)(void);
typedef BOOL (WINAPI *PFN_QueryPerformanceCounter)(LARGE_INTEGER *);
typedef void (WINAPI *PFN_Sleep)(DWORD);

static PFN_timeGetTime             orig_timeGetTime = nullptr;
static PFN_GetTickCount            orig_GetTickCount = nullptr;
static PFN_GetTickCount64          orig_GetTickCount64 = nullptr;
static PFN_QueryPerformanceCounter orig_QPC = nullptr;
static PFN_Sleep                   orig_Sleep = nullptr;

static std::atomic<DWORD> g_render_tid{0};
static thread_local bool tl_in_swap = false;

static bool use_virtual_clock() {
    if (!g_active.load() || tl_in_swap) return false;
    DWORD rtid = g_render_tid.load(std::memory_order_relaxed);
    if (rtid != 0 && GetCurrentThreadId() != rtid) return false;
    return true;
}

static DWORD WINAPI hook_timeGetTime(void) {
    if (!use_virtual_clock() && orig_timeGetTime) return orig_timeGetTime();
    return g_tick_base + (DWORD)(get_virtual_sec() * 1000.0);
}

static DWORD WINAPI hook_GetTickCount(void) {
    if (!use_virtual_clock() && orig_GetTickCount) return orig_GetTickCount();
    return g_tick_base + (DWORD)(get_virtual_sec() * 1000.0);
}

static ULONGLONG WINAPI hook_GetTickCount64(void) {
    if (!use_virtual_clock() && orig_GetTickCount64) return orig_GetTickCount64();
    return (ULONGLONG)g_tick_base + (ULONGLONG)(get_virtual_sec() * 1000.0);
}

static BOOL WINAPI hook_QueryPerformanceCounter(LARGE_INTEGER *lpPerformanceCount) {
    if (!use_virtual_clock() && orig_QPC) return orig_QPC(lpPerformanceCount);
    if (lpPerformanceCount) {
        static thread_local uint64_t tl_qpc_frame = UINT64_MAX;
        static thread_local uint32_t tl_qpc_polls = 0;
        uint64_t cur_frame = g_frame_index.load(std::memory_order_relaxed);
        if (cur_frame != tl_qpc_frame) {
            tl_qpc_frame = cur_frame;
            tl_qpc_polls = 0;
        } else {
            tl_qpc_polls++;
        }
        LONGLONG extra = 0;
        if (tl_qpc_polls >= 4) {
            extra = (LONGLONG)(tl_qpc_polls - 3) * (g_qpc_freq.QuadPart / 10000);
        }
        lpPerformanceCount->QuadPart = g_qpc_base.QuadPart +
            (LONGLONG)(get_virtual_sec() * (double)g_qpc_freq.QuadPart) + extra;
    }
    return TRUE;
}

static void WINAPI hook_Sleep(DWORD dwMilliseconds) {
    if (!use_virtual_clock() && orig_Sleep) {
        orig_Sleep(dwMilliseconds);
        return;
    }
    /* Eliminate artificial frame-loop sleeps during offline capture */
    SwitchToThread();
}

/* --- Hooked Window / Display APIs (keeps target app invisible in background during offline capture) --- */
typedef int  (WINAPI *PFN_GetSystemMetrics)(int);
typedef HWND (WINAPI *PFN_CreateWindowExA)(DWORD, LPCSTR, LPCSTR, DWORD, int, int, int, int, HWND, HMENU, HINSTANCE, LPVOID);
typedef HWND (WINAPI *PFN_CreateWindowExW)(DWORD, LPCWSTR, LPCWSTR, DWORD, int, int, int, int, HWND, HMENU, HINSTANCE, LPVOID);
typedef BOOL (WINAPI *PFN_ShowWindow)(HWND, int);
typedef LONG (WINAPI *PFN_ChangeDisplaySettingsA)(DEVMODEA *, DWORD);
typedef LONG (WINAPI *PFN_ChangeDisplaySettingsW)(DEVMODEW *, DWORD);

static PFN_GetSystemMetrics       orig_GetSystemMetrics = nullptr;
static PFN_CreateWindowExA        orig_CreateWindowExA = nullptr;
static PFN_CreateWindowExW        orig_CreateWindowExW = nullptr;
static PFN_ShowWindow             orig_ShowWindow = nullptr;
static PFN_ChangeDisplaySettingsA orig_ChangeDisplaySettingsA = nullptr;
static PFN_ChangeDisplaySettingsW orig_ChangeDisplaySettingsW = nullptr;

static void make_window_background_invisible(HWND hwnd) {
    if (!hwnd || !IsWindow(hwnd)) return;
    if (GetParent(hwnd) != NULL) return;
    LONG_PTR ex = GetWindowLongPtrA(hwnd, GWL_EXSTYLE);
    ex |= (WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE);
    ex &= ~(LONG_PTR)WS_EX_APPWINDOW;
    SetWindowLongPtrA(hwnd, GWL_EXSTYLE, ex);
    SetLayeredWindowAttributes(hwnd, 0, 0, LWA_ALPHA);
    SetWindowPos(hwnd, HWND_BOTTOM, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOSENDCHANGING);
}

static int WINAPI hook_GetSystemMetrics(int nIndex) {
    if (g_cfg.force_w > 0 && nIndex == SM_CXSCREEN) return (int)g_cfg.force_w;
    if (g_cfg.force_h > 0 && nIndex == SM_CYSCREEN) return (int)g_cfg.force_h;
    return orig_GetSystemMetrics ? orig_GetSystemMetrics(nIndex) : 0;
}

static HWND WINAPI hook_CreateWindowExA(DWORD dwExStyle, LPCSTR lpClassName, LPCSTR lpWindowName,
                                        DWORD dwStyle, int X, int Y, int nWidth, int nHeight,
                                        HWND hWndParent, HMENU hMenu, HINSTANCE hInstance, LPVOID lpParam) {
    bool is_top = (hWndParent == NULL && !(dwStyle & WS_CHILD));
    if (is_top && g_active.load()) {
        dwExStyle |= (WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE);
        dwExStyle &= ~(DWORD)WS_EX_APPWINDOW;
    }
    HWND hw = orig_CreateWindowExA ? orig_CreateWindowExA(dwExStyle, lpClassName, lpWindowName, dwStyle,
                                                          X, Y, nWidth, nHeight, hWndParent, hMenu, hInstance, lpParam)
                                   : NULL;
    if (hw && is_top && g_active.load()) {
        make_window_background_invisible(hw);
    }
    return hw;
}

static HWND WINAPI hook_CreateWindowExW(DWORD dwExStyle, LPCWSTR lpClassName, LPCWSTR lpWindowName,
                                        DWORD dwStyle, int X, int Y, int nWidth, int nHeight,
                                        HWND hWndParent, HMENU hMenu, HINSTANCE hInstance, LPVOID lpParam) {
    bool is_top = (hWndParent == NULL && !(dwStyle & WS_CHILD));
    if (is_top && g_active.load()) {
        dwExStyle |= (WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE);
        dwExStyle &= ~(DWORD)WS_EX_APPWINDOW;
    }
    HWND hw = orig_CreateWindowExW ? orig_CreateWindowExW(dwExStyle, lpClassName, lpWindowName, dwStyle,
                                                          X, Y, nWidth, nHeight, hWndParent, hMenu, hInstance, lpParam)
                                   : NULL;
    if (hw && is_top && g_active.load()) {
        make_window_background_invisible(hw);
    }
    return hw;
}

static BOOL WINAPI hook_ShowWindow(HWND hWnd, int nCmdShow) {
    if (g_active.load() && hWnd && GetParent(hWnd) == NULL) {
        make_window_background_invisible(hWnd);
        if (nCmdShow != SW_HIDE) nCmdShow = SW_SHOWNOACTIVATE;
    }
    return orig_ShowWindow ? orig_ShowWindow(hWnd, nCmdShow) : TRUE;
}

static LONG WINAPI hook_ChangeDisplaySettingsA(DEVMODEA *lpDevMode, DWORD dwFlags) {
    if (g_active.load() && (dwFlags & CDS_FULLSCREEN)) return DISP_CHANGE_SUCCESSFUL;
    return orig_ChangeDisplaySettingsA ? orig_ChangeDisplaySettingsA(lpDevMode, dwFlags) : DISP_CHANGE_SUCCESSFUL;
}

static LONG WINAPI hook_ChangeDisplaySettingsW(DEVMODEW *lpDevMode, DWORD dwFlags) {
    if (g_active.load() && (dwFlags & CDS_FULLSCREEN)) return DISP_CHANGE_SUCCESSFUL;
    return orig_ChangeDisplaySettingsW ? orig_ChangeDisplaySettingsW(lpDevMode, dwFlags) : DISP_CHANGE_SUCCESSFUL;
}

/* --- Hooked WinMM WaveOut Audio APIs --- */
static void notify_waveout_done(LPWAVEHDR pwh) {
    DWORD cb_type = g_wo_fdw & CALLBACK_TYPEMASK;
    if (!g_wo_cb) return;
    if (cb_type == CALLBACK_EVENT) {
        SetEvent((HANDLE)g_wo_cb);
    } else if (cb_type == CALLBACK_FUNCTION) {
        typedef void (CALLBACK *PFN_WO_CB)(HWAVEOUT, UINT, DWORD_PTR, DWORD_PTR, DWORD_PTR);
        ((PFN_WO_CB)g_wo_cb)(DUMMY_WAVEOUT, WOM_DONE, g_wo_inst, (DWORD_PTR)pwh, 0);
    } else if (cb_type == CALLBACK_WINDOW) {
        PostMessageA((HWND)g_wo_cb, MM_WOM_DONE, (WPARAM)DUMMY_WAVEOUT, (LPARAM)pwh);
    } else if (cb_type == CALLBACK_THREAD) {
        PostThreadMessageA((DWORD)g_wo_cb, MM_WOM_DONE, (WPARAM)DUMMY_WAVEOUT, (LPARAM)pwh);
    }
}

static MMRESULT WINAPI hook_waveOutOpen(LPHWAVEOUT phwo, UINT /*uDeviceID*/, LPCWAVEFORMATEX pwfx,
                                        DWORD_PTR dwCallback, DWORD_PTR dwInstance, DWORD fdwOpen) {
    if (phwo) *phwo = DUMMY_WAVEOUT;
    g_wo_cb = dwCallback;
    g_wo_inst = dwInstance;
    g_wo_fdw = fdwOpen;
    g_audio_bytes_written.store(0, std::memory_order_relaxed);
    g_wo_stopping.store(false, std::memory_order_relaxed);
    if (pwfx && g_cfg.capture_audio) {
        EnterCriticalSection(&g_cs);
        g_afmt.sample_rate = pwfx->nSamplesPerSec;
        g_afmt.channels = pwfx->nChannels;
        g_afmt.bits_per_sample = pwfx->wBitsPerSample;
        g_afmt.is_float = (pwfx->wFormatTag == WAVE_FORMAT_IEEE_FLOAT) ? 1 : 0;
        g_afmt.block_align = pwfx->nBlockAlign;
        g_have_audio_fmt = true;

        ExeReelPacketHeader pkt;
        pkt.magic = EXEREEL_IPC_MAGIC;
        pkt.type = MSG_AUDIO_FORMAT;
        pkt.payload_bytes = (uint32_t)sizeof(g_afmt);
        pipe_write_all(&pkt, sizeof(pkt));
        pipe_write_all(&g_afmt, sizeof(g_afmt));
        LeaveCriticalSection(&g_cs);
    }
    if ((fdwOpen & CALLBACK_TYPEMASK) == CALLBACK_FUNCTION && dwCallback) {
        typedef void (CALLBACK *PFN_WO_CB)(HWAVEOUT, UINT, DWORD_PTR, DWORD_PTR, DWORD_PTR);
        ((PFN_WO_CB)dwCallback)(DUMMY_WAVEOUT, WOM_OPEN, dwInstance, 0, 0);
    } else if ((fdwOpen & CALLBACK_TYPEMASK) == CALLBACK_WINDOW && dwCallback) {
        PostMessageA((HWND)dwCallback, MM_WOM_OPEN, (WPARAM)DUMMY_WAVEOUT, 0);
    } else if ((fdwOpen & CALLBACK_TYPEMASK) == CALLBACK_THREAD && dwCallback) {
        PostThreadMessageA((DWORD)dwCallback, MM_WOM_OPEN, (WPARAM)DUMMY_WAVEOUT, 0);
    }
    return MMSYSERR_NOERROR;
}

static MMRESULT WINAPI hook_waveOutPrepareHeader(HWAVEOUT, LPWAVEHDR pwh, UINT) {
    if (pwh) pwh->dwFlags |= WHDR_PREPARED;
    return MMSYSERR_NOERROR;
}

static MMRESULT WINAPI hook_waveOutUnprepareHeader(HWAVEOUT, LPWAVEHDR pwh, UINT) {
    if (pwh) pwh->dwFlags &= ~WHDR_PREPARED;
    return MMSYSERR_NOERROR;
}

static MMRESULT WINAPI hook_waveOutWrite(HWAVEOUT, LPWAVEHDR pwh, UINT) {
    if (pwh && pwh->lpData && pwh->dwBufferLength > 0) {
        if (g_cfg.capture_audio) {
            EnterCriticalSection(&g_cs);
            ExeReelPacketHeader pkt;
            pkt.magic = EXEREEL_IPC_MAGIC;
            pkt.type = MSG_AUDIO_DATA;
            pkt.payload_bytes = (uint32_t)sizeof(ExeReelAudioChunk) + pwh->dwBufferLength;

            ExeReelAudioChunk ch;
            ch.flags = pwh->dwFlags;
            ch.loops = pwh->dwLoops;
            ch.data_bytes = pwh->dwBufferLength;

            pipe_write_all(&pkt, sizeof(pkt));
            pipe_write_all(&ch, sizeof(ch));
            pipe_write_all(pwh->lpData, pwh->dwBufferLength);
            LeaveCriticalSection(&g_cs);
        }

        uint64_t total_bytes = g_audio_bytes_written.fetch_add(pwh->dwBufferLength, std::memory_order_relaxed) + pwh->dwBufferLength;
        pwh->dwFlags &= ~WHDR_INQUEUE;
        pwh->dwFlags |= WHDR_DONE;

        double bytes_per_sec = (double)g_afmt.sample_rate * (double)(g_afmt.block_align ? g_afmt.block_align : 4);
        double audio_sec = (bytes_per_sec > 0.0) ? ((double)total_bytes / bytes_per_sec) : 0.0;
        uint64_t last_f = g_frame_index.load(std::memory_order_relaxed);
        uint32_t stall_ms = 0;
        while (g_active.load() && !g_wo_stopping.load(std::memory_order_relaxed) && audio_sec > get_virtual_sec() + 0.12) {
            if (orig_Sleep) orig_Sleep(2);
            else SwitchToThread();
            uint64_t cur_f = g_frame_index.load(std::memory_order_relaxed);
            if (cur_f != last_f) {
                last_f = cur_f;
                stall_ms = 0;
            } else {
                stall_ms += 2;
                if (stall_ms >= 500) break;
            }
        }
        notify_waveout_done(pwh);
    }
    return MMSYSERR_NOERROR;
}

static MMRESULT WINAPI hook_waveOutGetPosition(HWAVEOUT, LPMMTIME pmmt, UINT) {
    if (!pmmt) return MMSYSERR_INVALPARAM;
    double sec = get_virtual_sec();
    uint64_t samples = (uint64_t)(sec * (double)g_afmt.sample_rate);
    if (pmmt->wType == TIME_BYTES) {
        pmmt->u.cb = (DWORD)(samples * (uint64_t)g_afmt.block_align);
    } else if (pmmt->wType == TIME_MS) {
        pmmt->u.ms = (DWORD)(sec * 1000.0);
    } else {
        pmmt->wType = TIME_SAMPLES;
        pmmt->u.sample = (DWORD)samples;
    }
    return MMSYSERR_NOERROR;
}

static MMRESULT WINAPI hook_waveOutReset(HWAVEOUT) {
    g_wo_stopping.store(true, std::memory_order_relaxed);
    if ((g_wo_fdw & CALLBACK_TYPEMASK) == CALLBACK_EVENT && g_wo_cb)
        SetEvent((HANDLE)g_wo_cb);
    return MMSYSERR_NOERROR;
}

static MMRESULT WINAPI hook_waveOutClose(HWAVEOUT) {
    g_wo_stopping.store(true, std::memory_order_relaxed);
    if ((g_wo_fdw & CALLBACK_TYPEMASK) == CALLBACK_EVENT && g_wo_cb)
        SetEvent((HANDLE)g_wo_cb);
    return MMSYSERR_NOERROR;
}

/* --- Hooked OpenGL SwapBuffers --- */
typedef BOOL (WINAPI *PFN_SwapBuffers)(HDC);
static PFN_SwapBuffers orig_SwapBuffers = nullptr;
typedef void (APIENTRY *PFN_glGetIntegerv)(GLenum, GLint *);
typedef void (APIENTRY *PFN_glReadPixels)(GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, GLvoid *);
typedef void (APIENTRY *PFN_glReadBuffer)(GLenum);
static PFN_glGetIntegerv p_glGetIntegerv = nullptr;
static PFN_glReadPixels p_glReadPixels = nullptr;
static PFN_glReadBuffer p_glReadBuffer = nullptr;

typedef void (APIENTRY *PFN_glFinish)(void);
static PFN_glFinish p_glFinish = nullptr;

static BOOL WINAPI hook_SwapBuffers(HDC hdc) {
    if (!tl_in_swap && g_active.load()) {
        tl_in_swap = true;
        if (g_render_tid.load(std::memory_order_relaxed) == 0) {
            g_render_tid.store(GetCurrentThreadId(), std::memory_order_relaxed);
            HWND w = WindowFromDC(hdc);
            if (w) make_window_background_invisible(w);
        }
        if (!p_glReadPixels) {
            HMODULE hgl = GetModuleHandleA("opengl32.dll");
            if (hgl) {
                p_glGetIntegerv = (PFN_glGetIntegerv)GetProcAddress(hgl, "glGetIntegerv");
                p_glReadPixels  = (PFN_glReadPixels)GetProcAddress(hgl, "glReadPixels");
                p_glReadBuffer  = (PFN_glReadBuffer)GetProcAddress(hgl, "glReadBuffer");
                p_glFinish      = (PFN_glFinish)GetProcAddress(hgl, "glFinish");
            }
        }
        if (p_glGetIntegerv && p_glReadPixels) {
            GLint vp[4] = {0, 0, 0, 0};
            p_glGetIntegerv(GL_VIEWPORT, vp);
            if (vp[2] > 0 && vp[3] > 0) {
                size_t bytes = (size_t)vp[2] * (size_t)vp[3] * 4u;
                if (g_gl_buf.size() != bytes) g_gl_buf.resize(bytes);
                if (p_glFinish) p_glFinish();
                if (p_glReadBuffer) p_glReadBuffer(GL_BACK);
                p_glReadPixels(vp[0], vp[1], vp[2], vp[3], GL_BGRA, GL_UNSIGNED_BYTE, g_gl_buf.data());
                send_video_frame((uint32_t)vp[2], (uint32_t)vp[3], 1 /* bottom-up */, g_gl_buf.data());
            }
        }
        /* Skip DWM present stall during offline render; backbuffer is ready immediately for next frame */
        (void)hdc;
        tl_in_swap = false;
        return TRUE;
    }
    return orig_SwapBuffers ? orig_SwapBuffers(hdc) : TRUE;
}

/* --- Hooked Direct3D 11 IDXGISwapChain::Present --- */
typedef HRESULT (STDMETHODCALLTYPE *PFN_Present)(IDXGISwapChain *, UINT, UINT);
static PFN_Present orig_Present = nullptr;

static HRESULT STDMETHODCALLTYPE hook_Present(IDXGISwapChain *sc, UINT sync_interval, UINT flags) {
    if (!tl_in_swap && g_active.load() && sc) {
        tl_in_swap = true;
        if (g_render_tid.load(std::memory_order_relaxed) == 0)
            g_render_tid.store(GetCurrentThreadId(), std::memory_order_relaxed);
        ID3D11Texture2D *bb = nullptr;
        if (SUCCEEDED(sc->GetBuffer(0, __uuidof(ID3D11Texture2D), (void **)&bb))) {
            D3D11_TEXTURE2D_DESC desc = {};
            bb->GetDesc(&desc);
            ID3D11Device *dev = nullptr;
            bb->GetDevice(&dev);
            ID3D11DeviceContext *ctx = nullptr;
            if (dev) dev->GetImmediateContext(&ctx);
            if (dev && ctx && desc.Width > 0 && desc.Height > 0) {
                if (!g_d3d_staging || g_d3d_w != desc.Width || g_d3d_h != desc.Height) {
                    if (g_d3d_staging) { g_d3d_staging->Release(); g_d3d_staging = nullptr; }
                    D3D11_TEXTURE2D_DESC st = desc;
                    st.Usage = D3D11_USAGE_STAGING;
                    st.BindFlags = 0;
                    st.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
                    st.MiscFlags = 0;
                    st.SampleDesc.Count = 1;
                    st.SampleDesc.Quality = 0;
                    if (SUCCEEDED(dev->CreateTexture2D(&st, NULL, &g_d3d_staging))) {
                        g_d3d_w = desc.Width;
                        g_d3d_h = desc.Height;
                    }
                }
                if (g_d3d_staging) {
                    ctx->CopyResource(g_d3d_staging, bb);
                    D3D11_MAPPED_SUBRESOURCE map = {};
                    if (SUCCEEDED(ctx->Map(g_d3d_staging, 0, D3D11_MAP_READ, 0, &map))) {
                        size_t row = (size_t)desc.Width * 4u;
                        if (g_gl_buf.size() != row * desc.Height) g_gl_buf.resize(row * desc.Height);
                        const uint8_t *src = (const uint8_t *)map.pData;
                        bool rgba_order = (desc.Format == DXGI_FORMAT_R8G8B8A8_UNORM ||
                                           desc.Format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB);
                        for (UINT y = 0; y < desc.Height; y++) {
                            const uint8_t *sr = src + (size_t)y * map.RowPitch;
                            uint8_t *dr = g_gl_buf.data() + (size_t)y * row;
                            if (!rgba_order) {
                                memcpy(dr, sr, row);
                            } else {
                                for (UINT x = 0; x < desc.Width; x++) {
                                    dr[x * 4 + 0] = sr[x * 4 + 2];
                                    dr[x * 4 + 1] = sr[x * 4 + 1];
                                    dr[x * 4 + 2] = sr[x * 4 + 0];
                                    dr[x * 4 + 3] = sr[x * 4 + 3];
                                }
                            }
                        }
                        ctx->Unmap(g_d3d_staging, 0);
                        send_video_frame(desc.Width, desc.Height, 0 /* top-down */, g_gl_buf.data());
                    }
                }
            }
            if (ctx) ctx->Release();
            if (dev) dev->Release();
            bb->Release();
        }
        HRESULT hr = orig_Present ? orig_Present(sc, 0 /* no VSync stall */, flags) : S_OK;
        tl_in_swap = false;
        return hr;
    }
    return orig_Present ? orig_Present(sc, 0 /* no VSync stall */, flags) : S_OK;
}

static void try_hook_d3d11_present() {
    HMODULE hd3d = LoadLibraryA("d3d11.dll");
    if (!hd3d) return;
    typedef HRESULT (WINAPI *PFN_Create)(IDXGIAdapter*, D3D_DRIVER_TYPE, HMODULE, UINT,
                                         const D3D_FEATURE_LEVEL*, UINT, UINT,
                                         const DXGI_SWAP_CHAIN_DESC*, IDXGISwapChain**,
                                         ID3D11Device**, D3D_FEATURE_LEVEL*, ID3D11DeviceContext**);
    auto fn = (PFN_Create)GetProcAddress(hd3d, "D3D11CreateDeviceAndSwapChain");
    if (!fn) return;

    HWND dummy = CreateWindowExA(0, "STATIC", "", WS_POPUP, 0, 0, 16, 16, NULL, NULL, NULL, NULL);
    if (!dummy) return;

    DXGI_SWAP_CHAIN_DESC sd = {};
    sd.BufferCount = 1;
    sd.BufferDesc.Width = 16;
    sd.BufferDesc.Height = 16;
    sd.BufferDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.OutputWindow = dummy;
    sd.SampleDesc.Count = 1;
    sd.Windowed = TRUE;

    IDXGISwapChain *sc = nullptr;
    ID3D11Device *dev = nullptr;
    ID3D11DeviceContext *ctx = nullptr;
    D3D_FEATURE_LEVEL fl;
    if (SUCCEEDED(fn(NULL, D3D_DRIVER_TYPE_HARDWARE, NULL, 0, NULL, 0, D3D11_SDK_VERSION, &sd, &sc, &dev, &fl, &ctx))) {
        void **vtable = *(void ***)sc;
        void *present_addr = vtable[8]; /* IDXGISwapChain::Present */
        install_hook(present_addr, (void *)hook_Present, (void **)&orig_Present, true);
        sc->Release();
        ctx->Release();
        dev->Release();
    }
    DestroyWindow(dummy);
}

#pragma comment(lib, "winmm.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "opengl32.lib")

/* Force static DLL load by the OS loader before DllMain (avoids LoadLibrary under Loader Lock) */
static void * volatile g_import_anchors[] = {
    (void *)&timeGetTime,
    (void *)&SwapBuffers,
    (void *)&GetSystemMetrics,
    (void *)&glGetIntegerv
};

static DWORD WINAPI d3d11_hook_thread(LPVOID) {
    /* Wait briefly for loader lock release, then hook D3D11 Present if the app uses D3D11 */
    if (orig_Sleep) orig_Sleep(50);
    for (int i = 0; i < 60 && g_active.load(); i++) {
        if (GetModuleHandleA("d3d11.dll")) {
            try_hook_d3d11_present();
            break;
        }
        if (orig_Sleep) orig_Sleep(50);
    }
    return 0;
}

static void init_hooks() {
    (void)g_import_anchors;
    InitializeCriticalSection(&g_cs);
    QueryPerformanceFrequency(&g_qpc_freq);
    QueryPerformanceCounter(&g_qpc_base);

    char pipe_name[128];
    snprintf(pipe_name, sizeof(pipe_name), "\\\\.\\pipe\\ExeReel_%lu", GetCurrentProcessId());
    for (int tries = 0; tries < 50; tries++) {
        g_pipe = CreateFileA(pipe_name, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
        if (g_pipe != INVALID_HANDLE_VALUE) break;
        Sleep(20);
    }
    if (g_pipe == INVALID_HANDLE_VALUE) return;

    DWORD rd = 0;
    if (!ReadFile(g_pipe, &g_cfg, sizeof(g_cfg), &rd, NULL) || rd != sizeof(g_cfg) || g_cfg.magic != EXEREEL_IPC_MAGIC) {
        CloseHandle(g_pipe);
        g_pipe = INVALID_HANDLE_VALUE;
        return;
    }

    /* All modules below are already loaded via PE import table (safe under DllMain) */
    HMODULE hWinmm = GetModuleHandleA("winmm.dll");
    HMODULE hK32   = GetModuleHandleA("kernel32.dll");
    HMODULE hGdi32 = GetModuleHandleA("gdi32.dll");
    HMODULE hU32   = GetModuleHandleA("user32.dll");

    if (hWinmm) {
        install_hook(GetProcAddress(hWinmm, "timeGetTime"), (void *)hook_timeGetTime, (void **)&orig_timeGetTime, true);
        if (g_cfg.capture_audio) {
            install_hook(GetProcAddress(hWinmm, "waveOutOpen"),            (void *)hook_waveOutOpen, nullptr, false);
            install_hook(GetProcAddress(hWinmm, "waveOutPrepareHeader"),   (void *)hook_waveOutPrepareHeader, nullptr, false);
            install_hook(GetProcAddress(hWinmm, "waveOutUnprepareHeader"), (void *)hook_waveOutUnprepareHeader, nullptr, false);
            install_hook(GetProcAddress(hWinmm, "waveOutWrite"),           (void *)hook_waveOutWrite, nullptr, false);
            install_hook(GetProcAddress(hWinmm, "waveOutGetPosition"),     (void *)hook_waveOutGetPosition, nullptr, false);
            install_hook(GetProcAddress(hWinmm, "waveOutReset"),           (void *)hook_waveOutReset, nullptr, false);
            install_hook(GetProcAddress(hWinmm, "waveOutClose"),           (void *)hook_waveOutClose, nullptr, false);
        }
    }
    if (hK32) {
        install_hook(GetProcAddress(hK32, "GetTickCount"),            (void *)hook_GetTickCount, (void **)&orig_GetTickCount, true);
        install_hook(GetProcAddress(hK32, "GetTickCount64"),          (void *)hook_GetTickCount64, (void **)&orig_GetTickCount64, true);
        install_hook(GetProcAddress(hK32, "QueryPerformanceCounter"), (void *)hook_QueryPerformanceCounter, (void **)&orig_QPC, true);
        install_hook(GetProcAddress(hK32, "Sleep"),                   (void *)hook_Sleep, (void **)&orig_Sleep, true);
    }
    if (hU32) {
        if (g_cfg.force_w > 0 || g_cfg.force_h > 0)
            install_hook(GetProcAddress(hU32, "GetSystemMetrics"), (void *)hook_GetSystemMetrics, (void **)&orig_GetSystemMetrics, true);
        install_hook(GetProcAddress(hU32, "CreateWindowExA"),        (void *)hook_CreateWindowExA,        (void **)&orig_CreateWindowExA, true);
        install_hook(GetProcAddress(hU32, "CreateWindowExW"),        (void *)hook_CreateWindowExW,        (void **)&orig_CreateWindowExW, true);
        install_hook(GetProcAddress(hU32, "ShowWindow"),             (void *)hook_ShowWindow,             (void **)&orig_ShowWindow, true);
        install_hook(GetProcAddress(hU32, "ChangeDisplaySettingsA"), (void *)hook_ChangeDisplaySettingsA, (void **)&orig_ChangeDisplaySettingsA, true);
        install_hook(GetProcAddress(hU32, "ChangeDisplaySettingsW"), (void *)hook_ChangeDisplaySettingsW, (void **)&orig_ChangeDisplaySettingsW, true);
    }
    if (hGdi32) {
        install_hook(GetProcAddress(hGdi32, "SwapBuffers"), (void *)hook_SwapBuffers, (void **)&orig_SwapBuffers, true);
    }

    g_active.store(true);
    /* Hook D3D11 Present on a worker thread outside Loader Lock if the app loads d3d11.dll */
    HANDLE ht = CreateThread(NULL, 0, d3d11_hook_thread, NULL, 0, NULL);
    if (ht) CloseHandle(ht);
}

BOOL WINAPI DllMain(HINSTANCE hinst, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(hinst);
        init_hooks();
    } else if (reason == DLL_PROCESS_DETACH) {
        g_active.store(false);
        if (g_pipe != INVALID_HANDLE_VALUE) {
            CloseHandle(g_pipe);
            g_pipe = INVALID_HANDLE_VALUE;
        }
    }
    return TRUE;
}
