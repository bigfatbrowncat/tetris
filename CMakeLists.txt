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
#    libgamewindow/  the cross-platform UI static library (libgamewindow.a):
#                    the platform-neutral window/input C API (ui/window.h),
#                    the per-OS window implementations
#                    (platform/{cocoa,gtk,win32}/window.*), the per-OS Skia
#                    initialization + presentation hooks
#                    (platform/{cocoa,gtk,win32}/renderer.*), and the
#                    prebuilt Skia (third-party/skia-world — see its
#                    CMakeLists.txt for the SKIA_OUT_DIR build notes).
#    the repo root   the Tetris game itself:
#      backend/      game logic, no UI / no OS          -> libtetrisback.a
#      frontend/     common (platform-agnostic) Skia scene renderer (the
#                    cross-platform Skia API) + game loop -> libtetrisfront.a
#      main.cpp      the executable — wires UI events into the frontend
#      tests/        standalone backend tests (no UI/OS deps) -> test_das
#
#  The renderer is split the same way: libgamewindow provides the generic
#  platform renderer interface (ui/renderer.h — gamewindow::Renderer: the
#  per-OS GrDirectContext / render surface / frame handover, one
#  implementation per platform in platform/<os>/renderer.*, plus the
#  createRenderer() factory), and the game's frontend/renderer.{h,cpp}
#  (tetris::frontend::Renderer) owns one of those and drives it — the scene
#  construction and the draw flow. The dependency is one-way: tetrisfront
#  depends on gamewindow, never the other way around.
#
#  Build:
#    cmake -S . -B build
#    cmake --build build            # ./build/tetris(.exe)
#    (multi-config generators, e.g. Visual Studio: --build build --config Release)
#    Use the Ninja generator (or Visual Studio on Windows): the skia-world
#    build stage is wired through the generators' per-file dependency rules,
#    which Unix Makefiles does not have (the Skia libs are link prerequisites
#    with no per-file rule, so make fails with "No rule to make target ...").
#    The Skia GPU backend is chosen with -DSKIA_BACKEND=<backend>:
#    vulkan|gles on Linux (default vulkan), angle-dx11 on Windows,
#    metal on macOS — see libgamewindow/CMakeLists.txt.
#
#  All generated files (the executable) are written only inside the build
#  directory; the build never touches the source tree.
#
#  Windows toolchain: configure with a VS 2022 (Build Tools) compiler, e.g.
#    cmake -G "Visual Studio 17 2022" -A x64 -S . -B build
#  Skia/ANGLE are built with the dynamic CRT (/MD), so the app uses it too.
#
#  The renderer threading contract (which thread owns the renderer per
#  platform, and where the GPU submits happen) is documented in
#  libgamewindow/CMakeLists.txt.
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
    # does (libgamewindow links the matching Skia libs the same way).
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endif()

# ----------------------------------------------------------------------------
#  libgamewindow — the cross-platform UI static library (window/input +
#  the per-OS Skia renderer hooks + the prebuilt Skia third-party).
# ----------------------------------------------------------------------------
add_subdirectory(libgamewindow)

# ----------------------------------------------------------------------------
#  tetrisback — game logic (no UI, no OS)
# ----------------------------------------------------------------------------
add_library(tetrisback STATIC
    backend/tetris_backend.cpp)
target_include_directories(tetrisback PUBLIC
    ${PROJECT_SOURCE_DIR}/backend)

# ----------------------------------------------------------------------------
#  tetrisfront — the game's platform-agnostic Skia scene renderer + game loop.
#  The renderer drives the libgamewindow platform renderer (gamewindow::
#  Renderer, ui/renderer.h) through the cross-platform Skia API; the per-OS
#  GPU/surface setup and the presentation live in libgamewindow's platform
#  renderers, constructed by the gamewindow::createRenderer() factory.
# ----------------------------------------------------------------------------
add_library(tetrisfront STATIC
    frontend/renderer.cpp
    frontend/tetris_frontend.cpp)
target_include_directories(tetrisfront PUBLIC
    ${PROJECT_SOURCE_DIR}/frontend # font.h, renderer.h
    ${PROJECT_SOURCE_DIR}/backend) # tetris_backend.h
target_link_libraries(tetrisfront PUBLIC
    tetrisback
    gamewindow)   # ui/window.h + the Skia includes/libraries

# ----------------------------------------------------------------------------
#  tetris — executable (main.cpp; the window + platform renderer is
#  gamewindow, the game renderer + loop is tetrisfront).
#
#  A plain one-way dependency: tetrisfront uses gamewindow's ui/window.h C
#  API and its gamewindow::Renderer interface (createRenderer factory);
#  gamewindow knows nothing about the game.
# ----------------------------------------------------------------------------
add_executable(tetris main.cpp)
target_link_libraries(tetris PRIVATE
    tetrisfront
    gamewindow)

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