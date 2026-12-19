@echo off
setlocal
cd /d "%~dp0"

rem ===== build-only mode: build only, no QEMU, no pause =====
set "BUILD_ONLY=0"
if /i "%~1"=="build-only" set "BUILD_ONLY=1"
if /i "%~1"=="no-run" set "BUILD_ONLY=1"
set "CHROMIUM_ONLY=0"
if /i "%~1"=="chromium" set "CHROMIUM_ONLY=1"
set "REQUIRE_CHROMIUM=%EZOS_REQUIRE_CHROMIUM%"
if "%CHROMIUM_ONLY%"=="1" set "REQUIRE_CHROMIUM=1"
if /i "%~1"=="chromium-build" set "REQUIRE_CHROMIUM=1"
if not defined EZOS_CHROMIUM_OUT if defined CHROMIUM_SRC set "EZOS_CHROMIUM_OUT=%CHROMIUM_SRC%\out\Cerulia"

rem ===== locate python =====
set "PYEXE="
for /f "delims=" %%P in ('where python 2^>nul') do if not defined PYEXE set "PYEXE=%%P"
rem WindowsApps may contain a Store alias rather than a working interpreter.
if defined PYEXE (
    "%PYEXE%" -c "import sys" >nul 2>&1
    if errorlevel 1 set "PYEXE="
)
if not defined PYEXE if exist "%LOCALAPPDATA%\Programs\Python\Python313\python.exe" set "PYEXE=%LOCALAPPDATA%\Programs\Python\Python313\python.exe"
if not defined PYEXE if exist "D:\Python315\python.exe" set "PYEXE=D:\Python315\python.exe"
if not defined PYEXE (
    echo [ERROR] Python interpreter not found. Install Python or add it to PATH.
    exit /b 1
)
"%PYEXE%" -c "import sys" >nul 2>&1
if errorlevel 1 (
    echo [ERROR] Python interpreter could not start: "%PYEXE%"
    exit /b 1
)
rem Ninja rules also invoke python; use the same validated interpreter there.
for %%P in ("%PYEXE%") do set "PATH=%%~dpP;%PATH%"

rem Build the configured browser before touching the OS or VM. A normal build
rem still works without a Cerulia GN target; chromium mode requires one.
if "%EZOS_SKIP_CHROMIUM%"=="1" (
    if "%REQUIRE_CHROMIUM%"=="1" (
        echo [ERROR] full Chromium was requested but EZOS_SKIP_CHROMIUM=1.
        exit /b 1
    )
) else (
    if "%REQUIRE_CHROMIUM%"=="1" (
        "%PYEXE%" -u tools\build_chromium_native.py --require
    ) else (
        "%PYEXE%" -u tools\build_chromium_native.py
    )
    if errorlevel 1 exit /b 1
)

if /i "%~1"=="chromium-build" exit /b 0

rem Catch incomplete checkouts before Ninja reports a generated file missing.
"%PYEXE%" tools/check_build_inputs.py
if errorlevel 1 exit /b 1

rem ===== generate build_auto.ninja =====
rem All toolchain paths are resolved by tools\gen_ninja.py via ezos_env.py, which
rem derives them from the project location. Nothing here is hardcoded to a drive
rem letter, so a copy of the repo on another disk builds without editing files.
rem The rewrite MUST stay byte-level: PowerShell Get-Content decodes UTF-8 as GBK
rem and an orphan lead byte (e.g. 0x82 left from U+3002) swallows the following
rem 0x0A, merging two ninja lines into "unexpected indent".
"%PYEXE%" "%~dp0tools\gen_ninja.py" --src "%~dp0build.ninja" --out "%~dp0build_auto.ninja"
if errorlevel 1 (
    echo [ERROR] failed to generate build_auto.ninja
    echo         see the message above for the missing tool or path
    pause
    exit /b 1
)

rem ===== ninja resolution: prefer ninja.exe next to this script, fallback to PATH =====
rem Python's PATH changes do not propagate back to this batch process.
for /f "delims=" %%L in ('""%PYEXE%" tools\gen_ninja.py --linker-dir"') do (
    set "PATH=%%L;%PATH%"
    for %%V in ("%%L\..\..\..\..\..\..\..\Common7\Tools\VsDevCmd.bat") do set "EZOS_VSDEV=%%~fV"
    for %%V in ("%%L\..\..\..\lib\x64") do set "EZOS_MSVCLIB=%%~fV"
)
rem Host build scripts also link against SDK import libraries (kernel32.lib).
rem Load the SDK core without downloading vcpkg or running other VS extensions.
if not defined VSCMD_VER if defined EZOS_VSDEV if exist "%EZOS_VSDEV%" (
    call "%EZOS_VSDEV%" -arch=x64 -no_logo -no_ext
    if errorlevel 1 exit /b 1
)
if defined EZOS_MSVCLIB if exist "%EZOS_MSVCLIB%\libcmt.lib" set "LIB=%EZOS_MSVCLIB%;%LIB%"
set "NINJA=%~dp0ninja.exe"
if not exist "%NINJA%" (
    where ninja >nul 2>nul
    if errorlevel 1 (
        echo [ERROR] ninja not found. Add ninja to PATH or place it next to this script.
        pause
        exit /b 1
    )
    set "NINJA=ninja"
)

rem Keep local builds cool; native Chromium defaults to a single worker.
set "NINJA_JOBS=2"
if defined EZOS_BUILD_JOBS set "NINJA_JOBS=%EZOS_BUILD_JOBS%"
if "%EZOS_SKIP_RUSTZIG%"=="" (
    echo [kernel] Rust and Zig are incremental. Ninja only prints CARGO/ZIG when rebuilding them.
) else (
    echo [kernel] EZOS_SKIP_RUSTZIG bypasses toolchain checks; the kernel still links Rust and Zig outputs.
)
if "%EZOS_SKIP_CHROMIUM%"=="1" (
    echo [Chromium port] skipped by EZOS_SKIP_CHROMIUM=1.
) else (
    "%PYEXE%" -u tools\build_chromium_port.py
    if errorlevel 1 exit /b 1
)
if "%CHROMIUM_ONLY%"=="1" goto chromium
if /i "%~1"=="vmware" goto vmware
if "%BUILD_ONLY%"=="1" (
    echo [build-only] ninja -j%NINJA_JOBS% building os-image.bin, no QEMU...
    "%NINJA%" -f "%~dp0build_auto.ninja" -j%NINJA_JOBS% os-image.bin
    if errorlevel 1 (
        echo [ERROR] build failed.
        exit /b 1
    )
    echo [build-only] build done: os-image.bin
    exit /b 0
)
if defined EZOS_CHROMIUM_OUT if not "%EZOS_SKIP_CHROMIUM%"=="1" goto chromium
echo [parallel] ninja -j%NINJA_JOBS% building and launching QEMU...
"%NINJA%" -f "%~dp0build_auto.ninja" -j%NINJA_JOBS% run
set "RUN_RC=%ERRORLEVEL%"
pause
exit /b %RUN_RC%

:chromium
"%NINJA%" -f "%~dp0build_auto.ninja" -j%NINJA_JOBS% os-image.bin
if errorlevel 1 exit /b 1
"%PYEXE%" -u tools\build_chromium_native.py --run
set "RUN_RC=%ERRORLEVEL%"
if "%CHROMIUM_ONLY%"=="0" pause
exit /b %RUN_RC%

:vmware
"%NINJA%" -f "%~dp0build_auto.ninja" -j%NINJA_JOBS% vmware
exit /b %ERRORLEVEL%
