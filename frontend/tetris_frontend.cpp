// TetrisFrontend implementation: game loop over TetrisBackend + Renderer.
// Two modes: Linux/Windows — the frontend IS the libpurist contents
// handler (chooseMode() inits the renderer, drawIntoSurface() runs one
// game iteration per frame inside the display backend's frame callback;
// the scene canvas comes from the Skia overlay). macOS — threaded mode:
// run(overlay) drives the loop on the game thread; the Renderer drives
// the libpurist Metal overlay (see frontend/renderer.h).
#include "tetris_frontend.h"

#include "renderer.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <thread>

#ifdef __APPLE__
#include <atomic>
// The full-screen transition phase (0 none, 1 entering, 2 exiting), defined
// at global scope in WindowCocoa.mm and extern-declared by SkiaMetalOverlay.mm.
// During a transition the frame's present is UNTIED from the CATransaction and
// runs on the GAME thread (SkiaMetalOverlay::presentFrame), so the UI thread has
// nothing to present and must not block in the repaint handshake — keeping the
// run loop free to drive the window-frame animation and the space switch.
extern std::atomic<int> g_fsPhase;
#endif

namespace tetris::frontend {

TetrisFrontend::TetrisFrontend() : m_renderer(std::make_unique<Renderer>()) {}
TetrisFrontend::~TetrisFrontend() {}

void TetrisFrontend::pushKey(TetrisBackend::Key k, bool down) {
    // [T-game] trace: stamp the key the instant it enters the queue (the
    // display backend's thread calls this synchronously from the key handler);
    // doFrame() reports the queue age when the game logic drains it.
    const uint64_t now =
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
    std::lock_guard<std::mutex> lock(m_keysMutex);
    m_keys.push_back({k, down, now});
}

#ifdef __APPLE__
// The UI-side API (threaded mode: macOS). The WindowCocoa backend's
// onFrameSync hook drives the synchronous-resize repaint; Linux/Windows
// pull the size from the display backend per frame and never call these.
void TetrisFrontend::setWindowSize(uint32_t w, uint32_t h) {
    const uint32_t oldW = m_pxW.load();
    const uint32_t oldH = m_pxH.load();
    m_pxW.store(w);
    m_pxH.store(h);
    // Wake the game thread so it can resize the renderer this frame, keeping
    // the canvas in sync with the window resize (no one-frame gap / stray line).
    if (w != oldW || h != oldH) {
        m_resizePending.store(true);
        m_frameCv.notify_all();
    }
}

void TetrisFrontend::repaintSynchronous(uint32_t w, uint32_t h) {
    // Keep the render size in lockstep with the window's CURRENT size even when
    // no signal is due: m_pxW is ONLY written here (setWindowSize is dead),
    // so a transient size would otherwise stick — AppKit pre-sizes the window to
    // the full-screen frame for one pump before the enter animation starts,
    // signaling px=3600x2260; when the size returns to 1280x1280 this call
    // early-returns (already at that size) and the free-running loop would keep
    // rendering the STALE 3600x2260 until the next real resize signal.
    m_pxW.store(w);
    m_pxH.store(h);
    // No-op if the buffer is already at this size (the UI loop calls this every
    // frame; only an actual resize does work).
    if (w == m_lastRenderedW.load() && h == m_lastRenderedH.load()) return;
    // Wake the game thread so it renders this size right now.
    // m_syncResize freezes the game (no gravity) for this repaint frame and
    // makes the game thread hand its drawable to uiPresentFrame(). Request it
    // only outside a full-screen transition: during one this function returns
    // early below, so nobody would take the drawable and the game thread would
    // block in syncPresent().
    if (g_fsPhase.load() == 0) m_syncResize.store(true);
    m_resizePending.store(true);
    m_frameCv.notify_all();
    // Full-screen transition: the game thread presents the frame DIRECTLY
    // (the present is untied from the CATransaction — see the g_fsPhase note
    // above and SkiaMetalOverlay::presentFrame), so there is nothing for the
    // UI thread to present here. Returning without the uiPresentFrame()/
    // bookkeeping waits keeps the main run loop unblocked: it keeps committing
    // the window-frame animation and delivering the space-switch notifications
    // at full rate instead of stalling behind the handshake. The next pump
    // re-signals if the animating size moved again (m_lastRendered lags by one
    // frame, which only causes a harmless re-signal).
    if (g_fsPhase.load() != 0) return;
    // Present the new-size frame FROM HERE (the UI thread) — macOS does it
    // inside the resize CATransaction, so the new content and the window's
    // new bounds commit together (same refresh; a game-thread present would
    // land on its own refresh, one frame after the bounds change — the
    // one-frame flicker on zoom/restore). No-op on the other platforms.
    // Skipped when the loop is already gone (a resize racing the quit).
    if (!m_loopDone.load()) m_renderer->uiPresentFrame();
    // Then wait for the game thread's bookkeeping (m_lastRendered == the
    // requested size), so the caller knows the buffer resize is committed
    // before it returns (the toolkit commits the new window size right
    // after, and both must be presented in the same frame).
    std::unique_lock<std::mutex> lock(m_repaintMutex);
    // BOUNDED: a block here forever would wedge the UI thread (on macOS the
    // caller is the main loop / a window event handler — a wedged main thread
    // never processes the full-screen notifications that close the
    // transition: the stuck two-space state). A timeout means the game
    // thread stalled past the handshake's own timeouts; bail and let the
    // next pump retry (the size is still mismatched, and every wait in the
    // handshake is bounded, so it converges instead of deadlocking).
    if (!m_repaintCv.wait_for(lock, std::chrono::seconds(3), [this, w, h] {
            // m_loopDone: the game loop ended (quit) while we were waiting —
            // a resize can race the shutdown; bail instead of blocking.
            return (m_lastRenderedW.load() == w && m_lastRenderedH.load() == h)
                || m_loopDone.load();
        })) {
        static bool s_timeoutLogged = false;
        if (!s_timeoutLogged) {
            s_timeoutLogged = true;
            fprintf(stderr, "[tetris] repaintSynchronous: game loop did not "
                            "confirm the resize within 3 s (timeout)\n");
        }
    }
}

void TetrisFrontend::requestStop() { m_stop.store(true); }
bool TetrisFrontend::done() const { return m_done.load(); }
bool TetrisFrontend::loopDone() const { return m_loopDone.load(); }
void TetrisFrontend::uiShutdownRequested() {
    {
        std::lock_guard<std::mutex> lock(m_shutdownMutex);
        m_uiShutdown = true;
    }
    m_shutdownCv.notify_one();
}
#endif  // __APPLE__

// The env hooks, read once at startup (shared by chooseMode() and run()):
//   TETRIS_SMOKE_TEST      — run exactly N frames, then stop
//   TETRIS_SCREENSHOT(_PATH) — save a BMP at frame N (default: near the end)
//   TETRIS_KEYLOG          — record every key/game event (write)
//   TETRIS_REPLAY          — replay a recorded key/event log (live input off)
void TetrisFrontend::initEnvHooks() {
    if (const char* e = ::getenv("TETRIS_SMOKE_TEST")) m_smokeFrames = atoi(e);
    if (m_smokeFrames < 0) m_smokeFrames = 0;
    if (m_smokeFrames) fprintf(stderr, "[tetris] smoke test: %d frames\n", m_smokeFrames);

    if (const char* e = ::getenv("TETRIS_SCREENSHOT")) m_shotFrame = atoi(e);
    if (m_shotFrame <= 0 && m_smokeFrames > 4) m_shotFrame = m_smokeFrames - 3;  // default: near the end
    m_shotPath = "tetris_shot.bmp";
    if (const char* e = ::getenv("TETRIS_SCREENSHOT_PATH")) m_shotPath = e;
    if (m_shotFrame > 0) fprintf(stderr, "[tetris] screenshot at frame %d -> %s\n", m_shotFrame, m_shotPath);

    // Replay instrumentation: the key/event log (write) and the replay
    // input (read).
    if (const char* e = ::getenv("TETRIS_KEYLOG")) {
        m_keylog = ::fopen(e, "w");
        if (m_keylog == nullptr)
            fprintf(stderr, "[tetris] keylog %s: cannot open\n", e);
    }
    if (const char* e = ::getenv("TETRIS_REPLAY")) {
        std::FILE* f = ::fopen(e, "r");
        if (f == nullptr) {
            fprintf(stderr, "[tetris] replay %s: cannot open\n", e);
        } else {
            char line[256];
            while (::fgets(line, sizeof line, f) != nullptr) {
                double t = 0.0;
                int key = 0, down = 0;
                if (::sscanf(line, "K t=%lf frame=%*d key=%d down=%d",
                             &t, &key, &down) == 3) {
                    m_replay.push_back({t, (TetrisBackend::Key)key, down != 0});
                }
            }
            ::fclose(f);
            m_replayMode = true;
            fprintf(stderr, "[tetris] replay: %zu events from %s\n",
                    m_replay.size(), e);
        }
    }
}

// The window-size mode proposed by chooseMode(): a plain (width, height)
// pair. The WindowGTK4 backend reads getWidth()/getHeight() to size the
// window before mapping it (the refresh rate is the compositor's frame
// clock — getFreq() is unused there).
class TetrisMode : public purist::graphics::Mode {
public:
    TetrisMode(uint32_t w, uint32_t h) : m_w(w), m_h(h) {}
    uint32_t getWidth() const override { return m_w; }
    uint32_t getHeight() const override { return m_h; }
    float getFreq() const override { return 60.0f; }
private:
    uint32_t m_w, m_h;
};

std::shared_ptr<purist::graphics::Mode> TetrisFrontend::chooseMode(
    std::shared_ptr<pgs::SkiaOverlay> skiaOverlay,
    const std::list<std::shared_ptr<purist::graphics::Mode>>& modes,
    bool supportsCustom) {
    (void)supportsCustom;  // the Window* platforms always pass true
    // TETRIS_WINDOW_SIZE="w h" (test hook, like TETRIS_SMOKE_TEST): the
    // window size in device pixels; absent/bad -> the backend's default mode
    // (640x640, modes.front()).
    uint32_t winW = 0, winH = 0;
    if (const char* e = ::getenv("TETRIS_WINDOW_SIZE")) {
        if (sscanf(e, "%u %u", &winW, &winH) == 2 && winW >= 32 && winH >= 32) {
            fprintf(stderr, "[tetris] window size override: %ux%u\n", winW, winH);
        } else {
            fprintf(stderr, "[tetris] bad TETRIS_WINDOW_SIZE '%s' (want 'w h'); "
                            "using the default\n", e);
            winW = winH = 0;
        }
    }

    // Initialize the renderer on the overlay's GrDirectContext BEFORE the
    // window is created (the overlay is owned by the contents-handler
    // adapter — the renderer keeps a reference). Every overlay other than
    // the EGL one has its context ready here: the Vulkan overlay builds its
    // stack in its constructor, the ANGLE overlay's context comes up through
    // setNativeGraphicsContext (WindowWin32 runs that before negotiateMode),
    // and the Metal overlay never reaches this call (the macOS threaded mode
    // inits the renderer on the game thread, in run()). The Raster overlay
    // has no context at all — Renderer::init fails on it, exactly as before
    // (raster is not a tetris configuration).
    // EXCEPTION — the EGL overlay (BareKMSDRM): GrDirectContexts::MakeGL
    // queries the GL driver (glGetString & co), so the context can only be
    // built once the framebuffer's EGL context is current — which is AFTER
    // chooseMode() (the EGL targets do not exist yet). That overlay creates
    // its context lazily in updateBuffer(); for it the renderer init is
    // deferred to the first drawIntoSurface() (which runs right after
    // updateBuffer() has made the context current).
    // (asEGLOverlay() is the type test; the context check goes through the
    // base pointer — SkiaEGLOverlay.h is a private header of the skia lib.)
    if (skiaOverlay && skiaOverlay->asEGLOverlay() && !skiaOverlay->getSkiaContext()) {
        m_initDone = false;  // deferred: drawIntoSurface() inits the renderer
    } else if (!m_renderer->init(std::move(skiaOverlay))) {
        fprintf(stderr, "[tetris] renderer init failed\n");
        return nullptr;  // the backend turns this into a logic_error
    } else {
        m_initDone = true;
    }
    initEnvHooks();

    if (winW && winH) return std::make_shared<TetrisMode>(winW, winH);
    return modes.empty() ? std::make_shared<TetrisMode>(640, 640)
                         : modes.front();
}

void TetrisFrontend::drawIntoSurface(
    std::shared_ptr<purist::graphics::Display> display,
    std::shared_ptr<pgs::SkiaOverlay> skiaOverlay,
    int pixelW, int pixelH, SkCanvas& canvas, bool refreshed) {
    (void)display; (void)refreshed;
    if (!m_initDone) {
        // Deferred renderer init (the EGL/BareKMSDRM overlay): updateBuffer()
        // has just created the GrDirectContext on this frame's now-current
        // EGL context — build the textures on it now (one time). A failure
        // stops the event loop (same contract as chooseMode's nullptr).
        if (!m_renderer->init(skiaOverlay)) {
            fprintf(stderr, "[tetris] renderer init failed (deferred)\n");
            if (auto plat = m_platform.lock()) plat->stop();
            return;
        }
        m_initDone = true;
    }

    // One-shot diagnostic: the first frame reaching the game loop. A run
    // that never prints this line never got a frame callback from the
    // display backend at all (window unmapped / frame clock starved): the
    // event loop alone keeps polling forever, and frame-driven hooks (the
    // smoke test's frame counter lives in doFrame()) never fire.
    static bool firstFrameLogged = false;
    if (!firstFrameLogged) {
        firstFrameLogged = true;
        fprintf(stderr, "[tetris] first frame drawn (%dx%d)\n", pixelW, pixelH);
    }

    // Frame dt: steady-clock deltas between the
    // backend's frame callbacks; the first frame's dt is 0.
    using clock = std::chrono::steady_clock;
    const int64_t nowNs =
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            clock::now().time_since_epoch()).count();
    double dt = 0.0;
    if (m_lastFrameNs != 0)
        dt = double(nowNs - (int64_t)m_lastFrameNs) * 1e-9;
    m_lastFrameNs = (uint64_t)nowNs;

    // Quit before drawing (the quit key landed on the previous frame, or the
    // smoke test already ended): stop the event loop right away.
    if (m_stop.load() || m_backend.quitRequested()) {
        if (auto p = m_platform.lock()) p->stop();
        return;
    }

    // One game iteration: input drain, backend update, scene draw into the
    // overlay's canvas (doFrame), the screenshot/smoke hooks.
    doFrame((uint32_t)pixelW, (uint32_t)pixelH, dt, &canvas);

    // Smoke test ended / quit key: stop the event loop — the backend checks
    // shouldQuit() after this iteration and Platform::run() returns (main()
    // then calls shutdownNow() while the libpurist stack is still alive).
    if (m_stop.load() || m_backend.quitRequested()) {
        if (auto p = m_platform.lock()) p->stop();
    }
}

#ifdef __APPLE__
// --- macOS threaded mode (libpurist) ----------------------------------------

void TetrisFrontend::run(std::shared_ptr<pgs::SkiaOverlay> overlay) {
    // Initialize the renderer on the Metal overlay: the game thread builds
    // the Metal stack (the command queue + the GrDirectContext over the
    // adopted CAMetalLayer's device — the WindowCocoa backend installed the
    // layer on the main thread before the window was shown and adopted the
    // overlay's handles through setNativeGraphicsContext) + the env hooks.
    if (!m_renderer->init(std::move(overlay))) {
        m_loopDone.store(true);
        m_done.store(true);
        return;
    }
    m_initDone = true;
    initEnvHooks();

    using clock = std::chrono::steady_clock;
    auto now = clock::now();

    // Stops on requestStop() (window close / quit key) or the backend's
    // Quit key / the smoke test.
    while (!m_stop.load() && !m_backend.quitRequested()) {
        auto t = clock::now();
        const double dt = std::chrono::duration<double>(t - now).count();
        now = t;

        doFrame(m_pxW.load(), m_pxH.load(), dt);

        // Pace the loop to ~60 fps, but wake immediately on a resize so the
        // canvas keeps up with the window (see m_resizePending / m_frameCv).
        {
            std::unique_lock<std::mutex> lock(m_frameMutex);
            m_frameCv.wait_for(lock, std::chrono::milliseconds(16),
                               [this] { return m_resizePending.load(); });
            m_resizePending.store(false);
        }
    }

    // The game ended (quit key / smoke test): stop the platform's event loop
    // so Platform::run() returns (main() then signals the UI shutdown and
    // joins this thread). setPlatform() ran before this thread started
    // (main()), so the weak_ptr resolves — on the window-close path the loop
    // is already gone and stop() is a no-op.
    if (auto p = m_platform.lock()) p->stop();

    m_backend.saveHighScore();
    m_loopDone.store(true);
    // Wake any UI thread parked in repaintSynchronous() (a resize racing the
    // shutdown); its predicate now sees m_loopDone.
    m_repaintCv.notify_all();
    {
        std::unique_lock<std::mutex> lock(m_shutdownMutex);
        m_shutdownCv.wait(lock, [this] { return m_uiShutdown; });
    }
    // The renderer teardown releases the GPU resources (the Metal overlay's
    // shutdown releases the adopted device/view retains — the WindowCocoa
    // contract: this runs on the game thread, BEFORE main() destroys the
    // display backend) and drains the outstanding GPU work; after this
    // returns nothing of the renderer is left running.
    m_renderer->shutdown();
    m_done.store(true);
}

void TetrisFrontend::onFrameSync(uint32_t w, uint32_t h) {
    // The WindowCocoa backend's frame-sync trigger (windowDidResize + every
    // pump tick): the synchronous-resize repaint (repaintSynchronous
    // early-returns when the size already matches the last presented frame;
    // the frame's present runs on THIS thread inside the resize
    // CATransaction — uiPresentFrame).
    repaintSynchronous(w, h);
}
#endif  // __APPLE__

void TetrisFrontend::doFrame(uint32_t pixelW, uint32_t pixelH, double dt,
                             SkCanvas* canvas) {
    // Replay: feed the recorded key events at their recorded game times
    // (before the update, like the original run's pushes). Live input is
    // ignored in replay mode so the run stays deterministic.
    if (m_replayMode) {
        while (m_replayIdx < m_replay.size() &&
               m_replay[m_replayIdx].t <= m_gameTimeMs) {
            const ReplayEvent& e = m_replay[m_replayIdx++];
            if (e.down) m_backend.keyDown(e.key);
            else        m_backend.keyUp(e.key);
        }
    }

    // Input: drain the key state changes pushed by the UI thread.
    {
        std::lock_guard<std::mutex> lock(m_keysMutex);
        /* [T-game] trace: the age of the drained keys = the real input ->
         * game-logic latency (pushKey stamp -> this drain).  On KMS this is
         * bracketed by the [T-in] kernel-lag line (input arrival) and the
         * [T-flip] scanout lines (update -> screen); a large age here means
         * the key waited in the queue for the next frame's draw. */
        if (!m_keys.empty()) {
            const uint64_t now =
                std::chrono::duration_cast<std::chrono::nanoseconds>(
                    std::chrono::steady_clock::now().time_since_epoch()).count();
            const double oldest = (double)(now - m_keys.front().t_ns) / 1e6;
            const double newest = (double)(now - m_keys.back().t_ns) / 1e6;
            ::printf("[T-game] drain %zu key(s) frame=%d: oldest %.2f ms, newest %.2f ms\n",
                     m_keys.size(), m_frameNo, oldest, newest);
            ::fflush(stdout);
        }
        while (!m_keys.empty()) {
            const KeyEvent e = m_keys.front();
            m_keys.pop_front();
            if (m_replayMode) continue;  // recorded input only
            if (m_keylog != nullptr) {
                ::fprintf(m_keylog, "K t=%.3f frame=%d key=%d down=%d\n",
                          m_gameTimeMs, m_frameNo, (int)e.key, e.down ? 1 : 0);
                ::fflush(m_keylog);
            }
            if (e.down) m_backend.keyDown(e.key);
            else        m_backend.keyUp(e.key);
        }
    }

    // Advance game logic by the real elapsed time (drives gravity). During a
    // synchronous resize repaint the game is frozen (the canvas is resizing).
    const bool syncResize = m_syncResize.exchange(false);
    if (!syncResize) {
        m_backend.update(dt);
        m_gameTimeMs += dt * 1000.0;
    }
    if (syncResize) m_renderer->setSyncResize(true);

    // Render. The event log tags the state changes (spawn / clear / game
    // over) with the same clock the key log uses.
    const TetrisBackend::Snapshot s = m_backend.state();
    if (m_keylog != nullptr && m_havePrev) {
        const int spawn = (m_prev.piece[0].y - s.piece[0].y >= 3) ? 1 : 0;
        if (spawn || s.lines != m_prev.lines || s.score != m_prev.score ||
            s.gameOver != m_prev.gameOver) {
            ::fprintf(m_keylog, "E t=%.3f frame=%d spawn=%d score=%ld lines=%d over=%d\n",
                      m_gameTimeMs, m_frameNo, spawn, s.score, s.lines,
                      s.gameOver ? 1 : 0);
            ::fflush(m_keylog);
        }
    }
    m_prev = s;
    m_havePrev = true;
#ifndef __APPLE__
    // The libpurist mode (Linux/Windows) draws into the overlay's scene
    // canvas (handed in by the display backend's frame callback); the
    // overlay re-creates it on resize, so there is nothing to resize here.
    m_renderer->renderScene(s, pixelW, pixelH, canvas);
#else
    // macOS (threaded): render() drives the Metal overlay's per-frame
    // drawable (resize -> prepareView -> the drawable's surface;
    // canvas == nullptr).
    m_renderer->render(s, pixelW, pixelH);
#endif
    m_renderer->endFrame();
    // On a synchronous resize, wait until this frame's present has been
    // committed before waking repaintSynchronous(): on macOS the present is
    // committed by the UI thread inside the resize transaction (uiPresentFrame
    // below it), so the content lands in the same commit as the window's new
    // size; on the other platforms the present already landed with the frame.
    if (syncResize) {
        m_renderer->syncPresent();
        m_renderer->setSyncResize(false);
    }
    // Record the size that was just presented so repaintSynchronous() can
    // wait for it (guarantees the buffer resize is committed).
    m_lastRenderedW.store(pixelW);
    m_lastRenderedH.store(pixelH);
    m_repaintCv.notify_all();
    ++m_frameNo;

    if (m_shotFrame > 0 && m_frameNo == m_shotFrame) {
        m_renderer->requestScreenShot(m_shotPath);
    }

    if (m_smokeFrames > 0 && --m_smokeFrames == 0) m_stop.store(true);
}

// Shared by all modes: tear everything down (save the high score, release the
// renderer's GPU resources). On libpurist main() calls this right after
// Platform::run() returns — while the libpurist stack (the Vulkan device, the
// overlay's GrDirectContext) is still alive.
void TetrisFrontend::shutdownNow() {
    if (!m_initDone) {
        m_loopDone.store(true);
        m_done.store(true);
        return;
    }
    m_backend.saveHighScore();
    m_renderer->shutdown();
    m_initDone = false;
    m_loopDone.store(true);
    m_done.store(true);
}

}  // namespace tetris::frontend
