// ============================================================================
//  TetrisFrontend — the Skia-based frontend.
//  ---------------------------------------------------------------------------
//  Owns the game loop: drives a TetrisBackend and a Renderer. Three modes:
//
//  libpurist (Linux/Windows, TETRIS_USE_LIBPURIST): the frontend IS the
//  libpurist contents handler (SkiaDisplayContentsHandler) — chooseMode()
//  negotiates the window size and initializes the renderer before the window
//  is created, drawIntoSurface() runs one game iteration per frame inside the
//  display backend's frame callback (WindowGTK4 on Linux, WindowWin32 on
//  Windows; the Skia overlay — Vulkan on Linux, ANGLE-over-D3D11 on Windows —
//  owns the scene surface; the frontend draws into the canvas it is handed).
//  The platform's event loop is stopped when the smoke test ends or the game
//  quits; shutdownNow() tears everything down after the loop returns.
//
//  libpurist threaded (macOS, TETRIS_USE_LIBPURIST + __APPLE__): run() runs
//  the loop on a dedicated game thread — it owns the Renderer and all the
//  Metal submits (the libpurist Metal overlay draws into the WindowCocoa
//  backend's CAMetalLayer drawables); the main thread pumps the Cocoa event
//  loop and drives the synchronous-resize handshake (the backend's
//  onFrameSync hook -> repaintSynchronous; the frame's present moves to the
//  main thread so it commits with the window's new bounds). The game-end
//  path stops the platform's event loop through m_platform; the window-close
//  path stops it the other way round (main() then signals + joins the game
//  thread, which tears the renderer down itself).
//
//  Callback (libgamewindow's Windows composition window): the game runs on
//  the UI thread, driven from the composition window's frame callback (paced
//  by the vsync present). init() prepares the renderer single-threaded on the
//  UI thread, frame() runs one update+render iteration inside the callback,
//  and shutdownNow() tears everything down. The modes communicate through
//  atomics and a small mutex-guarded key queue. (Legacy: Windows builds now
//  go through the libpurist mode above — this mode only remains for the
//  libgamewindow build, where nothing drives it.)
//
//  The macOS threaded mode drives the libpurist Metal overlay directly
//  (frontend/renderer.h documents the frame flow); the libgamewindow modes
//  drive the libgamewindow UI library (platform/cocoa/renderer.* behind the
//  generic gamewindow::Renderer interface that the game's Renderer owns).
// ============================================================================
#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <memory>
#include <mutex>
#include <vector>

#include "tetris_backend.h"
#ifndef TETRIS_USE_LIBPURIST
#include "ui/window.h"
#else
#include <list>
#include <string>

#include <SkCanvas.h>
#include <purist/Platform.h>
#include <purist/graphics/Display.h>
#include <purist/graphics/Mode.h>
#include <purist/graphics/skia/DisplayContentsSkia.h>
namespace pgs = purist::graphics::skia;  // the contents-handler namespace
#endif

class SkCanvas;  // doFrame's optional canvas (the full header is included
                 // above under TETRIS_USE_LIBPURIST; a forward declaration
                 // is all the libgamewindow modes need).

namespace tetris::frontend {

class Renderer;

class TetrisFrontend
#ifndef TETRIS_USE_LIBPURIST
    // The libgamewindow modes: not a libpurist handler (plain class).
#else
    // The libpurist mode: the frontend IS the contents handler — the Skia
    // adapter (DisplayContentsHandlerForSkia) calls chooseMode() to negotiate
    // the window size / init the renderer before the window is created, and
    // drawIntoSurface() every frame from the GTK4 backend's render callback.
    : public pgs::SkiaDisplayContentsHandler
#endif
{
public:
    TetrisFrontend();
    ~TetrisFrontend();
    TetrisFrontend(const TetrisFrontend&) = delete;
    TetrisFrontend& operator=(const TetrisFrontend&) = delete;

    // --- shared by all modes --------------------------------------------------
    // A key state change from the UI layer (down = the key was pressed,
    // up = released). The platform deduplicates the system's key
    // auto-repeat: one down per physical press, one up per release — the
    // game's own repeater (TetrisBackend) decides when a held key repeats.
    void pushKey(TetrisBackend::Key k, bool down);

#ifdef TETRIS_USE_LIBPURIST
    // --- libpurist contents-handler overrides --------------------------------
    // The libpurist handler chain (title / chooseMode / drawIntoSurface).

    // The window title (purist::graphics::skia handler chain).
    std::string title() override { return "Tetris"; }

    // Negotiate the window size (TETRIS_WINDOW_SIZE override) and initialize
    // the renderer — called BEFORE the window is created (the overlay is
    // already set up at this point). The returned mode carries the size the
    // WindowGTK4 backend creates the window with; returns nullptr only when
    // the renderer fails to initialize.
    std::shared_ptr<purist::graphics::Mode> chooseMode(
        std::shared_ptr<pgs::SkiaOverlay> skiaOverlay,
        const std::list<std::shared_ptr<purist::graphics::Mode>>& modes,
        bool supportsCustom) override;

    // One game iteration + one scene draw, inside the GTK4 backend's frame
    // callback: advance the game (dt from the last frame), render the scene
    // into `canvas`, hand the frame over. Stops the platform's event loop
    // (platform->stop()) when the smoke test ends or the game quits.
    void drawIntoSurface(std::shared_ptr<purist::graphics::Display> display,
                         std::shared_ptr<pgs::SkiaOverlay> skiaOverlay,
                         int pixelW, int pixelH, SkCanvas& canvas,
                         bool refreshed) override;

    // Hand the running platform to the frontend (called by main() after
    // Platform::run is set up): drawIntoSurface needs it to stop the event
    // loop when the game ends. nullptr until then.
    void setPlatform(std::shared_ptr<purist::Platform> platform) {
        m_platform = std::move(platform);
    }

#ifdef __APPLE__
    // --- macOS threaded mode (libpurist) ------------------------------------
    // Run the game loop on the calling (game) thread: initialize the renderer
    // on the Metal overlay (the game thread builds the stack — the WindowCocoa
    // backend installed the CAMetalLayer on the main thread before the window
    // was shown), then one game iteration per ~16 ms tick (woken early on a
    // resize), presenting every frame on this thread. Stops on requestStop()
    // or the backend's Quit key (then it stops the platform's event loop
    // through m_platform — setPlatform MUST have run before the thread
    // starts), waits for uiShutdownRequested(), then tears the renderer down
    // (the overlay releases the adopted device/view retains on the game
    // thread, before main() destroys the display backend).
    void run(std::shared_ptr<pgs::SkiaOverlay> overlay);

    // The frame-sync trigger (DisplayContentsHandler::onFrameSync — the
    // WindowCocoa backend calls it from windowDidResize and at the end of
    // every pump tick): repaint the canvas at (w, h) synchronously (the
    // synchronous-resize handshake; a no-op when the size already matches
    // the last presented frame).
    void onFrameSync(uint32_t w, uint32_t h) override;
#endif

    // Tear everything down (run the GPU shutdown while the libpurist stack
    // is still alive). Linux/Windows: main() calls this right after
    // Platform::run() returns, BEFORE the platform/handler objects are
    // destroyed. (The macOS threaded mode does its teardown inside run();
    // legacy: on the UI thread after the last frame().)
    void shutdownNow();
#else

    // --- threaded mode (libgamewindow, macOS) --------------------------------
    // Run the game loop on the calling thread.
    // win: native window data from the UI layer (window handle +
    // platform context handles for the renderer's platformInit).
    void run(const UiWindow* win);

    // --- callback mode (libgamewindow, Windows composition window) -----------
    // Initialize the renderer on the calling (UI) thread. Must be called
    // before frame(); the renderer is then driven single-threaded from that
    // thread.
    bool init(const UiWindow* win);
    // One game iteration: update + render + endFrame. Called from the GL
    // area's render callback (the UI thread) with the new pixel size.
    void frame(uint32_t pixelW, uint32_t pixelH, double dt);
#endif

#if !defined(TETRIS_USE_LIBPURIST) || defined(__APPLE__)
    // --- UI-side API (threaded mode: macOS libpurist + the legacy modes) ----
    // Update the target pixel size (non-blocking, threaded mode). If it
    // changed, the game thread is woken so it resizes the renderer + renders
    // the new size on its next iteration.
    void setWindowSize(uint32_t pixelW, uint32_t pixelH);
    // Force the game thread to resize the renderer to (pixelW, pixelH) and
    // submit one frame, blocking the caller until that frame has actually
    // been presented (threaded mode: the canvas must land in the same frame
    // as the window resize — macOS presents the frame FROM HERE,
    // uiPresentFrame, inside the resize CATransaction, so the new-size
    // content and the window's new bounds commit together).
    void repaintSynchronous(uint32_t pixelW, uint32_t pixelH);
    void requestStop();
    bool done() const;
    bool loopDone() const;
    void uiShutdownRequested();
#endif  // !TETRIS_USE_LIBPURIST || __APPLE__

private:
#ifndef TETRIS_USE_LIBPURIST
    // Renderer init + env hooks (the libgamewindow modes' entry point; the
    // libpurist mode does both from chooseMode()). Returns false when the
    // renderer cannot start.
    bool start(const UiWindow* win);
#endif
    // The env hooks (TETRIS_SMOKE_TEST / TETRIS_SCREENSHOT / TETRIS_KEYLOG /
    // TETRIS_REPLAY), read once at startup — shared by start() and
    // chooseMode().
    void initEnvHooks();
    // One game iteration (input, update, render, endFrame, hooks). `canvas`
    // is the libpurist overlay's scene canvas (non-null on Linux/Windows;
    // the macOS threaded mode and the libgamewindow modes render through
    // their own per-frame surface, canvas == nullptr).
    void doFrame(uint32_t pixelW, uint32_t pixelH, double dt,
                 SkCanvas* canvas = nullptr);

    TetrisBackend m_backend;
    std::unique_ptr<Renderer> m_renderer;
    bool m_initDone = false;

    std::mutex m_keysMutex;
    struct KeyEvent { TetrisBackend::Key key; bool down; };
    std::deque<KeyEvent> m_keys;
    std::atomic<uint32_t> m_pxW{640}, m_pxH{640};
    std::atomic<bool> m_stop{false};
    std::atomic<bool> m_done{false};
    std::atomic<bool> m_loopDone{false};
    std::mutex m_shutdownMutex;
    std::condition_variable m_shutdownCv;
    bool m_uiShutdown{false};
    // Wakes the game thread immediately on a resize so the renderer's resize
    // runs in the same frame as the window resize (avoids a visible gap while
    // the old,
    // smaller buffer is still up). The game thread waits on this with a 16 ms
    // timeout, so normal frame pacing is unchanged.
    std::mutex m_frameMutex;
    std::condition_variable m_frameCv;
    // Persistent "a resize is pending" flag used as the CV predicate. A plain
    // notify can be lost if it lands between the game thread's render and its
    // wait; the flag guarantees the new size is picked up on the very next frame.
    std::atomic<bool> m_resizePending{false};
    // Size last submitted by the game thread. repaintSynchronous() waits until
    // this matches the requested size, guaranteeing the buffer resize has been
    // committed before the caller (the UI render pass) proceeds.
    std::atomic<uint32_t> m_lastRenderedW{0}, m_lastRenderedH{0};
    std::mutex m_repaintMutex;
    std::condition_variable m_repaintCv;
    // Set by repaintSynchronous(); consumed by the game loop, which skips the
    // gravity update for that frame (freezes the game while the canvas resizes).
    std::atomic<bool> m_syncResize{false};

#ifdef TETRIS_USE_LIBPURIST
    // The running libpurist Platform (owned by main()): drawIntoSurface stops
    // its event loop when the game ends (smoke test finished / quit key).
    // Weak — main() holds the only strong reference.
    std::weak_ptr<purist::Platform> m_platform;
    // Steady-clock timestamp (ns) of the previous frame — the frame dt source
    // (libgamewindow parity: the first frame's dt is 0).
    uint64_t m_lastFrameNs = 0;
#endif

    // Frame hooks (TETRIS_SMOKE_TEST / TETRIS_SCREENSHOT), set in start() /
    // initEnvHooks().
    int m_smokeFrames = 0;
    int m_shotFrame = 0;
    const char* m_shotPath = "tetris_shot.bmp";
    int m_frameNo = 0;

    // --- deterministic replay instrumentation (diagnostics) -----------------
    // TETRIS_SEED pins the backend's piece bag; TETRIS_KEYLOG records every
    // key event (and the game events: spawn / clear / game over) with the
    // game-time clock; TETRIS_REPLAY replays such a log (live input is
    // ignored). The clock is the backend's own time base (ms of accumulated
    // dt, frozen on synchronous-resize frames): gravity and the key repeater
    // are accumulator-driven, so a run fed at these times sees the same
    // timing regardless of the frame pacing.
    double m_gameTimeMs = 0.0;
    std::FILE* m_keylog = nullptr;
    bool m_replayMode = false;
    struct ReplayEvent { double t; TetrisBackend::Key key; bool down; };
    std::vector<ReplayEvent> m_replay;
    size_t m_replayIdx = 0;
    // The previous frame's snapshot, for the event log.
    bool m_havePrev = false;
    TetrisBackend::Snapshot m_prev;
};

}  // namespace tetris::frontend
