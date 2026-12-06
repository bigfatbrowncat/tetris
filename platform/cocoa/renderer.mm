// macOS renderer implementation (the platform hooks for Metal) + the
// tetris::frontend::createRenderer() definition.
//
// Presentation: the base endFrame() flushes the draws — on Metal the flush
// commits Skia's draw command buffer on the shared command queue — and then
// platformPresentFrame commits a second, empty command buffer after it and
// presents the drawable from ITS completion handler (serial queue: it runs
// after the draws). syncPresent (the UI thread's synchronous repaint on
// resize) commits an empty command buffer and waits for it; the present may
// land marginally after the wait, which the layer's TopLeft contents
// placement hides (same behavior as the old bgfx path).
//
// macOS 26 / Metal 4: the command-queue class (AGXG17XFamilyCommandQueue)
// no longer implements addCompletedHandler: / waitUntilCompleted: — only
// command buffers do (verified at runtime on M5 Pro), so all completion
// sync goes through command buffers.
#include "renderer.h"

#include "ui/window.h"

#include <Cocoa/Cocoa.h>

#include <gpu/ganesh/GrBackendSurface.h>
#include <gpu/ganesh/SkSurfaceGanesh.h>
#include <gpu/ganesh/mtl/GrMtlBackendContext.h>
#include <gpu/ganesh/mtl/GrMtlBackendSurface.h>
#include <gpu/ganesh/mtl/GrMtlDirectContext.h>

#include <SkColorSpace.h>
#include <SkImageInfo.h>

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <vector>

namespace tetris::platform::cocoa {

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
    // drawableSize in device pixels, vsync, constraint layout, TopLeft
    // contents gravity, the window's colorspace) are all set in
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
    m_surface.reset();
    m_drawable = [m_metalLayer nextDrawable];
    if (m_drawable == nil) return;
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
            GrBackendRenderTargets::MakeMtl((int)lastW, (int)lastH, info);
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
                    lastW, lastH,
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
    // TEMP DIAGNOSTIC (remove once presentation is confirmed on the user's
    // display): does the drawable actually land on the display? presentedTime
    // is 0 iff the frame was skipped (never composited).
    static int s_presCount = 0;
    static int s_seenOnScreen = 0;
    const NSUInteger did = d.drawableID;
    [d addPresentedHandler:^(id<MTLDrawable> dd) {
        const double t = (double)dd.presentedTime;
        if (s_presCount < 10)
            fprintf(stderr, "[tetris][diag] PRESENTED drawableID=%lu "
                            "presentedTime=%.4f\n",
                    (unsigned long)dd.drawableID, t);
        if (t > 0.0) s_seenOnScreen = 1;
    }];
    [cb addCompletedHandler:^(id<MTLCommandBuffer> buffer) {
        if (s_presCount < 5)
            fprintf(stderr, "[tetris][diag] present-cb completed "
                            "drawableID=%lu status=%d\n",
                    (unsigned long)did, (int)[buffer status]);
        if (s_presCount == 30 && !s_seenOnScreen)
            fprintf(stderr, "[tetris][diag] WARNING: 30 frames presented but "
                            "all skipped (presentedTime=0) — the layer is not "
                            "being composited into the window\n");
        s_presCount++;
    }];
    [cb commit];
    [d release];
}

void Renderer::platformSyncPresent() {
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
    tetris::frontend::writeBmp(path, w, h, w * 4, px.data(),
                               /*yflip=*/false, /*isBgra=*/true);
}

}  // namespace tetris::platform::cocoa

namespace tetris::frontend {
// The platform module's factory: constructs this platform's renderer.
std::unique_ptr<Renderer> createRenderer() {
    return std::make_unique<platform::cocoa::Renderer>();
}
}  // namespace tetris::frontend
