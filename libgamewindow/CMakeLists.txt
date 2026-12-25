# ============================================================================
#  libgamewindow — the cross-platform UI half of the project (static library)
#  ---------------------------------------------------------------------------
#  Everything common (possibly shared between different applications) lives
#  here; everything specific to the Tetris game (backend/, frontend/) stays in
#  the repo root and links this library:
#
#    ui/window.h               platform-neutral window/input C API
#    ui/renderer.h             platform-neutral renderer interface
#                              (gamewindow::Renderer: the per-OS GPU context /
#                              render surface / frame handover hooks the
#                              application drives) + the screenshot BMP
#                              writer + the createRenderer() factory
#    platform/cocoa/           Cocoa window + input (window.mm) and the
#                              Skia Metal renderer (renderer.mm)
#    platform/gtk/             GTK4 window + input (window.cpp) and the
#                              Skia Vulkan (headless) renderer
#                              (renderer.cpp)
#    platform/win32/           Win32+DComp+D3D11 window + input (window.cpp)
#                              and the Skia GL/ANGLE renderer
#                              (renderer.cpp)
#    third-party/skia-world/   Skia static libraries, built by its
#                              build.py in two stages (see the Skia section
#                              below), for the GPU backend SKIA_BACKEND
#                              selects — the platform's own by default
#                              (vulkan on Linux, angle-dx11 on Windows,
#                              metal on macOS; gles on Linux as an
#                              alternative). SKIA_OUT_DIR points at the out
#                              dir of that skia-world build:
#    Linux:   third-party/skia-world/out/static-{debug,release}
#             (the default vulkan backend: Vulkan, headless, bundled
#             freetype/harfbuzz/icu/webp); the gles backend builds its own
#             out/static-{debug,release}-gles
#    Windows: own skia-world build with skia_use_gl=true skia_use_egl=true
#             skia_use_angle=true (the rest as in build-linux.release.sh,
#             minus the Vulkan bits, plus bundled zlib) — the angle-dx11
#             backend, the only one on Windows. skia-world/build.py links
#             ANGLE statically into the same out dir (no DLLs); the EGL
#             pbuffer over the D3D11 scene texture is the render target
#    macOS:   own skia-world build with skia_use_metal=true (the rest as in
#             build-linux.release.sh, minus the Vulkan bits) — the metal
#             backend, the only one on macOS
#
#  Skia is the common drawing component; only its initialization is
#  platform-specific. Each platform module's renderer.{h,cpp,mm}
#  (gamewindow::platform::<os>::Renderer) is exactly that initialization: it
#  implements the generic ui/renderer.h interface (gamewindow::Renderer) —
#  creating the GrDirectContext for the platform's backend (Vulkan / GL-on-
#  ANGLE / Metal), wrapping the render surface, and handing the rendered
#  frames over to the window's presentation path — plus the
#  gamewindow::createRenderer() factory for this platform. The application's
#  renderer (e.g. the Tetris frontend's frontend/renderer.{h,cpp}) drives it
#  through the cross-platform Skia API; the library knows nothing about the
#  application's content.
#
#  Dependency direction: the application depends on this library, never the
#  other way around — no game headers, no game symbols, nothing but the
#  generic ui/window.h C API and the ui/renderer.h interface in the sources.
#
#  Build: from the repo root (add_subdirectory); the root project sets the
#  C++ standard and the MSVC flags. The renderer threading contract follows
#  the presentation path:
#    macOS: the game thread owns the renderer (init/frame/shutdown); the UI
#           thread only pumps events and must never render.
#    Linux: the UI (GTK) thread owns the renderer — it runs single-threaded,
#           driven from the GL area's render callback (compositor-paced).
#    Windows: the UI (Win32) thread owns the renderer — single-threaded,
#           driven from the message pump once per displayed frame, exactly
#           like the Linux path.
# ============================================================================

# ----------------------------------------------------------------------------
#  Skia — static libraries (third-party/skia-world), built in two stages:
#
#    configure — at CMake configure time (build.py configure): fetch the
#    build tools (gn/ninja), sync the submodules, apply the source patches,
#    `gn gen` the ninja build, and record the static-lib target lists in
#    the out dir. No compilation.
#    build     — at CMake build time (a custom command whose outputs are
#    the libraries themselves, running build.py build): ninja the static
#    libraries. The link lines reference the libraries as implicit inputs,
#    and a custom target that DEPENDS on them makes CMake emit the command's
#    edge — so ninja has a rule for every library the link lines mention and
#    builds them before linking. build.py build is incremental (ninja);
#    after changing the Skia sources or the GN args, delete the out dir (or
#    run build.py build directly) to force a rebuild.
# ----------------------------------------------------------------------------
# SKIA_BACKEND: the GPU backend the skia-world build is run with (its
# --backend= option) — which of Skia's GPU stacks the Skia libraries are
# built with. Each backend is only buildable on the platform it targets:
#   vulkan     Linux    headless Vulkan — the default
#   gles       Linux    GLES through the system EGL/Mesa stack
#   angle-dx11 Windows  GL through ANGLE over the D3D11 device — the default
#   metal      macOS    Metal — the default
# Defaults to the platform's own backend. The platform's default backend
# builds into the historical out dirs (out/static-{debug,release}); any
# other backend gets its own out dir with the backend name appended
# (out/static-{debug,release}-<backend>) — the GN args differ, so the
# builds must not share an out dir.
#
# SKIA_OUT_DIR: the skia-world out dir holding the Skia libraries. Defaults
# to the repo's third-party/skia-world/out/static-{debug,release}(-<backend>);
# when an explicit SKIA_OUT_DIR is passed, it is never built and must already
# contain the libraries (they then serve every configuration), e.g.
#   -DSKIA_OUT_DIR=/path/to/skia-world/out/win-release
#
# The link line (SKIA_LINK_LIBS) is generated at configure time, but the
# libraries themselves only exist after the build stage — so for the
# default out dirs the link list is derived from the configure stage's
# target list (lib_targets_nodupes.txt: one ninja target name per line,
# each a path relative to the out dir), not from a glob of the out dir.
# The same list is the custom command's OUTPUT, which is what gives ninja
# the rule (and the ordering) the link line's implicit inputs need.
# Single-config generators pick the dir via CMAKE_BUILD_TYPE (everything
# but debug maps to release). Multi-config generators (Ninja Multi-Config;
# the Visual Studio generator is warned about above — MSBuild has no
# per-file dependency rules) configure both dirs and select per
# configuration at generate time via generator expressions: the Debug app
# links the debug Skia, every other configuration the release one — their
# CRTs differ (/MTd vs /MT), so a mismatch fails the link with LNK2038.
set(SKIA_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/third-party/skia-world/skia")
set(SKIA_WORLD_DIR "${CMAKE_CURRENT_SOURCE_DIR}/third-party/skia-world")

# The build stage's ordering relies on the generator's per-file dependency
# rules: the Skia libs are link inputs whose producing rule is the custom
# command's OUTPUT. Ninja (single- and multi-config) has them; Unix
# Makefiles does not (the link fails with "No rule to make target ...");
# the Visual Studio generator does not either — MSBuild orders only by
# project references, so the plain .lib paths on the link line never pull
# the skia-world build in, and the first link of an app target fails with
# LNK1181 (e.g. angle_common.lib). Use Ninja; the warning below spells out
# the escape hatches for the VS generator (build the skia-world-<config>
# targets — or build.py build directly — before the app targets).
if(CMAKE_GENERATOR MATCHES "Visual Studio")
    message(WARNING
        "The Visual Studio generator does not order the skia-world build "
        "stage before the link (MSBuild has no per-file dependency rules): "
        "the first build of an app target fails with LNK1181 for the Skia/"
        "ANGLE libraries. Use the Ninja generator instead, or build the "
        "skia-world-<config> targets (or build.py build) before the app "
        "targets.")
endif()

# Resolve + validate SKIA_BACKEND (see the section header; the list below
# must mirror build.py's BACKEND_HOSTS / DEFAULT_BACKENDS — the first entry
# is the platform's default).
if(WIN32)
    set(_gw_skia_valid_backends "angle-dx11")
elseif(APPLE)
    set(_gw_skia_valid_backends "metal")
else()
    set(_gw_skia_valid_backends "vulkan" "gles")
endif()
list(GET _gw_skia_valid_backends 0 _gw_skia_default)
if(NOT SKIA_BACKEND)
    set(SKIA_BACKEND "${_gw_skia_default}")
endif()
if(NOT SKIA_BACKEND IN_LIST _gw_skia_valid_backends)
    message(FATAL_ERROR
        "SKIA_BACKEND ${SKIA_BACKEND} cannot be built on this platform; "
        "choose from: ${_gw_skia_valid_backends} (default "
        "${_gw_skia_default}).")
endif()

# Collect the Skia static libraries in <dir> into <outvar> (on Windows this
# also picks up ANGLE's static libs — libEGL_static.lib, libGLESv2_static.lib,
# translator.lib, ... — built by the patched skia-world build; libskia.lib
# already bundles all of ANGLE, so the extras are harmless duplicates under
# lazy archive extraction). Only used for an explicitly passed SKIA_OUT_DIR,
# which is prebuilt and may not be a skia-world out dir.
macro(_gamewindow_glob_skia_libs _dir _outvar)
    if(WIN32)
        file(GLOB _gw_skia_libs "${_dir}/*.lib")
    else()
        file(GLOB _gw_skia_libs "${_dir}/lib*.a")
        # libpathkit.a is a standalone copy of the path-ops/path-measurement
        # objects that libskia.a already contains (it was built from its own
        # Skia checkout, so its duplicates don't even match); linking it
        # alongside libskia.a fails with multiple definitions.
        list(REMOVE_ITEM _gw_skia_libs "${_dir}/libpathkit.a")
    endif()
    set(${_outvar} ${_gw_skia_libs})
endmacro()

# Derive the link libraries for one configured skia-world out dir from the
# target list its configure stage wrote (lib_targets_nodupes.txt — one ninja
# target name per line, each a path relative to the out dir). The libraries
# themselves are produced by the build stage, so they cannot be globbed at
# configure time; the list is the contract the build stage fulfils.
function(_gamewindow_skia_libs_from_list _dir _outvar)
    set(_list "${_dir}/lib_targets_nodupes.txt")
    if(NOT EXISTS "${_list}")
        message(FATAL_ERROR
            "skia-world out dir ${_dir} is not configured (no "
            "lib_targets_nodupes.txt). Run: python3 "
            "${SKIA_WORLD_DIR}/build.py configure <config>.")
    endif()
    file(STRINGS "${_list}" _gw_list_lines)
    set(_libs)
    foreach(_line IN LISTS _gw_list_lines)
        if(NOT _line)
            continue()
        endif()
        # Windows ninja may prefix target names with "./".
        string(REGEX REPLACE "^\\./" "" _line "${_line}")
        list(APPEND _libs "${_dir}/${_line}")
    endforeach()
    set(${_outvar} ${_libs} PARENT_SCOPE)
endfunction()

# The skia-world out dir for one configuration under the chosen SKIA_BACKEND:
# the platform's default backend keeps the historical dir name, any other
# backend gets its own dir with the backend name appended (its GN args
# differ, so the two builds must not share an out dir). Must mirror
# build.py's out_rel_dir().
function(_gw_skia_out_dir _cfg _outvar)
    if(SKIA_BACKEND STREQUAL _gw_skia_default)
        set(_suffix "")
    else()
        set(_suffix "-${SKIA_BACKEND}")
    endif()
    set(${_outvar} "${SKIA_WORLD_DIR}/out/static-${_cfg}${_suffix}" PARENT_SCOPE)
endfunction()

# Run build.py's configure stage for one configuration, if its out dir is
# not configured yet (the target list is the marker). CMake runs it at
# configure time; it is the cheap half (no compilation) and is skipped on
# reconfigures once the out dir is configured.
function(_gamewindow_skia_configure _cfg _out)
    if(EXISTS "${_out}/lib_targets_nodupes.txt")
        return()
    endif()
    message(STATUS "Configuring Skia (${_cfg}, backend ${SKIA_BACKEND}) "
                   "with skia-world/build.py (fetch tools, sync deps, gn "
                   "gen); this takes a while")
    execute_process(
        COMMAND ${Python3_EXECUTABLE} -u
                ${SKIA_WORLD_DIR}/build.py configure ${_cfg}
                --backend=${SKIA_BACKEND}
        RESULT_VARIABLE _gw_skia_configure_result)
    if(NOT _gw_skia_configure_result EQUAL 0)
        message(FATAL_ERROR
            "skia-world build.py configure ${_cfg} failed (exit code "
            "${_gw_skia_configure_result}); fix the cause in the output "
            "above and re-run CMake — build.py resumes incrementally.")
    endif()
    if(NOT EXISTS "${_out}/lib_targets_nodupes.txt")
        message(FATAL_ERROR
            "skia-world build.py configure ${_cfg} left no target list in "
            "${_out}.")
    endif()
endfunction()

# The circular dependencies between the Skia static libraries:
#   - GNU ld: --start-group/--end-group (the group is rescanned until closed).
#   - MSVC: takes the .lib paths as-is (link.exe resolves as needed).
#   - Apple ld64: no --start-group. The old workaround — repeating the whole
#     list, because older ld64 rescanned every occurrence — is dead on
#     current ld64: it IGNORES duplicate libraries on the link line and
#     warns about them ("ignoring duplicate libraries"; verified with a
#     minimal cyclic-archive pair, ld-1267: the repeated copies are dropped
#     and the link fails exactly as with a single pass). The tetris link
#     already ran as a single pass over this list (the duplicates were
#     ignored) and resolved, so the libraries are listed ONCE: same
#     effective link, no warning.
macro(_gamewindow_wrap_skia_link_libs _libs _outvar)
    if(MSVC OR APPLE)
        set(${_outvar} ${${_libs}})
    else()
        set(${_outvar} -Wl,--start-group ${${_libs}} -Wl,--end-group)
    endif()
endmacro()

if(DEFINED SKIA_OUT_DIR)
    # Explicitly passed out dir: its libraries serve every configuration
    # (the Debug and the release configs of the app both link them); CMake
    # never builds it, so the libraries must already exist.
    _gamewindow_glob_skia_libs("${SKIA_OUT_DIR}" SKIA_LIBS)
    if(NOT SKIA_LIBS)
        message(FATAL_ERROR
            "No Skia static libraries in SKIA_OUT_DIR (${SKIA_OUT_DIR}). "
            "Build Skia with the libgamewindow/third-party/skia-world "
            "build.py first.")
    endif()
    _gamewindow_wrap_skia_link_libs(SKIA_LIBS SKIA_LINK_LIBS)

elseif(CMAKE_CONFIGURATION_TYPES)
    # Multi-config generator (Ninja Multi-Config, ...; the Visual Studio
    # generator is warned about above — its links are unordered):
    # CMAKE_BUILD_TYPE is empty or irrelevant at configure time, so both
    # configurations are configured here and selected per configuration at
    # generate time via generator expressions (see the section header).
    find_package(Python3 REQUIRED COMPONENTS Interpreter)
    foreach(_gw_cfg debug release)
        _gw_skia_out_dir(${_gw_cfg} _gw_out)
        _gamewindow_skia_configure(${_gw_cfg} "${_gw_out}")
        _gamewindow_skia_libs_from_list("${_gw_out}" _gw_libs_${_gw_cfg})
        if(NOT _gw_libs_${_gw_cfg})
            message(FATAL_ERROR
                "No Skia static-lib targets recorded for ${_gw_cfg} in "
                "${_gw_out} (lib_targets_nodupes.txt is empty).")
        endif()
        # The build stage: ninja the static libraries of one configured
        # configuration. Declaring the libraries themselves as the command's
        # OUTPUT gives ninja the rule (and the ordering) the link lines'
        # implicit inputs need. The command runs whenever any of its outputs
        # is missing; build.py build is incremental (ninja), so a re-run is
        # a cheap check. After changing the Skia sources or the GN args,
        # delete the out dir (or run build.py build directly).
        add_custom_command(
            OUTPUT ${_gw_libs_${_gw_cfg}}
            COMMAND ${Python3_EXECUTABLE} -u
                    ${SKIA_WORLD_DIR}/build.py build ${_gw_cfg}
                    --backend=${SKIA_BACKEND}
            COMMENT "[skia] building the skia-world static libraries (${_gw_cfg}, ${SKIA_BACKEND})"
            VERBATIM)
        # The target's only job: make CMake emit the custom command's edge.
        # The generator wires custom-command outputs into the build graph
        # only via target sources / target DEPENDS — a link line referencing
        # them is not enough, and ninja then fails at load time with
        # "missing and no known rule to make it". (Verified with a minimal
        # repro; CMake 3.31 / Ninja.) Nothing depends on the target itself —
        # the link edges' implicit inputs pull the libraries in.
        add_custom_target(skia-world-${_gw_cfg}
            DEPENDS ${_gw_libs_${_gw_cfg}})
    endforeach()
    add_custom_target(skia-world
        DEPENDS skia-world-debug skia-world-release)

    # Per-configuration link lists, selected by generator expression. The
    # semicolons inside a genex must be escaped, or CMake would split the
    # genex itself into multiple (broken) link items.
    _gamewindow_wrap_skia_link_libs(_gw_libs_debug _gw_link_debug)
    _gamewindow_wrap_skia_link_libs(_gw_libs_release _gw_link_release)
    string(REPLACE ";" "\\;" _gw_link_debug "${_gw_link_debug}")
    string(REPLACE ";" "\\;" _gw_link_release "${_gw_link_release}")
    set(SKIA_LINK_LIBS
        "$<$<CONFIG:Debug>:${_gw_link_debug}>;$<$<NOT:$<CONFIG:Debug>>:${_gw_link_release}>")

else()
    # Single-config generator: CMAKE_BUILD_TYPE picks the out dir.
    string(TOLOWER "${CMAKE_BUILD_TYPE}" _gamewindow_cfg)
    if(NOT _gamewindow_cfg STREQUAL "debug")
        # Everything but debug maps to release.
        set(_gamewindow_cfg release)
    endif()
    _gw_skia_out_dir(${_gamewindow_cfg} _gw_out)
    set(SKIA_OUT_DIR "${_gw_out}")
    find_package(Python3 REQUIRED COMPONENTS Interpreter)
    _gamewindow_skia_configure(${_gamewindow_cfg} "${SKIA_OUT_DIR}")
    _gamewindow_skia_libs_from_list("${SKIA_OUT_DIR}" SKIA_LIBS)
    if(NOT SKIA_LIBS)
        message(FATAL_ERROR
            "No Skia static-lib targets recorded in ${SKIA_OUT_DIR} "
            "(lib_targets_nodupes.txt is empty).")
    endif()
    # The build stage: ninja the static libraries at build time. Declaring
    # the libraries themselves as the command's OUTPUT gives ninja the rule
    # (and the ordering) the link line's implicit inputs need. The command
    # runs whenever any of its outputs is missing; build.py build is
    # incremental (ninja), so a re-run is a cheap check. After changing the
    # Skia sources or the GN args, delete the out dir (or run build.py
    # build directly).
    add_custom_command(
        OUTPUT ${SKIA_LIBS}
        COMMAND ${Python3_EXECUTABLE} -u
                ${SKIA_WORLD_DIR}/build.py build ${_gamewindow_cfg}
                --backend=${SKIA_BACKEND}
        COMMENT "[skia] building the skia-world static libraries (${_gamewindow_cfg}, ${SKIA_BACKEND})"
        VERBATIM)
    # The target's only job: make CMake emit the custom command's edge (the
    # generator wires custom-command outputs into the build graph only via
    # target sources / target DEPENDS — a link line referencing them is not
    # enough, and ninja would fail at load time with "missing and no known
    # rule to make it"). Nothing depends on the target itself — the link
    # edge's implicit inputs pull the libraries in.
    add_custom_target(skia-world DEPENDS ${SKIA_LIBS})
    _gamewindow_wrap_skia_link_libs(SKIA_LIBS SKIA_LINK_LIBS)
endif()

# ----------------------------------------------------------------------------
#  Platform module selection (platform detected at configure time)
# ----------------------------------------------------------------------------
if(APPLE)
    set(UI_SOURCES platform/cocoa/window.mm)
    set(RENDERER_SOURCES platform/cocoa/renderer.mm)
    # Metal/QuartzCore: the CAMetalLayer presentation path (renderer);
    # Cocoa: the window + input (UI layer).
    set(UI_LINK
        "-framework Cocoa"
        "-framework QuartzCore"
        "-framework Metal")
    # z: Skia is built with skia_use_system_zlib (libpng/freetype/dng use it).
    set(EXTRA_LIBS z)
elseif(WIN32)
    set(UI_SOURCES platform/win32/window.cpp)
    set(RENDERER_SOURCES platform/win32/renderer.cpp)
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
    set(RENDERER_SOURCES platform/gtk/renderer.cpp)
    set(EXTRA_INCLUDES ${VULKAN_INCLUDE_DIR})
    # libdrm: drm_fourcc.h (DRM_FORMAT_ABGR8888 — the fourcc of the dma-buf
    # the renderer exports each frame).
    set(UI_LINK PkgConfig::GTK4 PkgConfig::ADWAITA PkgConfig::EPOXY PkgConfig::EGL PkgConfig::LIBDRM)
    # vulkan: the headless Skia Vulkan backend (the scene image + the
    # per-frame dma-buf export); z: Skia is built with skia_use_system_zlib;
    # pthread: Skia's thread primitives.
    set(EXTRA_LIBS vulkan z pthread)
endif()

# ----------------------------------------------------------------------------
#  gamewindow — the UI static library (libgamewindow.a): the window/input
#  implementation of ui/window.h + the per-OS renderer implementation of
#  ui/renderer.h.
# ----------------------------------------------------------------------------
add_library(gamewindow STATIC
    ui/renderer.cpp
    ${UI_SOURCES}
    ${RENDERER_SOURCES})
target_include_directories(gamewindow PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR} # ui/window.h, ui/renderer.h etc.
    ${SKIA_ROOT}/include        # Skia public headers (<gpu/...>, <core/...>,
                                #  <codec/...>)
    ${SKIA_ROOT}/include/core   # flat public headers (<SkSurface.h>, ...)
    ${SKIA_ROOT}                # Skia headers include each other as "include/..."
    ${EXTRA_INCLUDES})          # platform extras (Linux: the vulkan.h dir)
if(WIN32)
    # ANGLE's headers (EGL/egl.h, EGL/eglext_angle.h, KHR/khrplatform.h) —
    # the same include dir the skia-world build used for ANGLE. EGLAPI=
    # empty: the khronos headers would otherwise declare the EGL entry
    # points __declspec(dllimport) (khrplatform.h, _WIN32), which breaks
    # the static link — the same define ANGLE's own static config uses.
    target_include_directories(gamewindow PRIVATE
        ${SKIA_ROOT}/third_party/externals/angle2/include)
    target_compile_definitions(gamewindow PRIVATE "EGLAPI=")
endif()
# The Skia libraries + the platform's system libs/frameworks are PUBLIC: the
# game's frontend (tetrisfront) draws with the cross-platform Skia API and
# the executable's link needs the platform libs the window/renderer objects
# reference.
target_link_libraries(gamewindow PUBLIC
    ${SKIA_LINK_LIBS}
    ${EXTRA_LIBS}
    ${UI_LINK})

# NOTE: no add_dependencies() here — the Skia libraries are the OUTPUTs of
# the build-stage custom commands (see above), and the link lines reference
# them as implicit inputs, so ninja's own dependency graph guarantees they
# exist before anything links them (and builds them if they are missing).