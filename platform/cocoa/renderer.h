// ============================================================================
//  macOS renderer — the platform part of tetris::frontend::Renderer.
//  ---------------------------------------------------------------------------
//  Metal: the renderer owns the Metal device and the command queue
//  (MTLCreateSystemDefaultDevice) and presents to the window directly
//  (threaded mode: the game thread owns the renderer — init/frame/shutdown;
//  the UI thread only pumps events).
//
//  Presentation target: a CAMetalLayer installed as the window content
//  view's layer. The UI layer's TetrisView is not layer-backed
//  (window.mm), so platformInit opts it in (setWantsLayer + setLayer); the
//  view's layerContentsPlacement = TopLeft (set in uiCreateWindow) takes
//  effect once the layer exists — while a resize is in flight, the last
//  presented frame stays pinned top-left instead of being stretched, and
//  the synchronous repaint (windowDidResize -> frame-sync callback)
//  replaces it within a frame.
//
//  Per frame (platformPrepareView): the layer's next drawable is acquired
//  (triple-buffered) and its texture is wrapped as the Skia render surface
//  (kN32 == BGRA8888 in memory on little-endian == the layer's
//  MTLPixelFormatBGRA8Unorm). Draw (the base class). endFrame: Skia's
//  flush() commits the draw command buffer on the shared queue; the
//  drawable is presented from a queue completion handler
//  (platformPresentFrame), which runs after every command buffer submitted
//  before it — i.e. after the draws.
//
//  The scene construction and the draw flow are the base class
//  (frontend/renderer.{h,cpp}); this file implements only the platform hooks
//  and the frontend's createRenderer() factory for this platform.
// ============================================================================
#pragma once

#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>

#include "frontend/renderer.h"

namespace tetris::platform::cocoa {

class Renderer : public tetris::frontend::Renderer {
private:
    bool platformInit(const UiWindow* win) override;
    void platformShutdown() override;
    bool platformResize(uint32_t w, uint32_t h) override;
    void platformPrepareView() override;
    void platformPresentFrame() override;
    void platformSyncPresent() override;

    // Own references to the Metal objects. The GrMtlBackendContext in
    // platformInit takes its own (and Ganesh takes another); these keep the
    // device/queue alive for the hooks. Released in platformShutdown — which
    // runs AFTER m_gr is released: the GrDirectContext's destructor forces
    // the outstanding Metal work (including the pending present handlers)
    // to finish, so the queue can be dropped safely.
    id<MTLDevice>       m_mtlDevice  = nil;
    id<MTLCommandQueue> m_mtlQueue   = nil;
    CAMetalLayer*       m_metalLayer = nil;
    // The drawable acquired for the current frame by platformPrepareView;
    // nil once platformPresentFrame hands it to the present handler.
    id<CAMetalDrawable> m_drawable   = nil;
};

}  // namespace tetris::platform::cocoa
