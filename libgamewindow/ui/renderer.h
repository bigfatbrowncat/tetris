// ============================================================================
//  Renderer — the platform renderer interface (generic, application-agnostic).
//  ---------------------------------------------------------------------------
//  One abstract base class per platform: the platform module
//  (platform/<os>/renderer.{h,cpp,mm}) subclasses it, owns the GPU context
//  and the render surface for its backend (Vulkan / GL-on-ANGLE / Metal),
//  and implements the platform hooks below. This class knows NOTHING about
//  the application's content — it only owns the GrDirectContext (m_gr) and
//  the current render surface (m_surface), tracks the frame buffer size,
//  carries the synchronous-resize flag, and provides the default screenshot
//  capture (read surface() back through Skia, write the BMP).
//
//  The application (e.g. the Tetris frontend) owns the scene/content side
//  and drives the hooks in a fixed frame flow:
//
//    init:      platformInit(win)          once, with the window's native data
//    per frame: resize(w, h)               when the size changed (-> platformResize)
//               platformPrepareView()      before the canvas is obtained
//               ...draw into surface()...  the application's own Skia code
//               end of frame:              gr()->flushAndSubmit();
//                                          platformPresentFrame()
//    sync:      syncPresent()              block until the frame is presented
//    teardown:  platformPreContextDestroy()
//               (the application releases its own GPU images here)
//               releaseContext()           surface, then the GrDirectContext
//               platformShutdown()         the platform's GPU objects
//
//  gamewindow::createRenderer() — declared here, defined by the platform
//  module for the build platform — constructs the concrete renderer.
// ============================================================================
#pragma once

#include <cstdint>
#include <memory>

#include <SkSurface.h>
#include <gpu/ganesh/GrDirectContext.h>

#include "ui/window.h"

namespace gamewindow {

class Renderer {
public:
    Renderer();
    virtual ~Renderer();
    Renderer(const Renderer&) = delete;
    Renderer& operator=(const Renderer&) = delete;

    // ------------------------------------------------------------------------
    //  Platform hooks, implemented by the platform/<os> subclasses.
    // ------------------------------------------------------------------------
    // Create the platform's GPU resources: the Vulkan instance/device (Linux)
    // or the EGL/ANGLE stack over the UI layer's D3D11 device (Windows) or
    // the Metal device/queue + CAMetalLayer (macOS), and the GrDirectContext
    // (stored in m_gr). Return false when the renderer cannot start.
    virtual bool platformInit(const UiWindow* win) = 0;
    // Destroy the platform's GPU objects. Runs AFTER releaseContext() (the
    // render surface and the GrDirectContext are already released — their
    // destructors flush and sync the outstanding GPU work on the platform's
    // device, so the device must still be alive here).
    virtual void platformShutdown() {}
    // Runs BEFORE releaseContext(). The GL backend needs the GL context
    // current while the surface and the GrDirectContext are destroyed (their
    // destructors issue GL calls); the other backends have nothing to do.
    virtual void platformPreContextDestroy() {}
    // The platform's resize path, before the first draw at the new size (the
    // Linux scene image recreation; the Windows pbuffer re-creation; the
    // Metal layer's drawableSize). The new render surface (m_surface) must
    // exist when this returns true. Called by resize() only when (w, h)
    // differs from the last successful size.
    virtual bool platformResize(uint32_t w, uint32_t h) = 0;
    // Per-frame view setup, before the draw (the Metal nextDrawable +
    // surface wrap; the Windows GL context bind). Must run before surface()
    // is used: on the platforms that wrap a per-frame drawable it
    // (re)creates m_surface. Linux: nothing to do.
    virtual void platformPrepareView() {}
    // After the draws: hand the rendered frame to the platform's
    // presentation path (the dma-buf export on Linux; the GL unbind on
    // Windows; a no-op when the platform presents to the surface directly
    // — the macOS present happens in platformPresentFrame too: flush +
    // present the drawable).
    virtual void platformPresentFrame() {}
    // Block until the frame submitted by the preceding flush has been
    // presented to the native surface (the Metal path commits an empty
    // command buffer after the draws and waits for it; a no-op when the UI
    // layer's present is the sync — the Linux blit, the Windows swap chain
    // Present).
    virtual void platformSyncPresent() {}
    // Screenshot capture: read the surface back and write the BMP. The
    // default reads surface() through Skia — correct for the offscreen-image
    // platforms (headless Vulkan on Linux). Platforms that cannot safely
    // read through Skia (Metal: a readPixels failure abandons the whole
    // GrDirectContext) or whose frame lives in a UI-layer texture (Windows:
    // the scene-texture readback) override it.
    virtual void platformRequestScreenShot(const char* path);
    // Present the frame flushed by the preceding flush FROM THE CALLER (the
    // UI thread). macOS synchronous resize: the frame's drawable is
    // presented inside the caller's CATransaction (the resize transaction),
    // so the new-size content and the window's new bounds commit together —
    // same refresh, no one-frame "old content at the new size" gap on zoom /
    // restore. No-op on the other platforms (their present already lands
    // with the frame).
    virtual void uiPresentFrame() {}

    // ------------------------------------------------------------------------
    //  Driven by the application (non-virtual).
    // ------------------------------------------------------------------------
    // The resize path: when (w, h) equals the last successful size, nothing
    // happens; otherwise platformResize runs and the new size is recorded on
    // success. Returns: 1 = resized now, 0 = already at (w, h),
    // -1 = the resize failed (the caller skips the frame; the next call
    // retries, the platform keeps its old surface then).
    int resize(uint32_t w, uint32_t h);
    // Release the render surface and the GrDirectContext (in that order).
    // The application calls this after releasing its own GPU images (they
    // reference the context's image context — unref'ing the last one after
    // the platform's device is gone would submit on a dead device) and
    // BEFORE platformShutdown().
    void releaseContext() { m_surface.reset(); m_gr.reset(); }
    // Mark the next frame as a synchronous resize frame (the UI thread is
    // blocked waiting for exactly this frame to be presented; macOS moves
    // its present to the UI thread — uiPresentFrame). Set by the
    // application (game thread), consumed by the platform hooks of the same
    // frame.
    void setSyncResize(bool sync) { m_syncResizeFrame = sync; }
    bool syncResize() const { return m_syncResizeFrame; }

    // The platform's GPU context (created in platformInit, released in
    // releaseContext) and the current render surface (created in
    // platformResize / platformPrepareView, released on resize and in
    // releaseContext). The application draws into surface()->getCanvas()
    // after platformPrepareView() and flushes with gr()->flushAndSubmit()
    // at the end of the frame.
    GrDirectContext* gr() const { return m_gr.get(); }
    SkSurface* surface() const { return m_surface.get(); }
    // The size of the frame buffer as it currently is (the last successful
    // resize); the platform hooks use it (e.g. for readbacks and the Metal
    // surface wrap).
    uint32_t lastW() const { return m_lastW; }
    uint32_t lastH() const { return m_lastH; }

protected:
    sk_sp<GrDirectContext> m_gr;
    sk_sp<SkSurface> m_surface;
    uint32_t m_lastW = 0, m_lastH = 0;
    // Set by setSyncResize() (application thread, before the synchronous
    // frame's draws) and consumed by the platform hooks of that same frame.
    bool m_syncResizeFrame = false;
};

// Write a 24-bit BMP from 4-byte pixels (RGBA premultiplied; the alpha is 255
// everywhere, so premultiplied == straight); the screenshot file format,
// shared by the default capture path and the platform capture paths.
void writeBmp(const char* path, uint32_t w, uint32_t h, uint32_t pitch,
              const uint8_t* data, bool yflip, bool isBgra);

// Implemented by exactly one platform module (platform/<os>/renderer.cpp or
// renderer.mm); it constructs the concrete platform renderer for the build
// platform.
std::unique_ptr<Renderer> createRenderer();

}  // namespace gamewindow
