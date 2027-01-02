# ============================================================================
#  Tetris — cross-platform (Skia, Ganesh)
#    macOS  : Skia Metal — the renderer presents to the window directly
#             (a CAMetalLayer over the content view; threaded mode)
#    Linux  : Skia Vulkan (headless) — the scene renders into an offscreen
#             image that is exported as a dma-buf and blitted 1:1 by the
#             GTK4 GL area (X11 + Wayland)
#    Windows: Skia GL (GLES) on ANGLE over the UI layer's D3D11 device —
#             the scene renders into the UI layer's full-window scene
#             texture (an EGL pbuffer over it), which the UI layer blits to
#             the composition swap chain's back buffer (DirectComposition)
#  ---------------------------------------------------------------------------
#  The project is split in two parts:
#
#    libpurist/      the cross-platform UI library: the platform-neutral
#                    window/input API, the per-OS window implementations
#                    (WindowGTK4 on Linux, WindowWin32 on Windows, WindowCocoa
#                    on macOS) and the per-OS Skia overlays (Vulkan on Linux,
#                    ANGLE-over-D3D11 on Windows, Metal on macOS); the
#                    prebuilt Skia lives in its third-party/skia-world (see
#                    its CMakeLists.txt for the SKIA_OUT_DIR build notes).
#    the repo root   the Tetris game itself:
#      backend/      game logic, no UI / no OS          -> libtetrisback.a
#      frontend/     common (platform-agnostic) Skia scene renderer (the
#                    cross-platform Skia API) + game loop -> libtetrisfront.a
#      main.cpp      the executable — wires UI events into the frontend
#      tests/        standalone backend tests (no UI/OS deps) -> test_das
#
#  The renderer wiring is platform-specific: the UI library (libpurist)
#  provides the Skia overlay (the GrDirectContext + the scene surface:
#  Vulkan on Linux, ANGLE-over-D3D11 on Windows, Metal on macOS). On
#  Linux/Windows the display backend hands the scene canvas to the frontend
#  per frame (the frontend IS the libpurist contents handler); on macOS the
#  frontend drives the Metal overlay directly — threaded mode: the game
#  thread owns the renderer and presents the per-frame drawables. The
#  dependency is one-way: the game depends on the UI library, never the
#  other way around.
#
#  Build:
#    cmake -G Ninja -S . -B build
#    cmake --build build            # ./build/tetris(.exe)
#    (multi-config generators, e.g. Ninja Multi-Config: --build build --config Release)
#    Use the Ninja generator (or Ninja Multi-Config) on every platform: the
#    skia-world build stage is wired through the generator's per-file
#    dependency rules (the Skia libs are link inputs whose producing rule is
#    the build-stage custom command). Unix Makefiles does not have them (the
#    link fails with "No rule to make target ..."), and neither does the
#    Visual Studio generator — MSBuild orders only by project references, so
#    the plain .lib paths on the link line never pull in the skia-world
#    build, and the first link fails with LNK1181 (e.g. angle_common.lib).
#    The Skia GPU backend is chosen with -DPURIST_SKIA_BACKEND=<backend>:
#    vulkan|gles on Linux (default vulkan), angle-dx11 on Windows,
#    metal on macOS — see libpurist/CMakeLists.txt.
#
#  All generated files (the executable) are written only inside the build
#  directory; the build never touches the source tree.
#
#  Windows toolchain: the Ninja generator + the VS 2022 (Build Tools) MSVC
#  compiler — from an "x64 Native Tools Command Prompt for VS 2022" (or
#  after vcvars64.bat) so cl.exe/link.exe are on PATH, with ninja and
#  python on PATH, e.g.
#    cmake -G Ninja -DCMAKE_BUILD_TYPE=Release -S . -B build
#    cmake --build build
#  Skia/ANGLE are built with the *static* CRT (/MT; /MTd for Debug) — the
#  app matches per configuration (CMAKE_MSVC_RUNTIME_LIBRARY below).
#
#  The renderer threading contract (which thread owns the renderer per
#  platform, and where the GPU submits happen): macOS runs threaded — the
#  game thread owns the renderer (init/frame/shutdown) and all the Metal
#  submits; the UI/main thread only pumps events and drives the
#  synchronous-resize handshake (docs/design/macos-metal-cocoa-resize.md).
#  Linux and Windows run single-threaded — the UI thread owns the renderer.
# ============================================================================
cmake_minimum_required(VERSION 3.20)

# The UI language is platform-specific: Objective-C++ on macOS, plain C++ on Linux.
if(APPLE)
    project(tetris C CXX OBJCXX)
else()
    project(tetris C CXX)
endif()

# CTest: the tests below run with `ctest --test-dir <build-dir>`
# (BUILD_TESTING, on by default, disables them).
include(CTest)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

if(MSVC)
    # Skia headers require the true __cplusplus value (MSVC reports the
    # 199711L legacy value otherwise) and the conforming preprocessor.
    add_compile_options(/Zc:__cplusplus /Zc:preprocessor)
endif()

if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)
endif()

if(WIN32)
    # Skia/ANGLE are built with the *static* CRT: the release libs come out
    # MT_StaticRelease (cl.exe's default here — no GN arg passes a CRT flag),
    # and the debug libs are built with /MTd (skia-world/build.py adds
    # extra_cflags=["/MTd"] for the debug config). The app must match per
    # configuration or the link fails with LNK2038 (RuntimeLibrary mismatch):
    # /MTd for Debug, /MT otherwise — which is what this per-config setting
    # does (libpurist's Skia overlay links the matching Skia libs the same way).
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endif()

# ----------------------------------------------------------------------------
#  UI library — platform-specific:
#
#    Linux:   libpurist — the WindowGTK4 display backend (GTK4 window +
#             GLES2 GL area that blits the frame) + the Vulkan Skia overlay
#             (headless scene rendering, dma-buf frame export). Configured
#             through the three PURIST_* cache options below; the prebuilt
#             Vulkan Skia libraries (third-party/skia-world/out/static-
#             release) are reused — no SKIA_OUT_DIR, no Skia rebuild.
#    Windows: libpurist — the WindowWin32 display backend (a never-flickering
#             DComp/DXGI window) + the ANGLE-over-D3D11 Skia overlay (the
#             scene renders into the backend's scene texture). Configured
#             through the three PURIST_* cache options below; the angle-dx11
#             Skia libraries are built by the skia-world stage on first build.
#    macOS:   libpurist — the WindowCocoa display backend (an NSWindow with
#             a CAMetalLayer content view) + the Metal-over-Skia overlay
#             (the game thread renders into the per-frame drawables).
#             Configured through the three PURIST_* cache options below; the
#             metal Skia libraries are built by the skia-world stage on first
#             build.
# ----------------------------------------------------------------------------
if(UNIX AND NOT APPLE)
    set(PURIST_DISPLAY_PLATFORM "WindowGTK4" CACHE STRING "")
    set(PURIST_GRAPHICS_BACKEND "Vulkan" CACHE STRING "")
    set(PURIST_SKIA_BACKEND "vulkan" CACHE STRING "")
    add_subdirectory(libpurist)
    set(TETRIS_UI_LIBS purist_graphics_skia purist_platform purist_input)
elseif(WIN32)
    set(PURIST_DISPLAY_PLATFORM "WindowWin32" CACHE STRING "")
    set(PURIST_GRAPHICS_BACKEND "D3D11" CACHE STRING "")
    set(PURIST_SKIA_BACKEND "angle-dx11" CACHE STRING "")
    add_subdirectory(libpurist)
    set(TETRIS_UI_LIBS purist_graphics_skia purist_platform purist_input)
elseif(APPLE)
    set(PURIST_DISPLAY_PLATFORM "WindowCocoa" CACHE STRING "")
    set(PURIST_GRAPHICS_BACKEND "Metal" CACHE STRING "")
    set(PURIST_SKIA_BACKEND "metal" CACHE STRING "")
    add_subdirectory(libpurist)
    set(TETRIS_UI_LIBS purist_graphics_skia purist_platform purist_input)
else()
    message(FATAL_ERROR
        "Tetris builds only on Linux, Windows and macOS (the libpurist "
        "display backends); this platform has no backend")
endif()

# ----------------------------------------------------------------------------
#  tetrisback — game logic (no UI, no OS)
# ----------------------------------------------------------------------------
add_library(tetrisback STATIC
    backend/tetris_backend.cpp)
target_include_directories(tetrisback PUBLIC
    ${PROJECT_SOURCE_DIR}/backend)

# ----------------------------------------------------------------------------
#  tetrisfront — the game's platform-agnostic Skia scene renderer + game loop.
#  The renderer drives the UI library through the cross-platform Skia API: on
#  Linux/Windows the libpurist Skia overlay (the scene canvas is handed to the
#  frontend per frame), on macOS the libpurist Metal overlay (the game thread
#  renders into the per-frame drawables; SkiaMetalOverlay).
# ----------------------------------------------------------------------------
add_library(tetrisfront STATIC
    frontend/renderer.cpp
    frontend/sprite.cpp
    frontend/tetris_frontend.cpp)
target_include_directories(tetrisfront PUBLIC
    ${PROJECT_SOURCE_DIR}/frontend # font.h, renderer.h, sprite.h
    ${PROJECT_SOURCE_DIR}/backend) # tetris_backend.h
# The frontend IS the libpurist contents handler (TetrisFrontend): the
# Skia handler headers come in through tetris_frontend.h.
# SkiaOverlay.h includes <Resource.h> from the embed-resource dir
# (libpurist adds it directory-scoped; outer targets need it explicitly).
target_include_directories(tetrisfront PUBLIC
    ${PROJECT_SOURCE_DIR}/libpurist/third-party/embed-resource)
target_link_libraries(tetrisfront PUBLIC
    tetrisback
    ${TETRIS_UI_LIBS})

# ----------------------------------------------------------------------------
#  tetris — executable (main.cpp; the window + presentation is the UI
#  library, the game renderer + loop is tetrisfront).
#
#  A plain one-way dependency: tetrisfront uses the UI library's window /
#  frame APIs; the UI library knows nothing about the game.
#
#  CONTROLLER_LAYOUT selects the input mapping compiled into main.cpp:
#    "keyboard"       (default) xkb keysyms — arrows/WASD on every windowed
#                     platform (the unified keysym code space all backends
#                     deliver);
#    "rg353m_gamepad" raw evdev codes of the Anbernic RG353M on-board
#                     gamepad (frontend/controller_rg353m.h: d-pad moves,
#                     X hard-drops, A/B rotate, Start pause, Select
#                     restart; the device shell catches the power button
#                     itself).
# ----------------------------------------------------------------------------
set(CONTROLLER_LAYOUT "keyboard" CACHE STRING
    "Input mapping for the tetris executable: keyboard | rg353m_gamepad")
set_property(CACHE CONTROLLER_LAYOUT PROPERTY STRINGS
    "keyboard" "rg353m_gamepad")
if(NOT CONTROLLER_LAYOUT MATCHES "^(keyboard|rg353m_gamepad)$")
    message(FATAL_ERROR
        "CONTROLLER_LAYOUT must be 'keyboard' or 'rg353m_gamepad', got "
        "'${CONTROLLER_LAYOUT}'")
endif()

add_executable(tetris main.cpp)
target_compile_definitions(tetris PRIVATE
    TETRIS_CONTROLLER_LAYOUT_${CONTROLLER_LAYOUT})
target_link_libraries(tetris PRIVATE
    tetrisfront
    ${TETRIS_UI_LIBS})

if(WIN32)
    # Release builds run without a console window (WINDOWS subsystem); Debug
    # keeps the default CONSOLE subsystem for diagnostics. The explicit entry
    # keeps main() as the entry point — the WINDOWS subsystem would otherwise
    # default to WinMainCRTStartup, which does not exist here.
    target_link_options(tetris PRIVATE
        "$<$<CONFIG:Release>:/SUBSYSTEM:WINDOWS>"
        "$<$<CONFIG:Release>:/ENTRY:mainCRTStartup>"
    )
endif()

# Resources: the res/ folder is copied next to the executable — the game
# loads res/field.png relative to the binary at startup. The copy is a real
# build step (not a POST_BUILD hook, which only runs when the executable
# itself is relinked): it re-copies whenever a res/ file is newer than the
# stamp, so editing a res file and running the build again refreshes the
# deployed copy without forcing a code rebuild.
file(GLOB_RECURSE TETRIS_RES_FILES CONFIGURE_DEPENDS
    ${PROJECT_SOURCE_DIR}/res/*)
add_custom_command(
    OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/res-copied.stamp
    COMMAND ${CMAKE_COMMAND} -E copy_directory
            ${PROJECT_SOURCE_DIR}/res $<TARGET_FILE_DIR:tetris>/res
    COMMAND ${CMAKE_COMMAND} -E touch ${CMAKE_CURRENT_BINARY_DIR}/res-copied.stamp
    DEPENDS ${TETRIS_RES_FILES}
    COMMENT "[res] copying res/ next to the executable"
    VERBATIM)
add_custom_target(tetris_res DEPENDS ${CMAKE_CURRENT_BINARY_DIR}/res-copied.stamp)
add_dependencies(tetris tetris_res)

# Unix Makefiles compatibility (see the generator note at the top of this
# file): the Skia static libraries are custom-command outputs whose producing
# rule lives in the skia-world target's makefile. The tetris link line lists
# them as inputs, but — unlike Ninja's per-file dependency rules — Makefiles
# only builds them if a target actually depends on skia-world; a bare link
# input never pulls the build in, so the first link fails with
# "No rule to make target .../lib<skia>.a". Wire that target dependency so a
# plain `make tetris` compiles Skia before linking. Guarded: a prebuilt
# SKIA_OUT_DIR configuration has no skia-world target to depend on.
if(TARGET skia-world)
    add_dependencies(tetris skia-world)
endif()

# Windows: ANGLE is linked statically into the Skia libs in SKIA_OUT_DIR
# (the patched skia-world build bundles it into libskia.lib) — no DLLs to
# copy next to the executable.

# ----------------------------------------------------------------------------
#  test_das — standalone verification of the backend's key repeater (DAS).
#  The backend is pure C++ (no UI/OS), so the test links tetrisback directly:
#    cmake --build build --target test_das   # then run ./build/test_das
#  The test exits non-zero if any check fails.
# ----------------------------------------------------------------------------
add_executable(test_das tests/test_das.cpp)
target_link_libraries(test_das PRIVATE tetrisback)
add_test(NAME das COMMAND test_das)