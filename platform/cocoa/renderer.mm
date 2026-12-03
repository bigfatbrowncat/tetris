// macOS renderer implementation (the platform hooks for Metal) + the
// tetris::frontend::createRenderer() definition.
//
// Presentation: the base endFrame() flushes the draws — on Metal the flush
// commits Skia's draw command buffer on the shared command queue — and then
// platformPresentFrame schedules the drawable's present from a queue
// completion handler, which runs after every command buffer submitted
// before it: the draws. syncPresent (the UI thread's synchronous repaint
// on resize) waits the queue until completed; the present may land
// marginally after the wait, which the layer's TopLeft contents placement
// hides (same behavior as the old bgfx path).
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
#include <memory>

namespace tetris::platform::cocoa {

bool Renderer::platformInit(const UiWindow* win) {
    // Direct-presentation path: the UI layer's window (win->nwh) is the
    // presentation target; the offscreen fields are unused on macOS.
    NSWindow* window = reinterpret_cast<NSWindow*>(win->nwh);
    if (window == nullptr) {
        fprintf(stderr, "[tetris] missing native window handle\n");
        return false;
    }

    // --- Metal device + queue. The GrMtlBackendContext below takes its own
    // references (released when it is destroyed at the end of this function)
    // and Ganesh takes its own (released with m_gr); m_mtlDevice/m_mtlQueue
    // keep one more for the hooks.
    id<MTLDevice> device = MTLCreateSystemDefaultDevice();
    if (device == nil) {
        fprintf(stderr, "[tetris] MTLCreateSystemDefaultDevice failed\n");
        return false;
    }
    id<MTLCommandQueue> queue = [device newCommandQueue];
    if (queue == nil) {
        fprintf(stderr, "[tetris] MTLCommandQueue creation failed\n");
        return false;
    }
    m_mtlDevice = device;
    m_mtlQueue = queue;

    // --- The CAMetalLayer, installed as the content view's layer. The UI
    // layer's TetrisView is not layer-backed; opting it in here makes its
    // layerContentsPlacement = TopLeft (uiCreateWindow) take effect. kN32
    // is BGRA8888 in memory on little-endian, hence
    // MTLPixelFormatBGRA8Unorm.
    NSView* view = [window contentView];
    if (view == nil) {
        fprintf(stderr, "[tetris] missing window content view\n");
        this->platformShutdown();
        return false;
    }
    uint32_t w = 0, h = 0;
    uiWindowSize(&w, &h);
    if (w == 0 || h == 0) {
        w = 640;
        h = 640;
    }
    CAMetalLayer* layer = [CAMetalLayer layer];
    [layer setDevice:device];
    [layer setPixelFormat:MTLPixelFormatBGRA8Unorm];
    [layer setFramebufferOnly:YES];
    [layer setDrawableSize:CGSizeMake((CGFloat)w, (CGFloat)h)];
    [view setWantsLayer:YES];
    [view setLayer:layer];
    m_metalLayer = layer;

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
    // GrDirectContext's destructor forces the outstanding Metal work —
    // including the pending present handlers — to finish, so the queue can
    // be dropped here).
    m_drawable = nil;
    m_metalLayer = nil;
    m_mtlQueue = nil;
    m_mtlDevice = nil;
}

bool Renderer::platformResize(uint32_t w, uint32_t h) {
    // The layer's drawable size (pixels); the Skia surface is recreated at
    // the new size in platformPrepareView (it is per-frame anyway).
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
    GrMtlTextureInfo info;
    info.fTexture.retain((__bridge GrMTLHandle)m_drawable.texture);
    const GrBackendRenderTarget rt =
            GrBackendRenderTargets::MakeMtl((int)lastW, (int)lastH, info);
    m_surface = SkSurfaces::WrapBackendRenderTarget(
            m_gr.get(), rt, kTopLeft_GrSurfaceOrigin,
            kN32_SkColorType, SkColorSpace::MakeSRGB(), nullptr);
}

void Renderer::platformPresentFrame() {
    // The base endFrame() has just flushed — on Metal the flush commits the
    // draw command buffer on m_mtlQueue. The present must run after that
    // command buffer: the queue completion handler runs after all command
    // buffers submitted before it.
    if (m_drawable == nil) return;
    CAMetalDrawable* d = m_drawable;
    m_drawable = nil;
    [m_mtlQueue addCompletedHandler:^{
        [d present];
    }];
}

void Renderer::platformSyncPresent() {
    // The UI thread is blocked here (windowDidResize's synchronous
    // repaint): wait for all previously submitted command buffers (the
    // draws) to complete. The present handler scheduled in
    // platformPresentFrame may run marginally after the wait returns; the
    // layer's TopLeft contents placement hides that one-frame gap.
    if (m_mtlQueue != nil) {
        [m_mtlQueue waitUntilCompleted];
    }
}

}  // namespace tetris::platform::cocoa

namespace tetris::frontend {
// The platform module's factory: constructs this platform's renderer.
std::unique_ptr<Renderer> createRenderer() {
    return std::make_unique<platform::cocoa::Renderer>();
}
}  // namespace tetris::frontend
