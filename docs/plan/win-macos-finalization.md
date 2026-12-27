# Finalizing the libpurist transfer: Windows + macOS verification, debugging, and cleanup

A working plan for taking the tetris frontend from "libpurist on Linux (done)" to
"libpurist everywhere, libgamewindow erased". It is split by where the work
happens: on your Windows/macOS machines (build + test + debug), in this repo
(macOS port implementation), and last (libgamewindow removal).

Status snapshot at the time of writing:

| Platform | State |
|---|---|
| Linux | **Done & verified** — WindowGTK4 + Vulkan Skia overlay, full e2e suite green (smoke, statistical parity, resize, quit, keylog/replay). |
| Windows | **Done & verified** — WindowWin32 + SkiaANGLEOverlay (DComp never-flicker design, `docs/design/win32-dcomp-never-flicker.md`); the on-machine build/test round (Part 1) passed. |
| macOS | **Done & verified** — WindowCocoa + SkiaMetalOverlay threaded mode; the on-machine round (Part 3) passed, committed as tetris `a01f98e` / libpurist `9a60329` ("Fixed macOS build"). |
| Cleanup | **Done (code)** — libgamewindow erased, the TEMP-TEST `TETRIS_RESIZE_TEST` hooks removed, stale comments swept; Linux rebuild + the structural check scripts green. The final e2e re-run awaits an **unlocked** GNOME session (a locked session starves the GTK4 frame callback — environmental, not a regression; Part 4). |

---

## 0. Prerequisites (both machines)

### 0.1 Git state — read this first

- `tetris` main is pushed (`427d35f`), but **libpurist's local commit `c0ca2eb`
  (the Win32/ANGLE work) is unpushed** — the remote `neobox` is still at
  `2663fdc`. A fresh clone + `git submodule update --init --recursive` on
  another machine will fail (or land on the old libpurist without WindowWin32)
  until you push libpurist. **You handle all git operations** (per the project
  rule, nothing is committed from this session); push libpurist's `neobox`
  branch before starting on the Windows machine, and again after the macOS
  port lands (Part 2).
- On the target machine:

      git clone <tetris-repo>            # or pull
      git submodule update --init --recursive   # libpurist + nested skia-world

### 0.2 Toolchains

- **Windows**: VS 2022 (or Build Tools) with the *Desktop development with
  C++* workload, **Ninja**, Python 3, git. Always work from an
  **"x64 Native Tools Command Prompt for VS 2022"** so `cl.exe`/`link.exe` are
  on PATH. The **Ninja generator is mandatory** — the Visual Studio generator
  fails the first link with `LNK1181` on `angle_common.lib` (MSBuild orders
  only by project references, so the skia-world build stage never runs).
- **macOS**: Xcode + Command Line Tools (`xcode-select --install`, then
  `sudo xcode-select --switch /Library/Developer/CommandLineTools` or the full
  Xcode), CMake ≥ 3.20, Ninja, Python 3, git.

### 0.3 Scratch run directory

The screenshot default path is cwd-relative (`tetris_shot.bmp`). Run every
test from a scratch directory (e.g. `mkdir %TEMP%\tetris-run && cd ...`) so
BMPs never pollute the repo. All env hooks work identically on all platforms:
`TETRIS_WINDOW_SIZE="w h"`, `TETRIS_SMOKE_TEST=N`, `TETRIS_SCREENSHOT=N`,
`TETRIS_SCREENSHOT_PATH=<file>`, `TETRIS_SEED=N` (backend-side),
`TETRIS_KEYLOG=<file>`, `TETRIS_REPLAY=<file>`, `TETRIS_RESIZE_TEST=1`.

---

## Part 1 — Windows: finalize the transfer (your machine)

Reference blueprint: `docs/design/win32-dcomp-never-flicker.md` (§4 is the
verification plan this expands). Ground truth for any semantic question:
`libgamewindow/platform/win32/window.cpp` + `renderer.cpp` (the port kept
their window class, swap-chain config, resize present sequence, Intel vblank
wait, and ANGLE init/shutdown verbatim).

### 1.1 Build

From the repo root in the VS developer prompt:

    build_win32.bat

(or the raw commands — the root CMakeLists hard-codes
`PURIST_SKIA_BACKEND=angle-dx11` on WIN32, no flags needed):

    cmake -G Ninja -DCMAKE_BUILD_TYPE=Release -S . -B build
    cmake --build build

Expected: `build\tetris.exe`. ANGLE is statically bundled into `libskia.lib`
— **no DLLs need to ship next to the exe**. The first build runs the
skia-world stage (fetch + gn gen + ninja the angle-dx11 Skia statics); it is
long but one-time and incremental afterwards.

Build failure triage:

| Symptom | Cause / fix |
|---|---|
| `LNK1181 ... angle_common.lib` | You used the VS generator. Reconfigure with `-G Ninja` and delete `build/`. |
| `LNK2038 RuntimeLibrary mismatch` | App/CRT mismatch. App must be `/MT` (Release) / `/MTd` (Debug) to match skia-world's per-config CRT — already set via `CMAKE_MSVC_RUNTIME_LIBRARY`; if you touched it, restore. |
| skia-world stage fails in `gclient`/`gn`/`ninja` | Missing python/git on PATH, or stale checkout: delete `libpurist/third-party/skia-world/.gclient` state or the whole `skia-world` dir and re-run `git submodule update --init --recursive`. |
| `No rule to make target ...` | Unix Makefiles/VS generator — Ninja only (see above). |

### 1.2 Test matrix (run in order; each step is pass/fail observable)

Use `cmd.exe` `set` before each run (env is per-shell).

1. **Smoke + screenshot**

       set TETRIS_SMOKE_TEST=6
       set TETRIS_SEED=42
       set TETRIS_SCREENSHOT=2
       build\tetris.exe
       echo %ERRORLEVEL%

   Pass: exit code 0; window shows the game for 6 frames; `tetris_shot.bmp`
   exists in the scratch dir and is a valid BMP (open it in any image viewer).

2. **Screenshot channel order (the one analysis-only item)**

   The Windows readback goes through ANGLE `glReadPixels` on `kRGBA_8888` =
   native RGBA, and `frontend/renderer.cpp` deliberately does **no** R/B swap
   on `_WIN32` (the swap is Vulkan-readback-specific and guarded
   `#ifndef _WIN32`). libgamewindow's win32 ground truth
   (`platform/win32/renderer.cpp:198-211`) confirms identity is correct.
   **Check**: open the BMP and compare colors against the window — the clear
   color must be the same dark blue (`kClearColor {0, 0.2, 0.4}`) and the
   tetromino/field colors must match. If — and only if — red/blue are
   transposed, record it (do not fix in-place); the fix is a one-line swap
   flip in `frontend/renderer.cpp`.

3. **Resize parity (the never-flicker criterion)**

       set TETRIS_RESIZE_TEST=1
       build\tetris.exe

   Pass: the window grows 640→1240 px in steps, maximizes, restores, and the
   game keeps running throughout — **no flicker, no white strip, no stale
   content during any resize frame** (the POC criterion; this is exactly what
   the `WS_EX_NOREDIRECTIONBITMAP` + `FLIP_SEQUENTIAL` composition swap chain
   buys). Then **drag-resize the window by hand** (corner + edges), at both
   DPI scales if you can (move between monitors with different scaling to
   exercise `WM_DPICHANGED`), and confirm the same no-flicker behavior and
   that the scene texture follows (no stretched/one-frame-behind content).

4. **Quit + focus paths**

   - Window X button → clean exit 0 (quit-flag path, no `DestroyWindow` in
     the handler).
   - Alt-Tab away and back → game continues; held keys are released on
     `WM_KILLFOCUS` (no stuck-key after refocus — press-and-hold a direction,
     alt-tab out, alt-tab back, verify the piece doesn't keep moving).
   - Minimize → restore → game continues normally.

5. **Keylog/replay round-trip**

       set TETRIS_KEYLOG=tetris.keylog
       build\tetris.exe          :: play a bit (move/rotate/hard-drop), quit
       set TETRIS_REPLAY=tetris.keylog
       build\tetris.exe          :: must exit 0 with the identical game

   Pass: replayed run matches the recorded one frame-for-frame (line format
   `K t=%.3f frame=%d key=%d down=%d`; `E` lines are ignored).

6. **Window-size hook + title**

       set TETRIS_WINDOW_SIZE=900 700
       build\tetris.exe

   Pass: outer window is ~900×700 device px; title bar reads "Tetris"; the
   game runs at the new size from frame 1 (scene texture created at the real
   client size — no 1×1 detour).

### 1.3 Windows debug playbook (if a step fails)

Collect first, always: the full stderr/stdout of the run, the env vars set,
which test step failed, and (for visual issues) a photo/screen recording of
the resize or the BMP.

| Symptom | Where to look | Notes |
|---|---|---|
| Window never appears / hangs at startup | `WindowWin32::Impl::init()` order: DPI → D3D core → scene texture → `setNativeGraphicsContext` hook → `negotiateMode` → window | The hook must run **before** negotiateMode (the overlay builds its EGL-over-D3D11 stack there). A thrown `std::runtime_error` prints `[tetris] FATAL: ...` on stderr. |
| Flicker/white strip on resize | The present sequence in `WindowWin32.cpp` (`driveFrame`): `waitForGpu` → `resizeSwapChainToScene` → blit quad; and the ANGLE pbuffer re-point in `SkiaANGLEOverlay.cpp` (`setNativeSceneTexture`) | Compare against libgamewindow `platform/win32/window.cpp` `Resize`/`RenderTriangle` instruction-for-instruction. Suspects, in order: `ResizeBuffers` flags (must be `GDI_COMPATIBLE`), the `Present(0, DXGI_PRESENT_RESTART)`+`Present(1, DO_NOT_SEQUENCE)` pair on resize frames, PSSetShaderResources re-bound right before `Draw(6)`, scene-texture ref discipline (double AddRef leaks per drag step). |
| Black window, game runs | Blit path: scene SRV bound before draw? RTV/clear color? | ANGLE caches SRV bindings per context — if someone "cleaned up" the per-draw `PSSetShaderResources`, put it back. |
| Wrong colors in BMP only | `frontend/renderer.cpp` screenshot path | Channel-order analysis (step 1.2.2) — do not guess; report. |
| Keys dead / stuck | `WindowWin32.cpp` key forwarding (`WM_KEYDOWN/UP` dedupe, `WM_KILLFOCUS` flush) and `main.cpp` `mapKey` VK cases | VK table: 0x25/0x41 Left, 0x27/0x44 Right, 0x28/0x53 Down, 0x26/0x57/0x58 RotateCW, 0x5A RotateCCW, 0x20 HardDrop, 0x50 Pause, 0x52 Restart, 0x51/0x1B Quit. Ground truth: libgamewindow `platform/win32/window.cpp` mapKey (:250-263). |
| Crash on quit | Shutdown order in `SkiaANGLEOverlay` destructor: `makeCurrent(pbuffer)` → release surface/context → `shutdownEgl`; sceneTex `Release()` exactly once | Ref discipline is the fragile part (design doc §2.5). |
| GPU removed after sleep/TDR | `d3dDead` stop path (DEVICE_REMOVED/DEVICE_RESET handling) | Expected behavior is a clean stop, matching libgamewindow. |

Deeper GPU diagnostics if needed: enable the D3D11 debug layer
(`D3D11_CREATE_DEVICE_DEBUG` temporarily in `WindowWin32.cpp`) or run DRED /
GPUView — but only after the table above is exhausted; the port is meant to
be faithful, so deviations from libgamewindow source are the bug, not the
platform.

---

## Part 2 — macOS: implement the transfer (this machine, before your Mac round)

macOS is the last platform still on libgamewindow. The port follows the same
layering as Windows, with one hard requirement from you:

- **Keep threaded mode exactly as it is**: the dedicated game thread owns the
  renderer and all Metal submits; the UI (main) thread pumps events and does
  the synchronous-resize handshake (`repaintSynchronous` →
  `platformSyncPresent`). The libgamewindow callback-mode wiring stays
  compiled but unused until its own phase — do not "simplify" it away.
- Keep the Cocoa window/resize semantics verbatim from
  `libgamewindow/platform/cocoa/window.mm` + `renderer.mm` (723 + 494 lines —
  the port reference). `docs/design/macos-metal-cocoa-resize.md` records the
  resize-judder fixes that must survive (layer placement top-left,
  `autoResizeDrawable`, deferred drawable release, the two-thread sync
  handshake in `renderer.mm`).

### 2.1 Implementation checklist (assistant-side; syntax/link-checked here)

1. **`WindowCocoa`** — replace the throwing stubs in
   `libpurist/libpurist_graphics/src/purist/graphics/macos/
   MetalDisplayBackend.{h,cpp}` with the real backend: NSWindow/NSView +
   `CAMetalLayer`, the frame pump hook (mirroring WindowWin32's
   `driveFrame`), quit flag on `windowShouldClose`, the
   `setNativeGraphicsContext` hook call after the Metal device/scene
   texture (CAMetalLayer drawable or an MTLTexture) are created.
   Keep `EventLoopMacOS` (currently a stub) as the real message pump.
2. **Skia Metal overlay** — a `SkiaMetalOverlay` `SkiaOverlay` subclass for
   `PURIST_SKIA_BACKEND=metal`, ported from
   `libgamewindow/platform/cocoa/renderer.mm` (device/queue setup, drawable
   lifecycle, the sync-present handshake primitives, `glReadPixels`-equivalent
   `MTLBlitCommandEncoder` readback for screenshots). Selected by the
   factory in `SkiaOverlay.cpp` (same unsupported-combination contract as
   the other backends); `asMetalOverlay()`-style accessor mirroring
   `asANGLEOverlay()`.
3. **CMake APPLE branch** — root `CMakeLists.txt`: replace the
   `add_subdirectory(libgamewindow)` / `gamewindow` branch with the libpurist
   branch (`PURIST_DISPLAY_PLATFORM=WindowCocoa`,
   `PURIST_GRAPHICS_BACKEND=Metal`, `PURIST_SKIA_BACKEND=metal`; host-default
   out dir = plain `out/static-release`); `libpurist_graphics_skia`
   CMakeLists gains the metal source selection + Cocoa framework links
   (`-framework AppKit -framework Metal -framework QuartzCore`); guard the
   WIN32-only import libs the same way as before.
4. **`main.cpp`** — replace the `#else // macOS — libgamewindow` branch with
   the libpurist wiring, **preserving the threaded structure** (game thread
   runs `TetrisFrontend::run`; main thread pumps + `repaintSynchronous` +
   commit + quit check). Unified `mapKey` gains the Cocoa keycode cases
   (HID usage codes — reference: libgamewindow's cocoa key table).
5. **`frontend/renderer.{h,cpp}` + `tetris_frontend.{h,cpp}`** — the macOS
   branch moves from `gamewindow::createRenderer()` to the libpurist overlay
   (same pattern as the purist branch on Linux/Windows); `writeBmp` stays in
   the frontend; the threaded handshake API surface is preserved.
6. **Verification possible on this Linux machine** (no macOS hardware here):
   `-DPURIST_SKIA_BACKEND=metal` syntax-only compiles of every touched TU
   (same `g++ -fsyntax-only` technique used for the Windows port, with the
   Metal/Cocoa headers stubbed if needed), plus a full non-macOS link
   regression (vulkan build must stay green).

#### 2.1.1 Status — items 1–6 DONE on this machine

Deviations from the checklist text above (all deliberate; the plan text
predates the implementation):

- **Item 1**: `WindowCocoa.{h,mm}` is a NEW backend file
  (`libpurist_graphics/src/purist/graphics/macos/`), not an edit of the
  throwing `MetalDisplayBackend` stubs — the stub's factory was dropped from
  the APPLE CMake sources (it would duplicate the real `createVisualProvider`
  in `WindowCocoa.mm`); the stub files stay on disk, built by no platform.
  `EventLoopMacOS` is the real poll-less pump (an exact `EventLoopWin32::run`
  mirror minus the poll half — the NSApp pump with the per-pump synchronous
  repaint lives in the backend's `processFd`; `getEventHandles` returns `{}`).
- **Item 3**: the framework links are `-framework Cocoa` /
  `-framework QuartzCore` / `-framework Metal` (Cocoa from
  `purist_graphics` PUBLIC, Metal + QuartzCore from `purist_graphics_skia`
  PUBLIC on the metal branch) — no separate AppKit flag (the Cocoa umbrella
  includes it). Host-default out dir = plain `out/static-{debug,release}`
  (no SKIA_OUT_DIR), as 2.2 says.
- **Item 4**: the threaded main() lives under `#ifdef __APPLE__` inside the
  `TETRIS_USE_LIBPURIST` section (game thread runs `TetrisFrontend::run`;
  main pumps + `requestStop`/`uiShutdownRequested`/`join` — no
  `shutdownNow()`: the renderer teardown runs on the game thread inside
  `run()`, before main destroys the backend). The libgamewindow `#else`
  branch is kept as DEAD CODE (built by no platform) until Part 4 deletes
  it — per the "do not simplify it away" requirement. The unified mapKey
  gained the kVK_* cases (the libgamewindow cocoa set: 123/0 Left, 124/2
  Right, 125/1 Down, 126/13/7 CW, 6 CCW, 49 Drop, 35 Pause, 15 Restart,
  12/53 Quit — no duplicate case labels with the xkb/VK ranges).
- **Item 6 verification** (better than planned — NO Metal/Cocoa stubs were
  needed): `SkiaMetalOverlay.h` deliberately carries no Metal/Cocoa includes
  (the handles are `void*`), so every touched C++ TU was syntax-checked with
  its real Linux compile command + `-D__APPLE__ -DPURIST_SKIA_METAL=1
  -DSK_BUILD_FOR_UNIX=1 -fsyntax-only` (the SK_BUILD_FOR_UNIX define skips
  Skia's `TargetConditionals.h` include; the metal branches gate on
  PURIST_SKIA_METAL, not __APPLE__): `renderer.cpp`, `tetris_frontend.cpp`,
  `main.cpp`, `SkiaOverlay.cpp`, `DisplayContentsSkia.cpp` — all green.
  `EventLoopMacOS.cpp` compiled natively — green. The two `.mm` files got
  structural checks (brace/paren/bracket balance outside strings/comments,
  `@interface`/`@implementation` ↔ `@end` pairing, the `g_fsPhase`
  definition/extern pair, and the ObjC message-send surface diffed against
  the libgamewindow originals — the only deltas are deliberate:
  `modifierFlags` key forwarding, the MRC `release` calls, the
  `[view window]` borrow).
  **Two real compile bugs found + fixed** by this pass — both would have
  failed the Mac build: `SkiaOverlay.cpp` included the overlay via
  `"SkiaMetalOverlay.h"` (the public header lives in
  `include/purist/graphics/skia/`, not next to the .cpp like the private
  sibling overlays — now the canonical `<purist/graphics/skia/...>` path),
  and `DisplayContentsSkia.cpp` called
  `asMetalOverlay()->setNativeSceneView()` without including the complete
  type (only the forward declaration was in scope).
- **Linux regression**: full rebuild green (the vulkan/GTK4 path is
  untouched except the additive mapKey cases). The e2e re-run
  (`TETRIS_SEED=42 TETRIS_SMOKE_TEST=6 TETRIS_SCREENSHOT=2`) is pending an
  UNLOCKED GNOME session (a locked session starves the GTK4 frame callback —
  environmental, per Part 4.4).

The check scripts are kept in `scripts/` (`apple_sim_check.py`,
`apple_sim_check2.py`, `mm_struct_check.py`) for re-runs after further
edits.

### 2.2 Handoff to your Mac

Part 2 changed the **libpurist submodule** (WindowCocoa.{h,mm},
SkiaMetalOverlay.{h,mm}, EventLoopMacOS.{h,cpp}, the DisplayContents*/
SkiaOverlay hook edits, and the four CMakeLists) — commit + push libpurist
FIRST, then update tetris's gitlink to that commit (you handle all git).

After Part 2 lands and libpurist is pushed again (you handle the git push),
on the Mac:

    git pull && git submodule update --init --recursive
    cmake -G Ninja -DCMAKE_BUILD_TYPE=Release -S . -B build
    cmake --build build

(The skia-world stage builds the `metal` Skia statics on first run —
`build.py`'s `DEFAULT_BACKENDS` has `Darwin: metal`, so plain
`out/static-release` is the host-default dir; no SKIA_OUT_DIR needed.)

---

## Part 3 — macOS: verify + debug on your machine

Same matrix shape as Windows (1.2), with macOS-specific criteria and tools.

### 3.1 Test matrix

1. **Smoke + screenshot**: same commands as 1.2.1 (zsh:
   `TETRIS_SMOKE_TEST=6 TETRIS_SEED=42 TETRIS_SCREENSHOT=2 ./build/tetris`).
   Pass: exit 0, valid BMP, colors match (Metal blit readback is native —
   expect identity like Windows; verify, don't assume).
2. **Resize smoothness (the macOS-specific criterion)**:
   `TETRIS_RESIZE_TEST=1 ./build/tetris` — grow 640→1240, maximize, restore,
   **plus a live corner-drag**. Pass criteria from the design doc: no judder,
   no stretched-content frames, content rescales crisply; the canvas and the
   window land in the same frame (the `repaintSynchronous` handshake working
   — if you see one-frame lag or tearing during drag, the handshake or the
   deferred-release queue is broken). Test on a Retina display **and**, if
   available, move between scaled/unscaled displays (backing-store scale).
3. **Threading invariant**: game must run on the dedicated thread with
   submits off the main thread. Quick check: a hang/deadlock during resize
   almost always means the two-thread handshake wedged — capture a sample
   (below) and look at which thread blocks where.
4. **Quit / focus**: Cmd-Q or window close → clean exit; app deactivation
   (Cmd-Tab) → no stuck keys; minimize/restore → resumes.
5. **Keylog/replay round-trip**: identical commands as 1.2.5; identical-game
   criterion.
6. **Window-size hook + title "Tetris"**: as 1.2.6.

### 3.2 macOS debug playbook

- **Hangs/deadlocks**: `sample tetris 5` (or Activity Monitor → Sample
  Process) while hung; also `lldb -p <pid>` then `thread backtrace all`.
  Attach both thread backtraces to the report — the threaded model means the
  interesting bugs are cross-thread waits (game thread waiting on
  `m_syncDone`, main thread blocked in a synchronous present).
- **Render artifacts** (stretch, judder, black frames): Xcode →
  Product → Scheme → Edit Scheme → Run → Diagnostics → **Metal Frame
  Capture** (or the Xcode GUI's "Capture Metal" on the running process).
  Compare the drawable size/usage flags against
  `libgamewindow/platform/cocoa/renderer.mm`.
- **Crashes**: enable zombie objects + Metal API validation in the scheme's
  Diagnostics pane; `MTLCaptureCommands`/`MetalCaptureEncoder` for the exact
  failing frame.
- **Startup failures**: the `[tetris] FATAL: ...` stderr line names the throw
  site. The macOS init order is NOT the Windows one — threaded mode has no
  negotiateMode. Check it in this order: (1) MAIN thread:
  `createVisualProvider` → `WindowCocoa::Impl::init` (NSApp + menu → window →
  CAMetalLayer created + installed → `setNativeGraphicsContext` adopts the
  device + view into the overlay, once → show); (2) GAME thread:
  `TetrisFrontend::run` → `Renderer::init` → `SkiaMetalOverlay::init`
  (MakeMetal + newCommandQueue over the ADOPTED device — every CAMetalLayer
  write after creation happens on this thread) → `initTextures`. A throw
  before the window appears points at step (1); a black window with the game
  running points at the layer/drawable path in step (2).
- **General rule**: any semantic deviation from
  `libgamewindow/platform/cocoa/{window,renderer}.mm` is a porting bug — diff
  against it before theorizing about macOS behavior.

---

## Part 4 — Finalization: erase libgamewindow (after both platforms verify)

**Status: DONE (code + rebuild + structural checks); the e2e re-run awaits an
unlocked GNOME session.** Windows (Part 1) and macOS (Parts 2–3) both passed
on the user's machines before this part ran.

1. ✅ Remove the `add_subdirectory(libgamewindow)` fallback and the APPLE
   libgamewindow branch from the root `CMakeLists.txt`; delete the
   `libgamewindow/` directory; drop `gamewindow` from every target's link
   set and from the dead legacy blocks kept through Part 2 (built by no
   platform, all still compile-guarded): `main.cpp`'s libgamewindow `#else`
   main, `frontend/renderer.{h,cpp}`'s `gamewindow::createRenderer` path,
   `frontend/tetris_frontend.{h,cpp}`'s libgamewindow mode blocks. Also:
   `TETRIS_USE_LIBPURIST` became fully dead once the legacy blocks were gone
   (every remaining reference was legacy-guarded), so it was removed from the
   root CMakeLists entirely (the three `set(... ON)`, the guard and the
   `target_compile_definitions`); the root `else()` fallback is now a
   `message(FATAL_ERROR ...)`.
2. ✅ Delete the **TEMP-TEST `TETRIS_RESIZE_TEST` hooks** and their comments
   from `libpurist/libpurist_graphics/src/purist/graphics/linux/GTK4DisplayBackend.cpp`,
   `.../win32/WindowWin32.cpp` and `.../macos/WindowCocoa.{h,mm}` — they were
   scaffolding for this transfer (resize parity was verified by hand on
   Windows + macOS before the removal). `TETRIS_FS_TEST` and
   `TETRIS_WINDOW_SIZE` stay.
3. ✅ Sweep stale comments referencing libgamewindow (`main.cpp` header,
   `frontend/renderer.{h,cpp}`, `frontend/tetris_frontend.{h,cpp}`, root
   CMakeLists banner); the design docs got a "historical" note
   (`docs/design/win32-dcomp-never-flicker.md`). libpurist's port-provenance
   comments ("a port of libgamewindow's ...") are kept as historical notes.
4. ⚠️ Final Linux regression (the only platform verifiable here): full
   rebuild ✅ (Ninja, `cmake-build-release`); `scripts/apple_sim_check.py`,
   `scripts/apple_sim_check2.py` and `scripts/mm_struct_check.py` all pass ✅
   (mm_struct_check's message-surface diff skips gracefully — the
   libgamewindow originals are gone). The e2e suite (smoke exit 0,
   statistical parity, quit key + title, keylog/replay round-trip) needs an
   **unlocked** GNOME session — confirmed still locked: the binary inits
   fully (Vulkan/Skia/textures/hooks) and never crashes, but even
   `TETRIS_SMOKE_TEST=1` starves (a locked session issues no compositor
   draws → no GL-area render callbacks), exit 124; environmental, not a
   regression. The old e2e "resize hook" step (`TETRIS_RESIZE_TEST=1`) is
   retired with the hook itself.
5. ⏳ You commit + push everything (libpurist first, then tetris, gitlink in
   sync). Orphan cleanup left by the `libgamewindow/` deletion (both present
   on this machine):
   `git config --remove-section submodule.libgamewindow/third-party/skia-world`
   and `rm -rf .git/modules/libgamewindow` (the submodule's own checkout was
   clean — same commit + remote as libpurist's skia-world).

---

## Reporting format (what to send back from each machine)

For each platform round, one message per failed step (or one "all green"):

- Platform + machine (GPU, macOS/Windows version, display scaling).
- Exact commands + env vars, full stderr/stdout, exit code.
- For visual failures: recording or photos + the BMP when relevant.
- For hangs: `sample`/`thread backtrace all` output.
- For Windows specifically: the screenshot channel-order verdict (step 1.2.2)
  — the only analysis-only item in the whole plan.