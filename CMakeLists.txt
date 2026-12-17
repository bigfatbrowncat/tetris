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
#  Modules:
#    backend/   game logic, no UI / no OS          -> libtetrisback.a
#    frontend/  common (platform-agnostic) Skia renderer + game loop
#               -> libtetrisfront.a
#    ui/        platform-neutral window/input C API (window.h)
#    platform/cocoa/  Cocoa window + input + renderer hooks (OS-specific)
#    platform/gtk/    GTK4 window + input + renderer hooks (OS-specific)
#    platform/win32/  Win32+DComp+D3D11 window + input + renderer hooks
#                     (OS-specific)
#    tests/     standalone backend tests (no UI/OS deps) -> test_das
#
#  The renderer is split the same way: the common part (scene construction,
#  draw flow — tetris::frontend::Renderer) lives in frontend/, and each
#  platform module adds a renderer.cpp/.mm (tetris::platform::<os>::Renderer)
#  that implements the platform hooks and the createRenderer() factory.
#
#  Skia: prebuilt static libraries in third-party/skia-world (see its
#  build scripts). SKIA_OUT_DIR points at the out dir of the skia-world
#  build for this platform + configuration:
#    Linux:   third-party/skia-world/out/static-{debug,release} (the
#             prebuilt dirs, built by build-linux.{debug,release}.sh —
#             Vulkan, headless, bundled freetype/harfbuzz/icu/webp)
#    Windows: own skia-world build with
#             skia_use_gl=true skia_use_egl=true skia_use_angle=true
#             (the rest as in build-linux.release.sh, minus the Vulkan bits,
#             plus bundled zlib) — skia-world/build.py links ANGLE
#             statically into the same out dir (no DLLs); the EGL pbuffer
#             over the D3D11 scene texture is the render target
#    macOS:   own skia-world build with skia_use_metal=true (the rest as in
#             build-linux.release.sh, minus the Vulkan bits)
#
#  Build:
#    cmake -S . -B build
#    cmake --build build            # ./build/tetris(.exe)
#    (multi-config generators, e.g. Visual Studio: --build build --config Release)
#
#  All generated files (the executable) are written only inside the build
#  directory; the build never touches the source tree.
#
#  Windows toolchain: configure with a VS 2022 (Build Tools) compiler, e.g.
#    cmake -G "Visual Studio 17 2022" -A x64 -S . -B build
#  Skia/ANGLE are built with the dynamic CRT (/MD), so the app uses it too.
#
#  Threading contract (Skia direct-context Ganesh — draws submit inline on
#  the calling thread):
#    macOS: the game thread owns the renderer (init/frame/shutdown); the UI
#           thread only pumps events and must never render.
#    Linux: the UI (GTK) thread owns the renderer — it runs single-threaded,
#           driven from the GL area's render callback (compositor-paced).
#    Windows: the UI (Win32) thread owns the renderer — single-threaded,
#           driven from the message pump once per displayed frame, exactly
#           like the Linux path.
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

# ----------------------------------------------------------------------------
#  Skia — prebuilt static libraries (third-party/skia-world)
# ----------------------------------------------------------------------------
# SKIA_OUT_DIR: the skia-world out dir holding the prebuilt Skia libraries
# for this platform + configuration. Linux defaults to the repo's prebuilt
# dirs (out/static-{debug,release}, matching CMAKE_BUILD_TYPE); Windows and
# macOS need their own skia-world builds (see the header comment for the GN
# args) — point SKIA_OUT_DIR at one, e.g.
#   -DSKIA_OUT_DIR=/path/to/skia-world/out/win-release
string(TOLOWER "${CMAKE_BUILD_TYPE}" _tetris_cfg)
if(NOT DEFINED SKIA_OUT_DIR)
    set(SKIA_OUT_DIR "${CMAKE_SOURCE_DIR}/third-party/skia-world/out/static-${_tetris_cfg}")
endif()
set(SKIA_ROOT "${CMAKE_SOURCE_DIR}/third-party/skia-world/skia")
if(NOT IS_DIRECTORY ${SKIA_OUT_DIR})
    message(FATAL_ERROR
        "SKIA_OUT_DIR (${SKIA_OUT_DIR}) does not exist. Build Skia with the "
        "third-party/skia-world scripts (see the CMakeLists.txt header) or "
        "pass -DSKIA_OUT_DIR=<skia-world out dir>.")
endif()

# All the prebuilt Skia static libraries in the out dir (on Windows this also
# picks up ANGLE's static libs — libEGL_static.lib, libGLESv2_static.lib,
# translator.lib, ... — built by the patched skia-world build; libskia.lib
# already bundles all of ANGLE, so the extras are harmless duplicates under
# lazy archive extraction).
if(WIN32)
    file(GLOB SKIA_LIBS "${SKIA_OUT_DIR}/*.lib")
else()
    file(GLOB SKIA_LIBS "${SKIA_OUT_DIR}/lib*.a")
    # libpathkit.a is a standalone copy of the path-ops/path-measurement
    # objects that libskia.a already contains (it was built from its own
    # Skia checkout, so its duplicates don't even match); linking it
    # alongside libskia.a fails with multiple definitions.
    list(REMOVE_ITEM SKIA_LIBS "${SKIA_OUT_DIR}/libpathkit.a")
endif()
if(NOT SKIA_LIBS)
    message(FATAL_ERROR "No Skia static libraries found in ${SKIA_OUT_DIR}")
endif()

# The circular dependencies between the Skia static libraries need either a
# linker group (GNU ld) or a repeated library list (macOS ld64 has no
# --start-group); MSVC takes the .lib paths as-is.
if(MSVC)
    set(SKIA_LINK_LIBS ${SKIA_LIBS})
elseif(APPLE)
    set(SKIA_LINK_LIBS ${SKIA_LIBS} ${SKIA_LIBS} ${SKIA_LIBS})
else()
    set(SKIA_LINK_LIBS -Wl,--start-group ${SKIA_LIBS} -Wl,--end-group)
endif()

# ----------------------------------------------------------------------------
#  UI module selection (platform detected at configure time)
# ----------------------------------------------------------------------------
if(APPLE)
    set(UI_SOURCES platform/cocoa/window.mm)
    set(FRONTEND_PLATFORM_SOURCES platform/cocoa/renderer.mm)
    # Metal/QuartzCore: the CAMetalLayer presentation path (renderer);
    # Cocoa: the window + input (UI layer).
    set(UI_LINK
        "-framework Cocoa"
        "-framework QuartzCore"
        "-framework Metal")
    # z: Skia is built with skia_use_system_zlib (libpng/freetype/dng use it).
    set(FRONTEND_EXTRA_LIBS z)
elseif(WIN32)
    set(UI_SOURCES platform/win32/window.cpp)
    set(FRONTEND_PLATFORM_SOURCES platform/win32/renderer.cpp)
    # d3d11/dxgi: the UI layer's device + composition swap chain, and
    # ANGLE's DirectX11 backend; dcomp: the DirectComposition binding;
    # d3dcompiler: the blit shader (D3DCompile2, compiles the full-screen
    # image HLSL at runtime); dxguid: ANGLE's d3d11 backend (COM IIDs);
    # gdi32: Skia's Windows font manager; user32: the window + message pump;
    # synchronization: ANGLE's SimpleMutex uses the Windows 8+ WaitOnAddress
    # API, which skia.lib references.
    # (ANGLE is linked statically — its libs come from SKIA_OUT_DIR via
    # SKIA_LINK_LIBS; no DLLs are copied.)
    set(UI_LINK d3d11 dxgi dcomp d3dcompiler dxguid gdi32 user32 synchronization)
    # Skia (Chromium-style GN build) and ANGLE are built with the dynamic
    # CRT (/MD); the app must match or the link fails with LNK2038
    # (RuntimeLibrary mismatch).
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
else()
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(GTK4 REQUIRED IMPORTED_TARGET gtk4)
    pkg_check_modules(ADWAITA REQUIRED IMPORTED_TARGET libadwaita-1)
    pkg_check_modules(EPOXY REQUIRED IMPORTED_TARGET epoxy)
    pkg_check_modules(EGL REQUIRED IMPORTED_TARGET egl)
    pkg_check_modules(LIBDRM REQUIRED IMPORTED_TARGET libdrm)
    # vulkan.h (the Vulkan API headers; the loader is the system libvulkan):
    # shipped in a subdirectory on most distros, so search it explicitly.
    find_path(VULKAN_INCLUDE_DIR vulkan.h
        PATHS /usr/include/vulkan /usr/local/include/vulkan)
    if(NOT VULKAN_INCLUDE_DIR)
        message(FATAL_ERROR
            "vulkan.h not found. Install the Vulkan headers (e.g. "
            "libvulkan-dev / vulkan-headers).")
    endif()
    set(UI_SOURCES platform/gtk/window.cpp)
    set(FRONTEND_PLATFORM_SOURCES platform/gtk/renderer.cpp)
    set(FRONTEND_EXTRA_INCLUDES ${VULKAN_INCLUDE_DIR})
    # libdrm: drm_fourcc.h (DRM_FORMAT_ABGR8888 — the fourcc of the dma-buf
    # the renderer exports each frame).
    set(UI_LINK PkgConfig::GTK4 PkgConfig::ADWAITA PkgConfig::EPOXY PkgConfig::EGL PkgConfig::LIBDRM)
    # vulkan: the headless Skia Vulkan backend (the scene image + the
    # per-frame dma-buf export); z: Skia is built with skia_use_system_zlib;
    # pthread: Skia's thread primitives.
    set(FRONTEND_EXTRA_LIBS vulkan z pthread)
endif()

# ----------------------------------------------------------------------------
#  tetrisback — game logic (no UI, no OS)
# ----------------------------------------------------------------------------
add_library(tetrisback STATIC
    backend/tetris_backend.cpp)
target_include_directories(tetrisback PUBLIC
    ${CMAKE_SOURCE_DIR}/backend)

# ----------------------------------------------------------------------------
#  tetrisfront — common Skia renderer + game loop (links the backend), plus
#  the platform module's renderer.cpp/.mm (the platform hooks +
#  createRenderer).
# ----------------------------------------------------------------------------
add_library(tetrisfront STATIC
    frontend/renderer.cpp
    frontend/tetris_frontend.cpp
    ${FRONTEND_PLATFORM_SOURCES})
target_include_directories(tetrisfront PUBLIC
    ${CMAKE_SOURCE_DIR}          # ui/window.h etc.
    ${CMAKE_SOURCE_DIR}/frontend # font.h
    ${SKIA_ROOT}/include         # Skia public headers (<gpu/...>, <core/...>,
                                 #  <codec/...>)
    ${SKIA_ROOT}/include/core    # flat public headers (<SkSurface.h>, ...)
    ${SKIA_ROOT}                 # Skia headers include each other as "include/..."
    ${FRONTEND_EXTRA_INCLUDES})  # platform extras (Linux: the vulkan.h dir)
if(WIN32)
    # ANGLE's headers (EGL/egl.h, EGL/eglext_angle.h, KHR/khrplatform.h) —
    # the same include dir the skia-world build used for ANGLE. EGLAPI=
    # empty: the khronos headers would otherwise declare the EGL entry
    # points __declspec(dllimport) (khrplatform.h, _WIN32), which breaks
    # the static link — the same define ANGLE's own static config uses.
    target_include_directories(tetrisfront PUBLIC
        ${SKIA_ROOT}/third_party/externals/angle2/include)
    target_compile_definitions(tetrisfront PRIVATE "EGLAPI=")
endif()
target_link_libraries(tetrisfront PUBLIC
    tetrisback
    ${SKIA_LINK_LIBS}
    ${FRONTEND_EXTRA_LIBS})

# ----------------------------------------------------------------------------
#  tetris — executable (main.cpp + the platform UI module)
# ----------------------------------------------------------------------------
add_executable(tetris
    main.cpp
    ${UI_SOURCES})
target_link_libraries(tetris PRIVATE
    tetrisfront
    ${UI_LINK})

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
    ${CMAKE_SOURCE_DIR}/res/*)
add_custom_command(
    OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/res-copied.stamp
    COMMAND ${CMAKE_COMMAND} -E copy_directory
            ${CMAKE_SOURCE_DIR}/res $<TARGET_FILE_DIR:tetris>/res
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
