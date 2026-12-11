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

1. OVERVIEW
-----------
ExeReel is a single-file, zero-dependency 64-bit Windows capture tool that
launches any .exe — demoscene 4K/64K intros (including Crinkler-packed 32-bit
binaries), demos, games, or desktop apps — and encodes a clean, standard MP4
(H.264 + AAC) ready for YouTube, archival, or sharing.
Zero FFmpeg, zero Python, zero VCRedist DLLs, zero external files.


2. CAPTURE ENGINES
------------------
ExeReel includes two built-in capture engines so it works great on both older
integrated GPUs and high-end graphics cards:

  [1] Frame-Exact Offline Capture (Virtual Clock - OpenGL & Direct3D 11)
      - Auto-detects 32-bit / 64-bit targets and attaches an embedded hook
        module (cleaned up automatically after capture).
      - Virtualizes application time (timeGetTime, GetTickCount,
        GetTickCount64, QueryPerformanceCounter, Sleep, waveOutGetPosition)
        and captures every GPU frame directly on SwapBuffers / Present along
        with exact WinMM waveOut audio.
      - Runs the target app invisibly in the background (no fullscreen
        takeover, no display flicker) while displaying a live progress bar,
        percentage, and ETA.
      - Guarantees rock-solid locked 60 FPS / 120 FPS output with zero
        stutter and zero dropped frames, even on slow GPUs.

  [2] Real-Time Capture (DXGI + WASAPI Loopback + Hardware GPU H.264)
      - Works with any Windows executable, game, or graphics/audio engine
        (OpenGL, DirectX 9/10/11/12, Vulkan, GDI, FMOD, XAudio2, DirectSound,
        WASAPI).
      - Asynchronous multi-threaded capture/encode pipeline using GPU
        hardware H.264 encoding (Intel Quick Sync / NVIDIA NVENC / AMD AMF)
        with automatic software fallback.
      - Target Application Window Only mode dynamically tracks the client
        area every frame, preserves aspect ratio, and guards against desktop
        flashes on F11 / Alt+Enter fullscreen toggles.


3. USAGE, CONTROLS & REQUIREMENTS
---------------------------------
Quick Start:
  - Double-click ExeReel.exe (or run from cmd / PowerShell) and enter or
    drag-and-drop the path to any .exe.
  - Or drag any .exe onto ExeReel.exe / launch from command line:
      ExeReel.exe path\to\program.exe

Interactive Options:
  - Stop Modes    : Until target closes, fixed duration, or timed loop
  - Resolutions   : Native monitor, 3840x2160 (4K UHD), 2560x1440 (2K QHD),
                    1920x1080 (FHD), 1280x720 (HD), 960x540 (qHD), or Custom
                    (320..7680 x 240..4320)
  - Framerates    : 60, 120, 30, 24, or Custom (10..240 FPS)
  - Video Quality : Ultra 4K60 Master (45 Mbps, High Profile), High (20 Mbps,
                    High Profile), YouTube Balanced (10 Mbps), Compact
                    (4 Mbps), or Custom (1..100 Mbps)
  - Smart Skip    : Optionally skips initial black & silent loading frames
                    while starting immediately if either visuals OR intro
                    audio/music begins
  - Fade-Out      : Optional 3-second final video & audio fade-out (fixed/loop)

Controls During Capture:
  - F9            : Stop recording cleanly and finalize the MP4
  - Close target  : Automatically stops and saves in mode [1]
  - CTRL+C        : Safely stops capture and finalizes the MP4

Requirements:
  - Windows 10 / Windows 11 (64-bit)
  - Built-in Windows Media Foundation, DXGI/D3D11, and WASAPI


4. BUILDING FROM SOURCE
-----------------------
Full C++ source code and automated build script are located in "build\":
  - Prerequisites: Visual Studio 2017/2019/2022 or Build Tools for Visual
    Studio (C++ x86 & x64 tools + Windows 10/11 SDK). Zero 3rd-party libs.
  - Run build\build.bat to compile the embedded 32-bit/64-bit hook modules
    and produce the single standalone ..\ExeReel.exe.
  - See build\BUILD_EN.txt for full details.


5. CREDITS
----------
  Code & Design : mr.buck / Ram Jam

Ram Jam - Taste the difference!
