// macOS renderer implementation (the platform hooks for Metal) + the
// gamewindow::createRenderer() definition.
//
// Presentation: the application flushes the draws (gr()->flushAndSubmit()) —
// on Metal the flush commits Skia's draw command buffer on the shared command
// queue — and platformPresentFrame then commits a second, empty command
// buffer after it and presents the drawable from ITS completion handler
// (serial queue: it runs after the draws). syncPresent (the UI thread's
// synchronous repaint on resize) commits an empty command buffer and waits
// for it; the present may land marginally after the wait — the layer's
// PERMANENT ResizeAspect contents gravity makes a late present a centered,
// letterboxed fit of the previous frame (the window background fills the
// bars), never a corner-pinned one.
//
// macOS 26 / Metal 4: the command-queue class (AGXG17XFamilyCommandQueue)
// no longer implements addCompletedHandler: / waitUntilCompleted: — only
// command buffers do (verified at runtime on M5 Pro), so all completion
// sync goes through command buffers.
#include "renderer.h"

#include "ui/window.h"
#include "fs_transition.h"  // g_fsPhase: full-screen transition in flight?

#include <Cocoa/Cocoa.h>

#include <gpu/ganesh/GrBackendSurface.h>
#include <gpu/ganesh/SkSurfaceGanesh.h>
#include <gpu/ganesh/mtl/GrMtlBackendContext.h>
#include <gpu/ganesh/mtl/GrMtlBackendSurface.h>
#include <gpu/ganesh/mtl/GrMtlDirectContext.h>

#include <SkColorSpace.h>
#include <SkImageInfo.h>

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <vector>

namespace gamewindow::platform::cocoa {

bool Renderer::platformInit(const UiWindow* win) {
    // Direct-presentation path: the UI layer's window (win->nwh) is the
    // presentation target; the offscreen fields are unused on macOS.
    NSWindow* window = reinterpret_cast<NSWindow*>(win->nwh);
    if (window == nullptr) {
        fprintf(stderr, "[tetris] missing native window handle\n");
        return false;
    }

    // --- The CAMetalLayer: created and installed as the content view's
    // layer by the UI layer on the MAIN thread, BEFORE the window is shown
    // (uiCreateWindow). diag/metaltest3 (a per-variable bisection against a
    // known-green control window) proved that a layer which is (a) created
    // off the main thread or (b) installed from a dispatch_async main-queue
    // block is NEVER composited into the window — every presented frame is
    // skipped (presentedTime 0, the window stays black) even though the
    // drawables fill up fine — while the control's pattern (layer created
    // and attached by direct calls on the main thread) presents. This
    // function runs on the game thread, so it only picks the layer up and
    // reads its device; it never creates or installs it.
    NSView* view = [window contentView];
    if (view == nil) {
        fprintf(stderr, "[tetris] missing window content view\n");
        return false;
    }
    CAMetalLayer* layer = (CAMetalLayer*)[view layer];
    if (layer == nil || ![layer isKindOfClass:[CAMetalLayer class]]) {
        fprintf(stderr, "[tetris] content view has no CAMetalLayer "
                        "(Metal device missing at window creation?)\n");
        return false;
    }
    id<MTLDevice> device = [layer device];
    if (device == nil) {
        fprintf(stderr, "[tetris] CAMetalLayer has no Metal device\n");
        return false;
    }

    // --- Command queue. The GrMtlBackendContext below takes its own
    // references (released when it is destroyed at the end of this function)
    // and Ganesh takes its own (released with m_gr); m_mtlDevice/m_mtlQueue
    // keep one more for the hooks.
    id<MTLCommandQueue> queue = [device newCommandQueue];
    if (queue == nil) {
        fprintf(stderr, "[tetris] MTLCommandQueue creation failed\n");
        return false;
    }
    m_mtlDevice = device;
    m_mtlQueue = queue;
    m_metalLayer = layer;
    m_nsWindow = [window retain];

    // The layer's properties (device, pixel format, contentsScale,
    // drawableSize in device pixels, vsync, constraint layout, the PERMANENT
    // ResizeAspect contents gravity, the window's colorspace) are all set in
    // uiCreateWindow, where the layer is created and attached.
    // framebufferOnly stays NO (the default there): the screenshot readback
    // blits the drawable texture into a buffer, and Metal forbids blit
    // sources that are framebuffer-only.

    GrMtlBackendContext bc;
    bc.fDevice.retain((__bridge GrMTLHandle)m_mtlDevice);
    bc.fQueue.retain((__bridge GrMTLHandle)m_mtlQueue);
    m_gr = GrDirectContexts::MakeMetal(bc);
    if (!m_gr) {
        fprintf(stderr, "[tetris] GrDirectContexts::MakeMetal failed\n");
        this->platformShutdown();
        return false;
    }
    return true;
}

void Renderer::platformShutdown() {
    // m_surface and m_gr are already released by the base (the
    // GrDirectContext's destructor finishes the work Skia submitted). Any
    // in-flight present command buffer still keeps the queue and its
    // drawable alive until its handler runs, so these refs can be dropped.
    m_drawable = nil;
    m_shotDrawable = nil;
    // A synchronous resize that raced the shutdown may have left a drawable
    // stashed for the (now gone) UI present — drop it.
    m_syncDrawable = nil;
    m_metalLayer = nil;
    m_nsWindow = nil;
    m_mtlQueue = nil;
    m_mtlDevice = nil;
}

bool Renderer::platformResize(uint32_t w, uint32_t h) {
    // The layer's drawable size (pixels); the Skia surface is recreated at
    // the new size in platformPrepareView (it is per-frame anyway). Keep
    // contentsScale in sync with the window (the reference's resize does
    // both): the drawable size is bounds * contentsScale.
    if (m_nsWindow)
        m_metalLayer.contentsScale = [m_nsWindow backingScaleFactor];
    m_metalLayer.drawableSize = CGSizeMake((CGFloat)w, (CGFloat)h);
    return true;
}

void Renderer::platformPrepareView() {
    // The Metal surface is per-frame: acquire the next drawable
    // (triple-buffered) and wrap its texture as the render surface. When no
    // drawable is available the frame is skipped — m_surface stays null and
    // the base render() returns false, the last presented frame stays on
    // screen.
    if (!m_syncResizeFrame && g_fsPhase.load() != 0) {
        // A full-screen transition is in flight: freeze the FREE-RUNNING
        // presentation — no nextDrawable (the pool would starve) and no draw
        // into the previous frame's texture (it is still in flight). The
        // main loop's pump-driven synchronous repaints (m_syncResizeFrame —
        // uiPumpEvents tracks the animating size into s_pxW/s_pxH) render
        // through the animation instead, in BOTH directions (window.mm's
        // block comment (d)). The layer's permanent kCAGravityResizeAspect
        // only letterboxes a frame the pump could not render (e.g. a starved
        // drawable during the space switch).
        m_surface.reset();
        return;
    }
    m_surface.reset();
    m_drawable = [m_metalLayer nextDrawable];
    if (m_drawable == nil) return;
    // Diagnostic ([tetris][fs]): log when the swap-chain (drawable) size
    // changes, to correlate the Metal resize with the window/transition
    // events in window.mm's log.
    {
        static CGSize s_lastDrawSize = CGSizeZero;
        const CGSize ds = CGSizeMake(m_drawable.texture.width,
                                     m_drawable.texture.height);
        if (ds.width != s_lastDrawSize.width || ds.height != s_lastDrawSize.height) {
            s_lastDrawSize = ds;
            fprintf(stderr, "[tetris][fs] drawable size %lux%lu t=%.4f\n",
                    (unsigned long)ds.width, (unsigned long)ds.height,
                    CACurrentMediaTime());
        }
    }
    // Keep this frame's drawable alive for a same-frame screenshot readback:
    // platformPresentFrame hands m_drawable to the present handler (and nils
    // it), but the screenshot runs after the present, so it needs its own
    // reference to the texture. Refresh (release the previous frame's, keep
    // the new one).
    [m_shotDrawable release];
    m_shotDrawable = [m_drawable retain];
    GrMtlTextureInfo info;
    info.fTexture.retain((__bridge GrMTLHandle)m_drawable.texture);
    const GrBackendRenderTarget rt =
            GrBackendRenderTargets::MakeMtl((int)m_lastW, (int)m_lastH, info);
    // kBGRA_8888, not kN32: both are BGRA8888 in memory, but in this Skia
    // they are distinct color types and the Metal caps table for
    // MTLPixelFormatBGRA8Unorm only lists kBGRA_8888 (and kBGR_888x) as
    // compatible — kN32 (kRGBA_8888) fails the wrap's format validation
    // (the same choice as Skia's tools/window/MetalWindowContext).
    m_surface = SkSurfaces::WrapBackendRenderTarget(
            m_gr.get(), rt, kTopLeft_GrSurfaceOrigin,
            kBGRA_8888_SkColorType, SkColorSpace::MakeSRGB(), nullptr);
    if (!m_surface) {
        // Once is enough: in a persistent failure (e.g. an abandoned GPU
        // context) this repeats every frame.
        static bool s_wrapFailedLogged = false;
        if (!s_wrapFailedLogged) {
            s_wrapFailedLogged = true;
            fprintf(stderr, "[tetris] WrapBackendRenderTarget null "
                    "(lastW=%u lastH=%u, texture size=%lux%lu, abandoned=%d)\n",
                    m_lastW, m_lastH,
                    (unsigned long)m_drawable.texture.width,
                    (unsigned long)m_drawable.texture.height,
                    m_gr ? (int)m_gr->abandoned() : -1);
        }
        return;
    }
}

void Renderer::platformPresentFrame() {
    // The base endFrame() has just flushed — on Metal the flush commits the
    // draw command buffer on m_mtlQueue. The present goes on the NEXT
    // command buffer on the serial queue, via presentDrawable:: it runs
    // when that buffer is SCHEDULED (after the draws have executed) with
    // the submitting thread lock-stepped with WindowServer — the same
    // pattern as Skia's tools/window MetalWindowContext (known-good on this
    // OS/GPU). Presenting later from a completion handler instead (on a
    // Metal-internal thread, after the buffer already finished) gets the
    // frame SKIPPED by the display: the drawable is drawn into, the present
    // "succeeds", yet presentedTime stays 0 and the window stays dark.
    if (m_syncResizeFrame) {
        // Synchronous resize: the UI thread is blocked in
        // repaintSynchronous, still inside the resize CATransaction — and
        // this frame must be presented THERE (uiPresentFrame, with
        // presentsWithTransaction), so the new-size drawable commits with
        // the window's new bounds in the same transaction (same refresh).
        // A game-thread present would instead land on its own refresh —
        // one frame AFTER the bounds change: the one-frame "old content at
        // the new size" flicker on zoom/restore. Hand the drawable over and
        // signal the UI thread; platformSyncPresent waits for its present.
        if (m_drawable == nil) {
            // No drawable (swap-queue backlog / a failed surface wrap):
            // nothing to present — complete the handshake so neither thread
            // blocks.
            std::lock_guard<std::mutex> lk(m_syncMutex);
            m_syncDone = true;
        } else {
            id<CAMetalDrawable> d = [m_drawable retain];
            m_syncDrawable = d;   // hand the reference over (MRC retains d)
            m_drawable = nil;     // drop the original
            std::lock_guard<std::mutex> lk(m_syncMutex);
            m_syncReady = true;
        }
        m_syncCv.notify_all();
        return;
    }
    if (m_drawable == nil) return;
    // MRC: the command buffer holds its own reference to the drawable while
    // pending — Skia's reference releases its ref right after commit — so
    // handing the drawable off and releasing ours here is safe.
    id<CAMetalDrawable> d = [m_drawable retain];
    m_drawable = nil;
    id<MTLCommandBuffer> cb = [m_mtlQueue commandBuffer];
    if (cb == nil) {
        [d release];
        return;
    }
    [cb presentDrawable:d];
    [cb commit];
    [d release];
}

void Renderer::uiPresentFrame() {
    // UI (main) thread, called from repaintSynchronous INSIDE the resize
    // CATransaction (windowDidResize:) — and from the main loop's pump: after
    // a full-screen transition (fsFinishTransition no longer repaints itself
    // — see window.mm: the main thread must not block while a transition is
    // closing) AND through the whole ENTER/EXIT animations (uiPumpEvents
    // tracks the animating size into s_pxW/s_pxH, so every pump repaints the
    // window's current size — window.mm's block comment (d)). Wait for the
    // game thread to have flushed this frame (and stashed its drawable), then
    // present the drawable FROM HERE.
    // Every wait here is bounded (2 s) and the timeout releases the game
    // thread (m_syncDone) — a stall drops a frame, it never wedges a thread. For a NORMAL resize the present is tied to
    // THIS transaction (presentsWithTransaction, see the flag set below):
    // it goes to the screen with the same commit that carries the window's
    // new bounds — the new-size content and the frame change land in the
    // same refresh (CAMetalLayer: "When true, changes to the MTL content
    // are sent to the screen via the standard CATransaction mechanisms";
    // with the default NO they appear "asynchronously to normal layer
    // updates" — the flicker we are fixing). The transition-end present is
    // NOT tied (the space switch would hold the transaction).
    //
    // Deliberately NO waitUntilScheduled around the present (the generic
    // recipe for this has one): with a transaction-tied present the buffer
    // is only "scheduled" when THIS transaction commits, and that happens
    // only after the resize handler returns — waiting for it in here would
    // deadlock. The commit is enough: on the serial queue the present runs
    // after the draw command buffer, and the transaction commit is the sync
    // point.
    //
    // The presentsWithTransaction window is microseconds (set, commit,
    // unset) on the MAIN thread — the thread that created and installed
    // this layer; the present itself stays a plain [cb presentDrawable:] +
    // commit on the serial queue, exactly like the normal path.
    id<CAMetalDrawable> d = nil;
    {
        std::unique_lock<std::mutex> lk(m_syncMutex);
        // Far beyond a synchronous frame; a timeout means the game thread
        // stalled (a resize racing the quit, or a nextDrawable that is
        // waiting out the space switch) — bail without presenting.
        if (!m_syncCv.wait_for(lk, std::chrono::seconds(2),
                               [this] { return m_syncReady || m_syncDone; })) {
            static bool s_timeoutLogged = false;
            if (!s_timeoutLogged) {
                s_timeoutLogged = true;
                fprintf(stderr, "[tetris] uiPresentFrame: game loop did not "
                                "flush the resize frame within 2 s (timeout)\n");
            }
            // Fail-safe: the game thread's platformSyncPresent waits for
            // m_syncDone, and we will never present this frame — without
            // this signal it would wait FOREVER here, and the next
            // repaintSynchronous would then wedge the UI thread in its
            // bookkeeping wait (the stuck two-space state). Setting it drops
            // this frame (the layer keeps its last presented one) and lets
            // the game thread proceed.
            m_syncDone = true;
            m_syncCv.notify_all();
            return;
        }
        if (m_syncReady) {
            // Take the stashed drawable. The game thread cannot drop
            // m_syncDrawable before m_syncDone (it waits for it), so the
            // retain is safe.
            m_syncReady = false;
            d = [m_syncDrawable retain];
        }
    }
    if (d == nil) return;  // no drawable this frame; the handshake is done
    fprintf(stderr, "[tetris][fs] uiPresentFrame %lux%lu t=%.4f\n",
            (unsigned long)d.texture.width, (unsigned long)d.texture.height,
            CACurrentMediaTime());
    // Tie this present to the caller's CATransaction for a NORMAL resize
    // (g_fsPhase == 0): that is the "new-size content and new bounds in the
    // same refresh" flicker fix. The windowDidResize path (normal resize) and
    // the main loop's pump after a transition (fsFinishTransition no longer
    // repaints itself) both run with g_fsPhase == 0, so their present is tied
    // to the pump's / resize's implicit transaction. Even if the space switch
    // is still holding that transaction, the main thread does NOT block:
    // commit() returns immediately and the drawable simply waits in the queue
    // for the transaction's commit, so the frame lands with the switch — no
    // stall (fix-macos-fullscreen-exit-hang.md, cause 3). The pump-driven
    // presents of the ENTER/EXIT animations run with g_fsPhase != 0 and are
    // left UNTIED (the check below): the transaction would be held by the
    // space switch for ~500 ms, and the animation needs every frame to land
    // on its own refresh instead (window.mm's block comment (d)).
    m_metalLayer.presentsWithTransaction = (g_fsPhase.load() == 0);
    id<MTLCommandBuffer> cb = [m_mtlQueue commandBuffer];
    if (cb != nil) {
        [cb presentDrawable:d];
        [cb commit];
    }
    // Restore the AMBIENT value: NO. window.mm owns the flag for the whole
    // transition (fsBeginTransition); this only undoes the one-present tie
    // above.
    m_metalLayer.presentsWithTransaction = NO;
    {
        std::lock_guard<std::mutex> lk(m_syncMutex);
        m_syncDone = true;
    }
    m_syncCv.notify_all();
    [d release];
}

void Renderer::platformSyncPresent() {
    if (m_syncResizeFrame) {
        // The UI thread presents this frame inside the resize transaction
        // (uiPresentFrame): wait for its present to be committed, then drop
        // the stashed drawable (the present command buffer holds its own
        // reference while it is pending).
        {
            std::unique_lock<std::mutex> lk(m_syncMutex);
            // BOUNDED: a block here forever would wedge this (game) thread,
            // and the next repaintSynchronous would then wedge the UI thread
            // behind it — the stuck two-space state. The UI side signals
            // m_syncDone even when it gives up (its own 2 s timeout), so a
            // timeout here means the UI thread is gone for good (a quit);
            // drop the frame and reset the handshake (the layer keeps its
            // last presented frame).
            if (!m_syncCv.wait_for(lk, std::chrono::seconds(3),
                                   [this] { return m_syncDone; })) {
                static bool s_timeoutLogged = false;
                if (!s_timeoutLogged) {
                    s_timeoutLogged = true;
                    fprintf(stderr, "[tetris] platformSyncPresent: UI present "
                                    "did not arrive within 3 s (timeout)\n");
                }
                m_syncReady = false;
            }
            m_syncDone = false;
            m_syncDrawable = nil;  // MRC: releases the stashed reference
                                   // (under the lock: the UI's grab of it in
                                   // uiPresentFrame is under this same lock)
        }
        return;
    }
    // The UI thread is blocked here (windowDidResize's synchronous
    // repaint): wait for all previously submitted command buffers (the
    // draws AND the present) to complete — commit an empty command buffer
    // and wait for IT: on the serial queue it finishes after everything
    // committed before it (the Metal 4 queue class has no
    // waitUntilCompleted: of its own). Since the present rides on its
    // command buffer (presentDrawable:), it is guaranteed serviced by the
    // time this wait returns.
    if (m_mtlQueue == nil) return;
    id<MTLCommandBuffer> cb = [m_mtlQueue commandBuffer];
    if (cb == nil) return;
    [cb commit];
    [cb waitUntilCompleted];
}

void Renderer::platformRequestScreenShot(const char* path) {
    // Read the current frame's drawable texture back with a blit on the
    // shared command queue — deliberately OUTSIDE Skia's readPixels.
    //
    // Skia's SkSurface::readPixels on the drawable render target flushes
    // that proxy through the drawing manager (SurfaceContext::readPixels ->
    // flushSurface). Any failure in that flush is treated as FATAL: GrDrawing
    // Manager abandons the whole GrDirectContext, after which every later
    // frame fails to wrap its surface (black screen). On this GPU/OS the
    // readback flush fails, so the Skia path could never work. A standalone
    // blit on our own command buffer cannot do that: a failure here only
    // fails this one screenshot — the context keeps rendering.
    //
    // The blit is committed after Skia's draw command buffer (endFrame's
    // flushAndSubmit) and the present command buffer on the serial queue, so
    // it reads the completed, presented frame. waitUntilCompleted (a command
    // buffer method, available on Metal 4 / macOS 26) makes it synchronous.
    if (m_shotDrawable == nil) {
        fprintf(stderr, "[tetris] screenshot: no drawable\n");
        return;
    }
    id<MTLTexture> tex = m_shotDrawable.texture;
    if (tex == nil) {
        fprintf(stderr, "[tetris] screenshot: drawable has no texture\n");
        return;
    }
    uint32_t w = (uint32_t)tex.width;
    uint32_t h = (uint32_t)tex.height;
    size_t rowBytes = (size_t)w * 4;   // MTLPixelFormatBGRA8Unorm: 4 bytes/px
    size_t bytes = rowBytes * h;
    id<MTLBuffer> buf =
        [m_mtlDevice newBufferWithLength:bytes options:MTLResourceStorageModeShared];
    if (buf == nil) {
        fprintf(stderr, "[tetris] screenshot: readback buffer alloc failed\n");
        return;
    }
    id<MTLCommandBuffer> cb = [m_mtlQueue commandBuffer];
    if (cb == nil) {
        [buf release];
        fprintf(stderr, "[tetris] screenshot: command buffer creation failed\n");
        return;
    }
    id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
    [blit copyFromTexture:tex
              sourceSlice:0
              sourceLevel:0
             sourceOrigin:MTLOriginMake(0, 0, 0)
               sourceSize:MTLSizeMake(w, h, 1)
                 toBuffer:buf
        destinationOffset:0
   destinationBytesPerRow:rowBytes
   destinationBytesPerImage:bytes];
    [blit synchronizeResource:buf];   // macOS: sync GPU data back to the CPU
    [blit endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    if ([cb status] == MTLCommandBufferStatusError) {
        fprintf(stderr, "[tetris] screenshot: readback failed: %s\n",
                [[cb error] description].UTF8String);
        [buf release];
        return;
    }
    std::vector<uint8_t> px(bytes);
    memcpy(px.data(), buf.contents, bytes);
    [buf release];
    // The drawable texture is B,G,R,A bytes and the scene is opaque (alpha
    // 255 everywhere), so write the 24-bit BGR BMP straight from it.
    gamewindow::writeBmp(path, w, h, w * 4, px.data(),
                         /*yflip=*/false, /*isBgra=*/true);
}

}  // namespace gamewindow::platform::cocoa

namespace gamewindow {
// The platform module's factory: constructs this platform's renderer.
std::unique_ptr<Renderer> createRenderer() {
    return std::make_unique<platform::cocoa::Renderer>();
}
}  // namespace gamewindow
