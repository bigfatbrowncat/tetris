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
//  graphics_skia). This file wires the keyboard (the Win32 VK codes are
//  translated to xkb keysyms by the backend's VkKeysymTable.h, then mapped to
//  backend keys through libpurist's KeyboardHandler — the same keysym code
//  space the GTK4 path delivers) and tears everything down after the event
//  loop returns.
//
//  macOS (libpurist): the window + event pump is libpurist's WindowCocoa
//  display backend (an NSWindow with a CAMetalLayer content view); the game
//  runs in THREADED mode: a dedicated game thread (TetrisFrontend::run)
//  owns the renderer and all the Metal submits (the libpurist Metal overlay
//  draws into the per-frame drawables), the main thread pumps the Cocoa
//  event loop and drives the synchronous-resize handshake (the backend's
//  onFrameSync hook -> the frontend's repaintSynchronous). This file wires
//  the keyboard (the kVK_* hardware codes are translated to xkb keysyms by
//  the backend's KVKKeysymTable.h, then mapped to backend keys through
//  libpurist's KeyboardHandler — the same keysym code space the other
//  platforms deliver) and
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
//  Device (RG353M, -DTETRIS_DEVICE + the rg353m_gamepad layout):
//    D-pad left/right : move
//    D-pad down       : soft drop
//    X                : hard drop
//    A                : rotate clockwise
//    B                : rotate counter-clockwise
//    START            : pause
//    SELECT           : restart
//    POWER            : quit (main returns 0; init powers the device off)
//
//  Holding left / right / down / up: the game moves the piece with its own
//  repeater — one step immediately on the press, a pause of one DT, then
//  one step per DT while the key is held (DT runs from 110 ms at level 0
//  down to 51.2/1.05 ≈ 48.76 ms at level 10+, linearly in between; up
//  (rotate CW) repeats at 75% of the movement frequency). The system's key
//  auto-repeat is ignored (its delay and rate vary from system to system).
// ============================================================================

#include "tetris_frontend.h"

#ifdef TETRIS_CONTROLLER_LAYOUT_RG353M_GAMEPAD
#include "controller_rg353m.h"
#endif

#include <purist/Platform.h>
#include <purist/graphics/VisualProvider.h>
#include <purist/input/InputProvider.h>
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

#ifdef TETRIS_DEVICE
// ---- device-only wiring (the /shell build on the RG353M; the desktop
// builds never define TETRIS_DEVICE) ----
#include <signal.h>
#include <sys/ioctl.h>
#include <linux/input.h>
#include <unistd.h>
#include <ucontext.h>
#include <exception>

#include <cpptrace/cpptrace.hpp>

/* GL/EGL/GBM runtime loader + entry-point thunks (initramfs/gl_glue.cpp). */
#include "gl_glue.h"
/* external HDMI resolution cap (initramfs/rg353mp_system_config.h). */
#include "rg353mp_system_config.h"
/* Private evdev header: the power-button check needs the concrete device's
 * fd, which the platform-neutral Keyboard base does not expose. */
#include <purist/input/linux/EvdevKeyboard.h>
/* The GL get-proc installer (private header of the skia graphics lib). */
#include <purist/graphics/skia/SkiaEGLOverlay.h>

/* The on-board power button's concrete EVIOCGID identity (guarded define:
 * do not depend on the input-event-codes header being in the sysroot). */
#ifndef KEY_POWER
#define KEY_POWER  116
#endif

/* It is the only integrated device that emits KEY_POWER; a USB keyboard's
 * power key has bustype BUS_USB and a real vendor/product, so it never
 * matches.  We match the full id -- not just the keycode -- so power-off can
 * only ever be triggered from the real on-board button. */
static bool is_power_dev(pi::Keyboard& kbd) {
    struct input_id id = { 0 };
    /* The base Keyboard is opaque; the evdev device (the only kind on this
     * board) exposes its fd. */
    auto* ev = dynamic_cast<pi::EvdevKeyboard*>(&kbd);

    if (ev == nullptr || ioctl(ev->getFd(), EVIOCGID, &id) < 0)
        return false;
    return id.bustype == 0x0019 && id.vendor == 0x0000 &&
           id.product == 0x0000 && id.version == 0x0000;
}
#endif  // TETRIS_DEVICE

// Keyboard: the display backend forwards the window's key events to the
// KeyboardHandler. Every backend delivers layoutCode = an xkb keysym — the
// UNIFIED key-delivery code space: WindowGTK4 and the BareKMSDRM evdev path
// translate via xkbcommon (xkb_state_key_get_one_sym / GDK keyval), WindowWin32
// via its VK->keysym table (VkKeysymTable.h), WindowCocoa via its kVK->keysym
// table (KVKKeysymTable.h). rawCode is the hardware code (the evdev code / the
// Win32 scan code / the kVK code). All backends deduplicate the system's key
// auto-repeat (repeat == true on the re-fires of a held key) and flush the held
// keys when the window loses focus. Map the keysyms to backend keys and push
// them into the frontend (the literal values are the xkb keysym codes — no
// GTK/D3D/Cocoa includes needed here).
class TetrisKeyboard : public pi::KeyboardHandler {
public:
    explicit TetrisKeyboard(std::shared_ptr<TetrisFrontend> frontend)
        : m_frontend(std::move(frontend)) {}

#ifdef TETRIS_DEVICE
    // The event loop's owner (weak: the keyboard must not extend the
    // Platform's lifetime).  onKeyPress uses it to request a clean stop()
    // on the on-board power button; set from main() before the loop runs.
    void setPlatform(std::weak_ptr<p::Platform> platform) {
        m_platform = std::move(platform);
    }
#endif

    void onKeyPress(pi::Keyboard& kbd, pi::LayoutCode layoutCode,
                    pi::RawCode rawCode,
                    pi::Modifiers, pi::Leds, bool repeat) override {
        if (repeat) return;  // auto-repeat: the game's own repeater paces held keys
#ifdef TETRIS_DEVICE
        // On-board power button: stop the event loop so main() returns and
        // init powers the device off (exit 0).  Only the integrated power
        // device matches (is_power_dev); a USB keyboard's power key never
        // does.  Consumed here: it must never reach the game's key map.
        if (rawCode == KEY_POWER && is_power_dev(kbd)) {
            if (auto plat = m_platform.lock())
                plat->stop();
            return;
        }
#endif
        if (const auto k = mapKey(layoutCode, rawCode);
            k != TetrisBackend::Key::None)
            m_frontend->pushKey(k, true);
    }

    void onKeyRelease(pi::Keyboard&, pi::LayoutCode layoutCode, pi::RawCode rawCode,
                      pi::Modifiers, pi::Leds) override {
        if (const auto k = mapKey(layoutCode, rawCode);
            k != TetrisBackend::Key::None)
            m_frontend->pushKey(k, false);
    }

private:
    static TetrisBackend::Key mapKey(pi::LayoutCode layoutCode,
                                     pi::RawCode rawCode) {
#ifdef TETRIS_CONTROLLER_LAYOUT_RG353M_GAMEPAD
        // rg353m_gamepad: gamepad buttons have no xkb keysym (layoutCode 0),
        // so map by the raw evdev code (frontend/controller_rg353m.h).
        (void)layoutCode;
        return rg353mGamepadKey(rawCode);
#else
        // One switch over the unified xkb-keysym code space every backend
        // delivers (see the comment above the class).
        (void)rawCode;
        switch (layoutCode) {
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
            default:   return TetrisBackend::Key::None;
        }
#endif
    }

    std::shared_ptr<TetrisFrontend> m_frontend;
#ifdef TETRIS_DEVICE
    std::weak_ptr<p::Platform> m_platform;
#endif
};

#ifdef TETRIS_DEVICE
// Hard-fault handler (SIGSEGV/SIGBUS/SIGABRT/SIGFPE/SIGILL).  A C++ exception
// is caught by the set_terminate handler in device_init(); a hard fault is
// not.  This writes the signal number, si_code, fault address and PC, plus a
// best-effort resolved cpptrace backtrace, to stderr (init folds stderr into
// init.N.log), then exits 128+sig so init's reap() decodes the signal even
// though we leave via the normal exit path.  Runs in a signal context: only
// write() (async-signal-safe) and a best-effort cpptrace dump are used.
static void tetris_fatal(int sig, siginfo_t* si, void* uctx) {
    ucontext_t* uc = (ucontext_t*)uctx;
    unsigned long pc = 0;

#ifdef __aarch64__
    if (uc)
        pc = uc->uc_mcontext.pc;
#endif

    signal(sig, SIG_DFL);  /* re-fault during the dump => default death */

    {
        char hdr[160];
        int hn = snprintf(hdr, sizeof(hdr),
            "\n*** TETRIS FATAL: signal %d si_code=%d si_addr=%p "
            "pc=%p ***\n",
            sig, si ? si->si_code : -1,
            si ? si->si_addr : (void*)0, (void*)pc);

        if (hn > 0)
            (void)!write(STDERR_FILENO, hdr, (size_t)hn);
    }
    try {
        std::string trace = cpptrace::stacktrace::current(1).to_string();
        size_t off = 0;

        while (off < trace.size()) {
            ssize_t w = write(STDERR_FILENO, trace.data() + off,
                              trace.size() - off);

            if (w <= 0)
                break;
            off += (size_t)w;
        }
    } catch (...) {
    }
    _exit(128 + (sig > 0 ? sig : 0));
}

// Device init: unbuffered stdio (init folds the streams into init.N.log),
// the crash handlers, and the GL loader.  Mirrors the device shell's
// startup: gl_load() must succeed BEFORE the platform runs (the first draw
// assembles the GL interface from the get-proc callback); on failure sleep
// forever -- init restarts the shell on any exit, and a restart loop would
// only spam the log, while a sleeping process keeps the state observable.
static void device_init() {
    setvbuf(stdout, nullptr, _IONBF, 0);
    setvbuf(stderr, nullptr, _IONBF, 0);
    printf("[tetris] device: starting (rg353m_gamepad)\n");
    fflush(stdout);

    static const int fsigs[] = { SIGSEGV, SIGBUS, SIGABRT, SIGFPE, SIGILL };
    struct sigaction sa = {};
    sa.sa_sigaction = tetris_fatal;
    sa.sa_flags = SA_SIGINFO;
    sigemptyset(&sa.sa_mask);
    for (unsigned i = 0; i < sizeof(fsigs) / sizeof(fsigs[0]); i++)
        sigaction(fsigs[i], &sa, nullptr);

    // A C++ exception escaping to terminate() (an uncaught throw from
    // Skia/libc++, a throwing destructor, std::bad_alloc) is unrecoverable.
    // Write a resolved cpptrace stack to stderr, then exit with a distinct
    // code.  Never throws.
    std::set_terminate([]() {
        try {
            std::string trace = cpptrace::stacktrace::current(1).to_string();
            ssize_t off = 0;
            ssize_t len = (ssize_t)trace.size();
            while (off < len) {
                ssize_t w = write(2, trace.data() + off,
                                  (size_t)(len - off));

                if (w <= 0)
                    break;
                off += w;
            }
        } catch (...) {
        }
        _exit(134);
    });

    // Load the self-contained GL library and install purist's get-proc
    // callback BEFORE the platform runs (the first draw assembles the GL
    // interface from it).
    if (gl_load() < 0) {
        fprintf(stderr, "FATAL: gl: failed to load libGLESv2.so; sleeping\n");
        for (;;)
            sleep(1000);
    }
    pgs::SkiaEGLOverlay::setGLProc(gl_get_proc, gl_dl_handle());
}

// Device frontend: applies the RG353M external-HDMI resolution cap in
// chooseMode() -- among the modes that fit under the cap, the largest by
// area.  The internal panel (640x480) is always below the cap, so this only
// ever binds on the external display (it keeps the RK3566 VOP2 out of the
// 4096-wide "half"/big-window mode that would take the panel pipe down with
// it).  Then it DELEGATES to the base chooseMode(): that is where the EGL
// overlay's deferred renderer init runs and where the single candidate mode
// is returned (the base's TETRIS_WINDOW_SIZE hook is inert on the device --
// the env var is never set).
class DeviceFrontend : public TetrisFrontend {
public:
    std::shared_ptr<pg::Mode> chooseMode(
        std::shared_ptr<pgs::SkiaOverlay> skiaOverlay,
        const std::list<std::shared_ptr<pg::Mode>>& modes,
        bool supportsCustom) override {
        std::shared_ptr<pg::Mode> best;
        long best_area = -1;
        for (auto& mode : modes) {
            long w = mode->getWidth();
            long h = mode->getHeight();
            if (w > RG353M_HDMI_MAX_WIDTH || h > RG353M_HDMI_MAX_HEIGHT)
                continue;
            long area = w * h;
            if (area > best_area) {
                best_area = area;
                best = mode;
            }
        }
        // No mode fits under the cap (should not happen); fall back to the
        // lowest-resolution mode so we never enter the big-window mode.
        if (!best) {
            for (auto& mode : modes)
                if (!best
                    || (long)mode->getWidth() * (long)mode->getHeight()
                           < (long)best->getWidth() * (long)best->getHeight())
                    best = mode;
        }
        if (best)
            fprintf(stderr, "[tetris] device mode: %ux%u (cap %dx%d)\n",
                    best->getWidth(), best->getHeight(),
                    (int)RG353M_HDMI_MAX_WIDTH, (int)RG353M_HDMI_MAX_HEIGHT);
        std::list<std::shared_ptr<pg::Mode>> single;
        if (best)
            single.assign(1, best);
        return TetrisFrontend::chooseMode(skiaOverlay, single, supportsCustom);
    }
};
#endif  // TETRIS_DEVICE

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
#ifdef TETRIS_DEVICE
        // Crash handlers + GL loader (must run before the platform: the
        // first draw assembles the GL interface from the get-proc callback).
        device_init();
#endif
        // The frontend IS the contents handler (chooseMode negotiates the
        // window size — TETRIS_WINDOW_SIZE — and initializes the renderer;
        // drawIntoSurface runs the game per frame). The Platform owns the
        // event loop; the window size is the mode chooseMode() returns.
        // Device builds use DeviceFrontend: it caps the negotiated mode at
        // the external-HDMI limit, then delegates to the base.
#ifdef TETRIS_DEVICE
        auto frontend = std::make_shared<DeviceFrontend>();
#else
        auto frontend = std::make_shared<TetrisFrontend>();
#endif
        auto purist = std::make_shared<p::Platform>();
        auto keyboard = std::make_shared<TetrisKeyboard>(frontend);
#ifdef TETRIS_DEVICE
        // The keyboard stops the event loop on the on-board power button.
        keyboard->setPlatform(purist);
#endif
        auto handler = std::make_shared<pgs::DisplayContentsHandlerForSkia>(
            frontend, purist->getGraphicsBackend());
        auto provider = pg::createVisualProvider(
            handler, purist->getGraphicsBackend(), purist->getDisplayPlatform(),
            keyboard);

        frontend->setPlatform(purist);
        // BareKMSDRM: the KMS card backend has no window system to hook into
        // (it ignores the keyboard handler passed to createVisualProvider),
        // so the keyboard comes from libpurist's evdev input provider — a
        // second device provider watching /dev/input/event* (xkbcommon turns
        // the scancodes into keysyms, exactly the code space the GTK4 backend
        // delivers). On WindowGTK4 GDK already feeds the handler: a second
        // provider would double every key, so only KMS gets one (the
        // blinking_screen example's wiring).
        if (purist->getDisplayPlatform() == pg::DisplayPlatform::BareKMSDRM)
            purist->run({ pi::createInputProvider(keyboard), provider });
        else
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
