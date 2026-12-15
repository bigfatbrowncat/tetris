// ============================================================================
//  Renderer — the common, platform-agnostic part of the Skia renderer.
//  ---------------------------------------------------------------------------
//  Immediate-mode drawing on a per-frame SkSurface (Ganesh): one canvas
//  clear, then the scene's quads (field artwork, brick gems, font-atlas
//  text/HUD) as drawRects with a per-quad UV-mapped shader. All drawing is
//  derived from the TetrisBackend::Snapshot — this class knows nothing
//  about game rules.
//
//  This header (and frontend/renderer.cpp) owns everything that is identical
//  on every platform: the scene construction (board, pieces, HUD), the quad
//  format, the textures (field artwork, brick atlas, font atlas), the
//  per-frame draw flow, and the screenshot file format. It only calls Skia
//  (the cross-platform API) and the neutral ui/window.h C API — no platform
//  conditionals, no OS APIs.
//
//  The platform-specific parts — creating the GrDirectContext for the
//  platform's backend (Vulkan / GL-on-ANGLE / Metal), the render surface
//  (the offscreen image, the ANGLE pbuffer, the CAMetalLayer drawable), the
//  resize path, the frame handover, the present sync, the screenshot
//  capture — are implemented by one subclass per platform, in files that
//  mirror this one:
//
//    platform/cocoa/renderer.{h,mm}    tetris::platform::cocoa::Renderer
//        Metal; Skia presents to the window (threaded mode).
//    platform/gtk/renderer.{h,cpp}     tetris::platform::gtk::Renderer
//        Headless Vulkan; the scene renders into an offscreen image that is
//        exported as a dma-buf and blitted 1:1 by the GTK GL area.
//    platform/win32/renderer.{h,cpp}   tetris::platform::win32::Renderer
//        GL (GLES) on ANGLE over the UI layer's D3D11 device; the scene
//        renders into the UI layer's scene texture (DirectComposition
//        presentation).
//
//  Relationship: the platform renderers inherit this class and implement its
//  protected platform hooks; the base class fixes the frame flow
//  (init -> resize -> prepare view -> scene build -> draw -> frame ->
//  handover). The platform's GrDirectContext (m_gr) and current render
//  surface (m_surface) live in the base class: the platform hooks create
//  them, the base draw flow and shutdown use them.
//  tetris::frontend::createRenderer() — declared here, defined by the
//  platform module for the build platform — constructs the concrete
//  renderer.
// ============================================================================
#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include <SkCanvas.h>
#include <SkSurface.h>
#include <gpu/ganesh/GrDirectContext.h>

#include "font.h"
#include "tetris_backend.h"
#include "ui/window.h"

namespace tetris::frontend {

// A linear color (the scene palette and the text colors).
struct RGB { float r, g, b; };
// One scene quad: a rect in world coordinates (y up) textured with a rect
// of the atlas (v down, v0 = top), modulated by an r,g,b color. t is the
// brick piece id (0-6) for brick gems — each piece is its own texture — and
// -1 for field/text quads.
struct Quad { float x0, y0, x1, y1, u0, v0, u1, v1, r, g, b; int t = -1; };

// A rectangle in field.png pixel coordinates (top-left origin, y down).
struct ImageRect { int x0, y0, x1, y1; };
// A rectangle in world coordinates (y up).
struct RectF { float x0, y0, x1, y1; };

// The per-frame layout in world space: the board rect (aligned with the
// "glass" of field.png, the dark-brick background) and the HUD value slots
// (the artwork's right-side SCORE / LEVEL / LINES panels and the NEXT
// preview area). Recomputed every frame from the window size, because the
// artwork is contain-fit + centered in the window.
struct Layout {
    RectF board;
    RectF score;
    RectF level;
    RectF lines;
    RectF next;
};

class Renderer {
public:
    Renderer();
    ~Renderer();
    Renderer(const Renderer&) = delete;
    Renderer& operator=(const Renderer&) = delete;

    // Create the platform's GPU context (through the platform init hook,
    // which stores the GrDirectContext in m_gr) on the given native window
    // data (handle + platform type; offscreen flag on the Linux and
    // Windows composition paths), and build the common textures.
    bool init(const UiWindow* win);

    // Destroy resources and shut the GPU down.
    void shutdown();

    // Build the scene for this frame and draw it (does not end the frame).
    // Returns false when nothing was drawn (the frame's surface is then
    // whatever the previous frame left in it).
    bool render(const TetrisBackend::Snapshot& s, uint32_t pixelW, uint32_t pixelH);

    // End the frame (submit the draws; then the platform's frame handover —
    // on Linux the rendered frame is exported as a dma-buf and handed to
    // the UI layer).
    void endFrame();

    // Block until the frame submitted by the preceding endFrame() has been
    // presented to the native surface.
    void syncPresent();
    // Mark the NEXT render()/endFrame() as a synchronous resize frame (the UI
    // thread is blocked in repaintSynchronous waiting for exactly this frame
    // to be presented). The platform hooks (m_syncResizeFrame, game thread
    // only) then adapt: macOS moves the frame's present to the UI thread
    // (uiPresentFrame) so it commits with the window's new bounds.
    void setSyncResize(bool sync) { m_syncResizeFrame = sync; }
    // Present the frame flushed by the preceding endFrame() FROM THE CALLER
    // (the UI thread). macOS synchronous resize: the frame's drawable is
    // presented inside the caller's CATransaction (the resize transaction),
    // so the new-size content and the window's new bounds commit together —
    // same refresh, no one-frame "old content at the new size" gap on zoom /
    // restore. Blocks until the game thread has flushed the frame (or there
    // was no drawable). No-op on the other platforms (their present already
    // lands with the frame).
    virtual void uiPresentFrame() {}

    // Ask for a screenshot (via the platform's capture path).
    void requestScreenShot(const char* path);

protected:
    // ------------------------------------------------------------------------
    //  Platform hooks, implemented by tetris::platform::<os>::Renderer.
    //  The base class fixes the frame flow; the hooks fill in the platform's
    //  behavior at the marked points of it.
    // ------------------------------------------------------------------------
    // Create the platform's GPU resources: the Vulkan instance/device (Linux)
    // or the EGL/ANGLE stack over the UI layer's D3D11 device (Windows) or
    // the Metal device/queue + CAMetalLayer (macOS), and the GrDirectContext
    // (stored in m_gr). Return false when the renderer cannot start.
    virtual bool platformInit(const UiWindow* win) = 0;
    // Destroy the platform's GPU objects. Runs AFTER m_surface and m_gr are
    // released (the GrDirectContext destructor flushes and syncs the
    // outstanding GPU work on the platform's device, so it must still be
    // alive).
    virtual void platformShutdown() {}
    // Runs BEFORE m_surface and m_gr are released. The GL backend needs the
    // GL context current while the surface and the GrDirectContext are
    // destroyed (their destructors issue GL calls); the other backends have
    // nothing to do.
    virtual void platformPreContextDestroy() {}
    // The platform's resize path, before the first draw at the new size
    // (the Linux scene image recreation; the Windows pbuffer re-creation;
    // the Metal layer's drawableSize). The new render surface (m_surface)
    // must exist when this returns true.
    virtual bool platformResize(uint32_t w, uint32_t h) = 0;
    // Per-frame view setup, before the draw (the Metal nextDrawable +
    // surface wrap; the Windows GL context bind).
    // Linux: nothing to do (the surface lives until the next resize and the
    // Vulkan device needs no per-frame binding); Windows and macOS override.
    virtual void platformPrepareView() {}
    // After the draws: hand the rendered frame to the platform's
    // presentation path (the dma-buf export on Linux; the GL unbind on
    // Windows; a no-op when the platform presents to the surface directly
    // — the macOS present happens in platformPresentFrame too: flush +
    // present the drawable).
    virtual void platformPresentFrame() {}
    // Block until the frame submitted by the preceding endFrame() has been
    // presented to the native surface (the Metal path commits an empty
    // command buffer after the draws and waits for it; a no-op when the UI
    // layer's present is the sync — the Linux blit, the Windows swap chain
    // Present).
    virtual void platformSyncPresent() {}
    // The synchronous-resize hooks (setSyncResize / uiPresentFrame) are in
    // the PUBLIC section above: the frontend (not the platform) drives them.
    // m_syncResizeFrame (set by setSyncResize) is read by the platform hooks
    // of the same frame (macOS: platformPresentFrame / platformSyncPresent).
    // Screenshot capture: read the surface back and write the BMP. Overridden
    // on Windows (the UI layer's scene-texture readback, the same texture
    // Skia rendered into).
    virtual void platformRequestScreenShot(const char* path);

    // The size of the frame buffer as it currently is (the last successful
    // resize); the hooks use it (e.g. for readbacks and the Metal surface
    // wrap).
    uint32_t lastW = 0, lastH = 0;

    // The platform's GPU context (created in platformInit, released in
    // shutdown) and the current render surface (created in platformResize /
    // platformPrepareView, released on resize and in shutdown).
    sk_sp<GrDirectContext> m_gr;
    sk_sp<SkSurface> m_surface;
    // Set by setSyncResize() (game thread, before the synchronous frame's
    // render()/endFrame()) and consumed by the platform hooks of that same
    // frame; cleared by the frontend afterwards.
    bool m_syncResizeFrame = false;

private:
    // --- scene construction (all from the Snapshot; defined in renderer.cpp)
    // Append a textured quad to v: (x0,y0)-(x1,y1) in world (y up), uv the
    // atlas rect (v down), r,g,b the modulation color, grow the per-side
    // inflation in world units (see kSolidGrowPx), t the brick piece id
    // (brick gems only; -1 otherwise).
    void addQuad(std::vector<Quad>& v, float x0, float y0, float x1, float y1,
                 const UVRect& uv, float r, float g, float b, float grow = 0.0f,
                 int t = -1);
    void drawText(std::vector<Quad>& v, float x, float y, const std::string& s,
                  const RGB& c, float cell = 1.0f);
    // Append one tetromino cell as a brick gem: the piece-t texture (or a
    // solid-color quad from the font atlas when the brick images are
    // missing), tinted by c. x0,y0 = cell bottom-left, x1,y1 = top-right
    // (world, y up).
    void drawBrickCell(float x0, float y0, float x1, float y1, int t,
                       const RGB& c, float grow = 0.0f);
    // Append the NEXT preview: the 4x4 box with bottom-left (bx,by) and cell
    // size `cell`, built from brick gems.
    void drawNext(const TetrisBackend::Cell cells[4], float bx, float by,
                  float cell, float grow = 0.0f);
    // Append a numeric value in gold, centered in its panel slot.
    void drawValue(std::vector<Quad>& v, const RectF& slot, int value, int maxDigits);
    void drawOverlay(std::vector<Quad>& v, const Layout& L, const std::string& head,
                     const std::string& sub, float grow = 0.0f);
    // Build the scene: brick cells (locked grid, ghost, piece, NEXT) go into
    // m_brickQuads; HUD text and overlays into m_quads.
    void buildScene(const Layout& L, const TetrisBackend::Snapshot& s, float grow);
    // Draw one scene quad into the canvas (the world CTM is already
    // concatenated): the per-quad UV rect maps the quad's (grown) rect to the
    // texture rect, the paint color modulates the premultiplied texture — the
    // same composition as the old bgfx shader (premultiplied texture * vertex
    // color, src-over over the opaque clear). constraint defaults to strict
    // (never sample outside src — required for glyph atlases — but it drops
    // mipmaps); pass kFast for full-rect draws of a mipmapped image.
    void drawQuad(SkCanvas* canvas, const Quad& q, SkImage* tex,
                  SkSamplingOptions sampling,
                  SkCanvas::SrcRectConstraint constraint =
                      SkCanvas::kStrict_SrcRectConstraint);
    // The per-frame layout (board + HUD slots) in world space. The board is
    // the "glass" of field.png mapped through the artwork's contain-fit
    // screen rect into world; without the artwork, the old fixed layout.
    Layout computeLayout(uint32_t pw, uint32_t ph) const;
    // Load res/field.png (next to the executable) into a texture.
    // A failure is non-fatal: the game renders without the background.
    void loadFieldImage();
    // Load the seven res/brick-<color>.png textures, one mipmapped GPU
    // texture each (index = piece id). A failure is non-fatal: pieces render
    // as solid-color quads instead.
    void loadBricks();
    // Append the field background quad (contain-fit to the window, centered)
    // in world space. The window center maps to world (13,13) with
    // min(pw,ph)/26 px per world unit (the world CTM in render()), so the
    // screen-space image rectangle converts to world by dividing by that
    // scale.
    void drawField(std::vector<Quad>& v, uint32_t pw, uint32_t ph);

    // --- state ---------------------------------------------------------------
    bool ok = false;

    // Frame scene assembly: text/HUD (font atlas) and brick gems (per-piece
    // textures); the two passes use different textures.
    std::vector<Quad> m_quads;
    std::vector<Quad> m_brickQuads;
    // Font atlas (built at init, 128x72, the 5x7 glyphs + the white strip).
    sk_sp<SkImage> m_fontAtlas;
    // Field background (res/field.png), drawn under the scene; null when the
    // image could not be loaded.
    sk_sp<SkImage> m_fieldTex;
    uint32_t fieldW = 0, fieldH = 0;
    // The seven res/brick-<color>.png gems, one mipmapped GPU texture each
    // (index = piece id). Empty when the images could not be loaded (the
    // pieces then render as solid-color quads from the font atlas).
    std::vector<sk_sp<SkImage>> m_brickTexs;
    bool m_bricksOk = false;
};

// Write a 24-bit BMP from 4-byte pixels (RGBA premultiplied; the alpha is 255
// everywhere, so premultiplied == straight); the screenshot file format,
// shared by the base readback and the platform capture paths.
void writeBmp(const char* path, uint32_t w, uint32_t h, uint32_t pitch,
              const uint8_t* data, bool yflip, bool isBgra);

// Implemented by exactly one platform module (platform/<os>/renderer.cpp or
// renderer.mm); it constructs the concrete tetris::platform::<os>::Renderer
// for the build platform.
std::unique_ptr<Renderer> createRenderer();

}  // namespace tetris::frontend
