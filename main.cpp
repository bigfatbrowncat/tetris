// ============================================================================
//  Tetris — entry point (platform-specific wiring).
//  ---------------------------------------------------------------------------
//  Linux (libpurist): the window + event pump is libpurist's WindowGTK4
//  display backend (GTK4 window; the frame is a Vulkan-rendered dma-buf
//  blitted by a GLES2 GL area), the game runs inside the backend's frame
//  callback through the frontend's drawIntoSurface() (the frontend IS the
//  libpurist contents handler). This file wires the platform + the keyboard
//  (GDK keysyms -> backend keys) and tears everything down after the event
//  loop returns.
//
//  Windows (libpurist): the window + event pump is libpurist's WindowWin32
//  display backend (a never-flickering DComp/DXGI window; the game runs
//  inside the backend's frame callback through the frontend's
//  drawIntoSurface(), like the GTK4 path), the frame is an ANGLE-over-D3D11
//  scene texture blitted to the composition swap chain (libpurist's
//  graphics_skia). This file wires the keyboard (Win32 VK codes -> backend
//  keys, through libpurist's KeyboardHandler exactly like the GTK4 path
//  does with GDK keysyms) and tears everything down after the event loop
//  returns.
//
//  macOS (libpurist): the window + event pump is libpurist's WindowCocoa
//  display backend (an NSWindow with a CAMetalLayer content view); the game
//  runs in THREADED mode: a dedicated game thread (TetrisFrontend::run)
//  owns the renderer and all the Metal submits (the libpurist Metal overlay
//  draws into the per-frame drawables), the main thread pumps the Cocoa
//  event loop and drives the synchronous-resize handshake (the backend's
//  onFrameSync hook -> the frontend's repaintSynchronous). This file wires
//  the keyboard (kVK_* hardware key codes -> backend keys, through
//  libpurist's KeyboardHandler exactly like the other platforms do) and
//  stops + joins the game thread after the event loop returns.
//
//  Game logic is the backend (libtetrisback); the Skia game loop and the
//  common renderer are the frontend (libtetrisfront).
//
//  Controls:
//    Arrow keys / A D : move left / right
//    Arrow down / S   : soft drop
//    Arrow up / W / X : rotate clockwise
//    Z                : rotate counter-clockwise
//    Space            : hard drop
//    P                : pause
//    R                : restart
//    Q / Esc          : quit
//
//  Holding left / right / down / up: the game moves the piece with its own
//  repeater — one step immediately on the press, a pause of one DT, then
//  one step per DT while the key is held (DT runs from 110 ms at level 0
//  down to 51.2/1.05 ≈ 48.76 ms at level 10+, linearly in between; up
//  (rotate CW) repeats at 75% of the movement frequency). The system's key
//  auto-repeat is ignored (its delay and rate vary from system to system).
// ============================================================================

#include "tetris_frontend.h"

#include <purist/Platform.h>
#include <purist/graphics/VisualProvider.h>
#include <purist/input/KeyboardHandler.h>

#include <cstdio>
#include <memory>
#include <thread>

using namespace tetris;           // TetrisBackend
using namespace tetris::frontend; // TetrisFrontend

namespace p   = purist;
namespace pg  = purist::graphics;
namespace pi  = purist::input;
namespace pgs = purist::graphics::skia;

// Keyboard: the display backend forwards the window's key events to the
// KeyboardHandler. The WindowGTK4 backend delivers layoutCode = the xkb
// keysym; the WindowWin32 backend delivers layoutCode = the Win32 VK code
// (rawCode = the hardware scan code); the WindowCocoa backend delivers
// layoutCode = rawCode = the kVK_* hardware key code. All backends
// deduplicate the system's key auto-repeat (repeat == true on the re-fires
// of a held key) and flush the held keys when the window loses focus. Map
// the codes to backend keys and push them into the frontend (the literal
// values are the xkb keysym codes, the VK codes and the kVK_* codes — no
// GTK/D3D/Cocoa includes needed here).
class TetrisKeyboard : public pi::KeyboardHandler {
public:
    explicit TetrisKeyboard(std::shared_ptr<TetrisFrontend> frontend)
        : m_frontend(std::move(frontend)) {}

    void onKeyPress(pi::Keyboard&, pi::LayoutCode layoutCode, pi::RawCode,
                    pi::Modifiers, pi::Leds, bool repeat) override {
        if (repeat) return;  // auto-repeat: the game's own repeater paces held keys
        if (const auto k = mapKey(layoutCode); k != TetrisBackend::Key::None)
            m_frontend->pushKey(k, true);
    }

    void onKeyRelease(pi::Keyboard&, pi::LayoutCode layoutCode, pi::RawCode,
                      pi::Modifiers, pi::Leds) override {
        if (const auto k = mapKey(layoutCode); k != TetrisBackend::Key::None)
            m_frontend->pushKey(k, false);
    }

private:
    static TetrisBackend::Key mapKey(pi::LayoutCode layoutCode) {
        switch (layoutCode) {
            // --- WindowGTK4 (xkb keysyms) ---
            case 0xff51: case 0x61: return TetrisBackend::Key::Left;   // Left, a
            case 0xff53: case 0x64: return TetrisBackend::Key::Right;  // Right, d
            case 0xff54: case 0x73: return TetrisBackend::Key::Down;   // Down, s
            case 0xff52: case 0x77: case 0x78:
                return TetrisBackend::Key::RotateCW;                   // Up, w, x
            case 0x7a: return TetrisBackend::Key::RotateCCW;           // z
            case 0x20: return TetrisBackend::Key::HardDrop;            // space
            case 0x70: return TetrisBackend::Key::Pause;               // p
            case 0x72: return TetrisBackend::Key::Restart;             // r
            case 0x71: case 0xff1b: return TetrisBackend::Key::Quit;   // q, Escape
            // --- WindowWin32 (VK codes; the letter codes are the uppercase
            // VK codes, so they never collide with the xkb lowercase ones
            // above — and 0x20 (space) is shared, HardDrop on both) ---
            case 0x25: case 0x41: return TetrisBackend::Key::Left;     // VK_LEFT, A
            case 0x27: case 0x44: return TetrisBackend::Key::Right;    // VK_RIGHT, D
            case 0x28: case 0x53: return TetrisBackend::Key::Down;     // VK_DOWN, S
            case 0x26: case 0x57: case 0x58:
                return TetrisBackend::Key::RotateCW;                   // VK_UP, W, X
            case 0x5a: return TetrisBackend::Key::RotateCCW;           // Z
            case 0x50: return TetrisBackend::Key::Pause;               // P
            case 0x52: return TetrisBackend::Key::Restart;             // R
            case 0x51: case 0x1b: return TetrisBackend::Key::Quit;     // Q, VK_ESCAPE
            // --- WindowCocoa (kVK_* hardware key codes; the layoutCode ==
            // the rawCode == the kVK_* value — the same "one code space"
            // choice WindowWin32 makes. The values live in 0..53 + 123..126
            // and duplicate none of the labels above: the xkb ones are
            // 0x20, 0x61..0x7a, 0xff1b, 0xff51..0xff54 and the VK ones
            // 0x1b, 0x25..0x28, 0x41..0x5a) ---
            case 0x7b: case 0x00: return TetrisBackend::Key::Left;     // kVK_LeftArrow, A
            case 0x7c: case 0x02: return TetrisBackend::Key::Right;    // kVK_RightArrow, D
            case 0x7d: case 0x01: return TetrisBackend::Key::Down;     // kVK_DownArrow, S
            case 0x7e: case 0x0d: case 0x07:
                return TetrisBackend::Key::RotateCW;                   // kVK_UpArrow, W, X
            case 0x06: return TetrisBackend::Key::RotateCCW;           // Z
            case 0x31: return TetrisBackend::Key::HardDrop;            // space
            case 0x23: return TetrisBackend::Key::Pause;               // P
            case 0x0f: return TetrisBackend::Key::Restart;             // R
            case 0x0c: case 0x35: return TetrisBackend::Key::Quit;     // Q, Esc
            default:   return TetrisBackend::Key::None;
        }
    }

    std::shared_ptr<TetrisFrontend> m_frontend;
};

#ifdef __APPLE__
// macOS (libpurist): THREADED mode. The WindowCocoa display backend was
// created above (createVisualProvider ran on THIS thread: the NSWindow + the
// CAMetalLayer were installed here, before the window is shown, and the
// overlay's handles were adopted through setNativeGraphicsContext). The game
// runs on a dedicated thread — it owns the Renderer and ALL the Metal submits
// (TetrisFrontend::run drives the libpurist Metal overlay); this thread pumps
// the Cocoa event loop (Platform::run) and drives the synchronous-resize
// handshake (the backend's onFrameSync hook -> the frontend's
// repaintSynchronous -> the frame's present FROM THIS THREAD, inside the
// resize CATransaction).
int main() {
    try {
        auto frontend = std::make_shared<TetrisFrontend>();
        auto purist = std::make_shared<p::Platform>();
        auto keyboard = std::make_shared<TetrisKeyboard>(frontend);
        auto handler = std::make_shared<pgs::DisplayContentsHandlerForSkia>(
            frontend, purist->getGraphicsBackend());
        auto provider = pg::createVisualProvider(
            handler, purist->getGraphicsBackend(), purist->getDisplayPlatform(),
            keyboard);
        // The Metal overlay (the contents-handler adapter auto-created it for
        // the Metal backend in its constructor): the game thread's Renderer
        // drives it directly (frontend/renderer.h documents the frame flow).
        auto overlay = handler->getSkiaOverlay();

        // setPlatform BEFORE the game thread starts: the game-end path stops
        // the event loop through the frontend's weak_ptr<Platform> — a smoke
        // test could end (quit key) before this thread's first pump tick.
        frontend->setPlatform(purist);
        std::thread gameThread(&TetrisFrontend::run, frontend, overlay);

        try {
            purist->run({ provider });
        } catch (...) {
            // The event loop failed: stop + join the game thread BEFORE the
            // exception propagates — a running std::thread's destructor would
            // terminate(). Both signals are idempotent, so this is safe even
            // when the game thread already ended on its own.
            frontend->requestStop();
            frontend->uiShutdownRequested();
            gameThread.join();
            throw;
        }

        // The event loop ended. Two paths converge here:
        //  - game end (quit key / smoke test): the game thread stopped the
        //    loop itself (m_platform) and is now waiting for the shutdown
        //    signal below;
        //  - window close: shouldQuit() stopped the loop while the game
        //    thread was mid-loop — requestStop() ends it.
        // The renderer teardown runs ON THE GAME THREAD (inside run(): the
        // overlay's shutdown releases the adopted device/view retains — the
        // WindowCocoa contract: before this thread destroys the display
        // backend below), so there is NO shutdownNow() here.
        frontend->requestStop();
        frontend->uiShutdownRequested();
        gameThread.join();
        return 0;
    } catch (const std::exception& ex) {
        fprintf(stderr, "[tetris] FATAL: %s\n", ex.what());
        return 1;
    }
}
#else
int main() {
    try {
        // The frontend IS the contents handler (chooseMode negotiates the
        // window size — TETRIS_WINDOW_SIZE — and initializes the renderer;
        // drawIntoSurface runs the game per frame). The Platform owns the
        // event loop; the window size is the mode chooseMode() returns.
        auto frontend = std::make_shared<TetrisFrontend>();
        auto purist = std::make_shared<p::Platform>();
        auto keyboard = std::make_shared<TetrisKeyboard>(frontend);
        auto handler = std::make_shared<pgs::DisplayContentsHandlerForSkia>(
            frontend, purist->getGraphicsBackend());
        auto provider = pg::createVisualProvider(
            handler, purist->getGraphicsBackend(), purist->getDisplayPlatform(),
            keyboard);

        frontend->setPlatform(purist);
        purist->run({ provider });

        // The event loop ended (smoke test / quit key / window close): tear
        // the renderer + GPU down NOW, while the libpurist stack (Vulkan
        // device, overlay's GrDirectContext) is still alive.
        frontend->shutdownNow();
        return 0;
    } catch (const std::exception& ex) {
        fprintf(stderr, "[tetris] FATAL: %s\n", ex.what());
        return 1;
    }
}
#endif  // __APPLE__
