@echo off
setlocal
rem ============================================================================
rem  Build tetris.exe on Windows (Release, Ninja generator — mandatory; see the
rem  root CMakeLists.txt banner for why the VS generator fails: LNK1181 on
rem  angle_common.lib).
rem
rem  Usage:   build_win32.bat              (from the repo root or here)
rem            extra args are passed to `cmake --build` (e.g. --target test_das)
rem
rem  Locates VS 2022 (full IDE or Build Tools) via vswhere, imports the x64
rem  dev environment (cl.exe/link.exe on PATH), prefers the CMake/Ninja that
rem  ship with VS when they are not already on PATH, then configures + builds
rem  into ./build (git-ignored). The first build runs the skia-world stage
rem  (build.py configure + build: gn/ninja the angle-dx11 Skia statics) — long
rem  but one-time; incremental afterwards.
rem ============================================================================

set "REPO_ROOT=%~dp0."

rem --- locate VS 2022 with the C++ toolchain --------------------------------
set "VS_PATH="
if exist "%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe" (
    for /f "usebackq tokens=*" %%i in (`"%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VS_PATH=%%i"
)
if not defined VS_PATH (
    echo [build_win32] VS 2022 with the Desktop C++ workload not found. >&2
    exit /b 1
)
echo [build_win32] using VS at "%VS_PATH%"

rem --- x64 Native Tools environment (cl.exe / link.exe / Windows SDK) -------
call "%VS_PATH%\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1

rem --- prefer the VS-bundled CMake + Ninja when not already on PATH ---------
set "PATH=%VS_PATH%\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin;%VS_PATH%\Common7\IDE\CommonExtensions\Microsoft\CMake\Ninja\bin;%PATH%"

rem --- configure + build -----------------------------------------------------
pushd "%REPO_ROOT%" || exit /b 1
cmake -G Ninja -DCMAKE_BUILD_TYPE=Release -S . -B build || (popd & exit /b 1)
cmake --build build %*
set "RC=%ERRORLEVEL%"
popd
exit /b %RC%