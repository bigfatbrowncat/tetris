// ============================================================================
//  macOS renderer — the platform part of gamewindow::Renderer.
//  ---------------------------------------------------------------------------
//  Metal: the renderer owns the command queue and presents to the window
//  directly (threaded mode: the game thread owns the renderer —
//  init/frame/shutdown; the UI thread only pumps events). The Metal device
//  and the presentation CAMetalLayer are created by the UI layer on the
//  MAIN thread (uiCreateWindow, window.mm) — see below for why.
//
//  Presentation target: a CAMetalLayer installed as the window content
//  view's layer, created and attached by the UI layer on the MAIN thread
//  in uiCreateWindow, BEFORE the window is shown. diag/metaltest3 (a
//  per-variable bisection against a known-green control window) proved
//  that a layer created off the main thread or installed from a
//  dispatch_async main-queue block is NEVER composited into the window
//  (every presented frame is skipped, the window stays black), so the
//  game-thread platformInit only picks the layer up from the content view
//  ([view layer]) and reads its device; it never creates or installs it.
//  While a resize is in flight (the new-size present has not landed yet),
//  the layer's PERMANENT kCAGravityResizeAspect (set in uiCreateWindow)
//  scales the last presented frame to the new bounds (aspect fit, centered);
//  the synchronous repaint (windowDidResize -> frame-sync callback)
//  replaces it within a frame.
//
//  Per frame (platformPrepareView): the layer's next drawable is acquired
//  (triple-buffered) and its texture is wrapped as the Skia render surface
//  (kBGRA_8888 == BGRA8888 in memory on little-endian == the layer's
//  MTLPixelFormatBGRA8Unorm). The application draws into it. End of frame:
//  Skia's flushAndSubmit() commits the draw command buffer on the shared
//  queue; the drawable is presented via [cb presentDrawable:] on the NEXT
//  command buffer on the serial queue (platformPresentFrame) — the present
//  runs when that buffer is scheduled, i.e. after the draws, lock-stepped
//  with WindowServer (the same pattern as Skia's tools/window
//  MetalWindowContext). (macOS 26 / Metal 4: the queue class no longer
//  implements addCompletedHandler: / waitUntilCompleted: — only command
//  buffers do; all completion sync goes through them.)
//
//  Synchronous resize (windowDidResize -> frame-sync callback ->
//  TetrisFrontend::repaintSynchronous): the new-size frame is presented by
//  the UI (main) thread, INSIDE the resize CATransaction, with
//  presentsWithTransaction (uiPresentFrame in the .mm) — the drawable then
//  commits with the window's new bounds, in the same refresh. With the
//  default presentsWithTransaction = NO the Metal present lands
//  "asynchronously to normal layer updates" (CAMetalLayer docs): one frame
//  after the bounds change — the one-frame "old content at the new size"
//  flicker on zoom/restore.
//
//  The scene construction and the draw flow are the application's (the base
//  class, ui/renderer.h, only owns the GPU context / render surface
//  lifecycle); this file implements only the platform hooks and the
//  gamewindow::createRenderer() factory for this platform.
// ============================================================================
#pragma once

#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>

#include <condition_variable>
#include <mutex>

#include "ui/renderer.h"

namespace gamewindow::platform::cocoa {

class Renderer : public gamewindow::Renderer {
private:
    bool platformInit(const UiWindow* win) override;
    void platformShutdown() override;
    bool platformResize(uint32_t w, uint32_t h) override;
    void platformPrepareView() override;
    void platformPresentFrame() override;
    void platformSyncPresent() override;
    // Synchronous-resize handoff (see the .mm): the game thread stashes the
    // frame's drawable after the flush (platformPresentFrame) and the UI
    // thread presents it inside the resize transaction (uiPresentFrame);
    // platformSyncPresent waits for that present.
    void uiPresentFrame() override;
    // Metal screenshot: read the current frame's drawable texture back with a
    // blit on the shared command queue (see the .mm for why we avoid Skia's
    // readPixels here).
    void platformRequestScreenShot(const char* path) override;

    // Own references to the Metal objects. The GrMtlBackendContext in
    // platformInit takes its own (and Ganesh takes another); these keep the
    // device/queue alive for the hooks. Released in platformShutdown — which
    // runs AFTER m_gr is released; any in-flight present command buffer
    // keeps the queue (and its drawable) alive until its handler runs, so
    // dropping these refs is safe.
    id<MTLDevice>       m_mtlDevice  = nil;
    id<MTLCommandQueue> m_mtlQueue   = nil;
    CAMetalLayer*       m_metalLayer = nil;
    // The NSWindow we present to (kept to read its backingScaleFactor on
    // resize). Retained here, released in platformShutdown.
    id                  m_nsWindow   = nil;
    // The drawable acquired for the current frame by platformPrepareView;
    // nil once platformPresentFrame hands it to the present handler.
    id<CAMetalDrawable> m_drawable   = nil;
    // A second reference to the current frame's drawable, kept alive for the
    // whole frame so a same-frame screenshot can read its texture back
    // (m_drawable itself is handed to the present handler in
    // platformPresentFrame and set to nil there). Refreshed in
    // platformPrepareView, released there (the previous frame's) and in
    // platformShutdown.
    id<CAMetalDrawable> m_shotDrawable = nil;
    // --- Synchronous-resize handoff (the frame must be presented by the UI
    // thread, inside the resize CATransaction — see uiPresentFrame in the
    // .mm): the in-flight synchronous frame is marked by the base class's
    // m_syncResizeFrame (game thread only: set by doFrame, consumed by
    // platformPresentFrame / platformSyncPresent on the same thread).
    // m_syncDrawable is the frame's drawable, stashed by platformPresentFrame
    // for the UI thread; m_syncReady / m_syncDone are the handshake flags,
    // guarded by m_syncMutex (signaled on m_syncCv).
    id<CAMetalDrawable> m_syncDrawable = nil;
    std::mutex          m_syncMutex;
    std::condition_variable m_syncCv;
    bool                m_syncReady    = false;  // drawable stashed; UI should present
    bool                m_syncDone     = false;  // UI has presented (or nothing to present)
};

}  // namespace gamewindow::platform::cocoa
