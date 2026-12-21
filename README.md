```text
    ____  ___    __  ___      __  ___    __  ___
   / __ \/   |  /  |/  /     / / /   |  /  |/  /
  / /_/ / /| | / /|_/ / __  / / / /| | / /|_/ / 
 / _, _/ ___ |/ /  / / / /_/ / / ___ |/ /  / /  
/_/ |_/_/  |_/_/  /_/  \____/_/_/  |_/_/  /_/   

              - TASTE THE DIFFERENCE -
===============================================================================
  TITLE    : ExeReel
  CATEGORY : Standalone Windows MP4 Recorder / Capture Tool (x64)
  AUTHOR   : Code by mr.buck - Ram Jam
  VERSION  : v2.0
  SIZE     : ~572 KB (single standalone executable, zero external dependencies)
  TARGETS  : Any Windows 32-bit / 64-bit .exe (4K/64K Intros, Demos, Games)
===============================================================================
```

## 1. Overview
**ExeReel** is a single-file, zero-dependency 64-bit Windows capture tool that launches any `.exe` — demoscene 4K/64K intros (including Crinkler-packed 32-bit binaries), demos, games, or desktop apps — and encodes a clean, standard **MP4 (H.264 + AAC)** ready for YouTube, archival, or sharing.  
Zero FFmpeg, zero Python, zero VCRedist DLLs, zero external files.

## 2. Capture Engines
ExeReel ships with **two built-in capture engines** to deliver rock-solid results on both older integrated GPUs and high-end graphics cards:

- **Engine `[1]` — Frame-Exact Offline Capture (Virtual Clock — OpenGL & Direct3D 11):**
  - Automatically detects 32-bit or 64-bit executables and attaches an embedded hook module (`hook32.dll` / `hook64.dll`, cleaned up automatically on exit).
  - Virtualizes application time (`timeGetTime`, `GetTickCount`, `GetTickCount64`, `QueryPerformanceCounter`, `Sleep`, `waveOutGetPosition`) and reads every frame directly from the GPU on `SwapBuffers` / `IDXGISwapChain::Present` alongside exact WinMM `waveOut` audio.
  - Runs the target application **invisibly in the background** (no fullscreen takeover, no monitor resolution flicker, no desktop interruption) while displaying a live progress bar, percentage, and ETA.
  - Guarantees locked **60 FPS / 120 FPS** output with zero stutter and zero dropped frames, even if your GPU renders at 2 FPS in real time.

- **Engine `[2]` — Real-Time Capture (DXGI + WASAPI Loopback + GPU H.264):**
  - Works with **any** Windows executable, game, or graphics/audio engine (OpenGL, DirectX 9/10/11/12, Vulkan, GDI, FMOD, XAudio2, DirectSound, WASAPI).
  - Asynchronous multi-threaded capture/encode pipeline with hardware H.264 acceleration (**Intel Quick Sync**, **NVIDIA NVENC**, **AMD AMF**) and automatic software fallback.
  - Supports **Target Application Window Only** mode with dynamic per-frame client-area tracking, aspect-ratio preservation, and a multi-layer anti-desktop-flash guard on `F11` / `Alt+Enter` fullscreen toggles.

## 3. Usage, Controls & Requirements
**Quick Start:**
- Double-click `ExeReel.exe` (or run from Command Prompt / PowerShell) and enter or drag-and-drop the path to any `.exe`.
- Or drag any `.exe` directly onto `ExeReel.exe` / launch from CLI:
  ```bat
  ExeReel.exe path\to\program.exe
  ```

**Interactive Options:**
- **Stop Modes:** Until target `.exe` closes, fixed duration (seconds), or timed loop (`cycle × loops`).
- **Resolutions:** Native monitor, `3840×2160` (4K UHD), `2560×1440` (2K QHD), `1920×1080` (Full HD), `1280×720` (HD), `960×540` (qHD), or Custom (`320..7680 × 240..4320`).
- **Framerates:** `60 FPS`, `120 FPS`, `30 FPS`, `24 FPS`, or Custom (`10..240 FPS`).
- **Video Quality (H.264):** Ultra / 4K60 Master (`45 Mbps`, High Profile), High (`20 Mbps`, High Profile), YouTube Balanced (`10 Mbps`), Compact (`4 Mbps`), or Custom (`1..100 Mbps`).
- **Smart Lead-In Skip:** Optionally skips initial black & silent loading frames while automatically starting the moment either visuals **or** intro audio/music begins.
- **Fade-Out:** Optional 3-second final video & audio fade-out in fixed/loop modes.

**Controls During Capture:**
- `F9` — Stop recording cleanly and finalize the MP4
- Close target `.exe` — Automatically stops and saves (in *"Until target closes"* mode)
- `CTRL+C` — Safely stops capture and finalizes the MP4

**Requirements:**
- Windows 10 / Windows 11 (64-bit)
- Built-in Windows Media Foundation, DXGI/D3D11, and WASAPI (all included with Windows)

## 4. Technical Highlights
- **Single-File Architecture:** 32-bit hook DLL, 64-bit hook DLL, and 32-bit WOW64 injector helper are compiled into Win32 `RCDATA` resources embedded directly inside `ExeReel.exe`.
- **Fast Multi-Core Color Pipeline:** Zero-division fixed-point BT.709 `BGRA → NV12` conversion parallelized across 2 cores (720p/1080p) and 4 cores (2K/4K).
- **Driver-Safe Time Virtualization:** Virtual clock applies strictly to the target render thread outside `SwapBuffers` / `Present`, keeping GPU driver internal wait loops deadlock-free.
- **Sample-Exact Audio Interleaving:** Supports 32-bit IEEE float and 16-bit PCM WinMM `waveOut` streams (both single-buffer looped synths and multi-buffer streaming audio) as well as 44.1 / 48 kHz WASAPI Loopback.

## 5. Building from Source
Everything needed to rebuild `ExeReel.exe` from scratch is in the `build\` folder (requires **Visual Studio 2017/2019/2022** or **Build Tools for Visual Studio** with C++ x86 & x64 workloads and Windows 10/11 SDK — zero third-party libraries):

- `build\build.bat` — auto-detects Visual Studio via `vswhere.exe`, builds `ExeReel_hook32.dll`, `ExeReel_inject32.exe`, `ExeReel_hook64.dll`, embeds them via `ExeReel.rc`, compiles `..\ExeReel.exe` (`/O2 /MT /EHsc /W3`), and cleans up all intermediates.
- `build\ExeReel.cpp` — main 64-bit application, UI, Real-Time & Offline capture host.
- `build\ExeReel_hook.cpp` — 32-bit / 64-bit inline/stub detour hook DLL (OpenGL, D3D11, WinMM, virtual clock, stealth background window).
- `build\ExeReel_inject32.cpp` — minimal 32-bit injector helper.
- `build\ExeReel_ipc.h` — shared binary IPC protocol.
- `build\BUILD_EN.txt` / `build\BUILD_IT.txt` — detailed build instructions.

## 6. Code Signing Policy
Free code signing provided by [SignPath.io](https://signpath.io/), certificate by [SignPath Foundation](https://signpath.org/).

- **Privacy:** ExeReel does not collect, transmit, or store any personal user data.
- **License:** Released under the [MIT License](LICENSE).

## 7. Credits
- **Code & Design:** mr.buck / Ram Jam

*Ram Jam - Taste the difference!*
