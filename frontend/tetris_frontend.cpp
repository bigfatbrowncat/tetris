// TetrisFrontend implementation: game loop over TetrisBackend + Renderer.
// Platform-agnostic: the Renderer drives the libgamewindow platform renderer
// (gamewindow::createRenderer, see frontend/renderer.h).
#include "tetris_frontend.h"

#include "renderer.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <thread>

namespace tetris::frontend {

TetrisFrontend::TetrisFrontend() : m_renderer(std::make_unique<Renderer>()) {}
TetrisFrontend::~TetrisFrontend() {}

void TetrisFrontend::pushKey(TetrisBackend::Key k, bool down) {
    std::lock_guard<std::mutex> lock(m_keysMutex);
    m_keys.push_back({k, down});
}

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
    // No-op if the buffer is already at this size (the UI loop calls this every
    // frame; only an actual resize does work).
    if (w == m_lastRenderedW.load() && h == m_lastRenderedH.load()) return;
    m_pxW.store(w);
    m_pxH.store(h);
    // Wake the game thread so it renders this size right now.
    // m_syncResize freezes the game (no gravity) for this repaint frame.
    m_syncResize.store(true);
    m_resizePending.store(true);
    m_frameCv.notify_all();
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

bool TetrisFrontend::start(const UiWindow* win) {
    if (m_initDone) return true;
    if (!m_renderer->init(win)) return false;
    m_initDone = true;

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

    return true;
}

void TetrisFrontend::doFrame(uint32_t pixelW, uint32_t pixelH, double dt) {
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
    m_renderer->render(s, pixelW, pixelH);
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

void TetrisFrontend::run(const UiWindow* win) {
    if (!start(win)) {
        m_loopDone.store(true);
        m_done.store(true);
        return;
    }

    using clock = std::chrono::steady_clock;
    auto now = clock::now();

    // Stops on requestStop() (UI close button) or the backend's Quit key.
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

    m_backend.saveHighScore();
    m_loopDone.store(true);
    // Wake any UI thread parked in repaintSynchronous() (a resize racing the
    // shutdown); its predicate now sees m_loopDone.
    m_repaintCv.notify_all();
    {
        std::unique_lock<std::mutex> lock(m_shutdownMutex);
        m_shutdownCv.wait(lock, [this] { return m_uiShutdown; });
    }
    // The renderer teardown releases its GPU resources and drains any
    // outstanding GPU work; after this returns nothing of the renderer is
    // left running.
    m_renderer->shutdown();
    m_done.store(true);
}

// --- callback mode (Linux GTK GL area, Windows) ------------------------------

bool TetrisFrontend::init(const UiWindow* win) {
    return start(win);
}

void TetrisFrontend::frame(uint32_t pixelW, uint32_t pixelH, double dt) {
    if (!m_initDone) return;
    if (m_stop.load() || m_backend.quitRequested()) {
        m_loopDone.store(true);
        return;
    }
    doFrame(pixelW, pixelH, dt);
    if (m_stop.load() || m_backend.quitRequested()) {
        m_loopDone.store(true);
    }
}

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
