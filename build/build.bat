@echo off
setlocal EnableExtensions EnableDelayedExpansion

cd /d "%~dp0"

echo ============================================================
echo   ExeReel v2.0 - MSVC x86/x64 Build Script
echo ============================================================
echo.

set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
if not exist "%VSWHERE%" (
    echo [ERROR] Visual Studio Installer ^(vswhere.exe^) not found.
    echo Please install Visual Studio or Build Tools for Visual Studio ^(C++ workload^).
    goto :fail
)

set "VS_PATH="
for /f "usebackq delims=" %%I in (`"%VSWHERE%" -all -products * -sort -property installationPath`) do (
    if "!VS_PATH!"=="" (
        if exist "%%I\VC\Auxiliary\Build\vcvars64.bat" set "VS_PATH=%%I"
    )
)

if "!VS_PATH!"=="" (
    echo [ERROR] No Visual Studio C++ toolchain found.
    goto :fail
)

set "VCVARS32=!VS_PATH!\VC\Auxiliary\Build\vcvars32.bat"
set "VCVARS64=!VS_PATH!\VC\Auxiliary\Build\vcvars64.bat"

echo Using Visual Studio toolchain:
echo   !VS_PATH!
echo.

:: --- Step 1: Build 32-bit offline capture hook DLL & 32-bit injector ---
echo [1/4] Building 32-bit hook DLL and injector...
cmd /c "call "!VCVARS32!" >nul 2>&1 && cl /nologo /O2 /MT /EHsc /W3 /LD /Fo"%TEMP%\hook32.obj" ExeReel_hook.cpp /Fe:"ExeReel_hook32.dll" && cl /nologo /O2 /MT /W3 /Fo"%TEMP%\inj32.obj" ExeReel_inject32.cpp /Fe:"ExeReel_inject32.exe""
if !errorlevel! neq 0 (
    echo [ERROR] 32-bit build failed.
    goto :fail
)

:: --- Step 2: Build 64-bit offline capture hook DLL ---
echo [2/4] Building 64-bit hook DLL...
cmd /c "call "!VCVARS64!" >nul 2>&1 && cl /nologo /O2 /MT /EHsc /W3 /LD /Fo"%TEMP%\hook64.obj" ExeReel_hook.cpp /Fe:"ExeReel_hook64.dll""
if !errorlevel! neq 0 (
    echo [ERROR] 64-bit hook DLL build failed.
    goto :fail
)

:: --- Step 3: Embed hook DLLs & injector into Win32 resource ---
echo [3/4] Embedding hook binaries into ExeReel.res...
cmd /c "call "!VCVARS64!" >nul 2>&1 && rc /nologo /fo "%TEMP%\ExeReel.res" ExeReel.rc"
if !errorlevel! neq 0 (
    echo [ERROR] Resource compilation failed.
    goto :fail
)

:: --- Step 4: Build final standalone single-file ExeReel.exe (x64) ---
echo [4/4] Building standalone ..\ExeReel.exe...
cmd /c "call "!VCVARS64!" >nul 2>&1 && cl /nologo /O2 /MT /EHsc /W3 /Fo"%TEMP%\ExeReel.obj" ExeReel.cpp "%TEMP%\ExeReel.res" /Fe:"..\ExeReel.exe" mfplat.lib mfreadwrite.lib mfuuid.lib d3d11.lib dxgi.lib ole32.lib user32.lib gdi32.lib winmm.lib"
if !errorlevel! neq 0 (
    echo [ERROR] Main executable build failed.
    goto :fail
)

:: Clean up temporary build outputs
for %%F in (ExeReel_hook32.dll ExeReel_hook32.lib ExeReel_hook32.exp ExeReel_hook64.dll ExeReel_hook64.lib ExeReel_hook64.exp ExeReel_inject32.exe) do (
    if exist "%%F" del /q "%%F"
)
for %%F in ("%TEMP%\hook32.obj" "%TEMP%\inj32.obj" "%TEMP%\hook64.obj" "%TEMP%\ExeReel.obj" "%TEMP%\ExeReel.res") do (
    if exist %%F del /q %%F
)

echo.
echo ============================================================
echo   BUILD SUCCEEDED: ..\ExeReel.exe (single standalone file)
echo ============================================================
exit /b 0

:fail
echo.
exit /b 1
