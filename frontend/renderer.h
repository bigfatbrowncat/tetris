// ============================================================================
//  Renderer — the game's platform-agnostic Skia renderer.
//  ---------------------------------------------------------------------------
//  Immediate-mode drawing on a per-frame SkSurface (Ganesh): one canvas
//  clear, then the scene's quads (field artwork, brick gems, font-atlas
//  text/HUD) as drawRects with a per-quad UV-mapped shader. All drawing is
//  derived from the TetrisBackend::Snapshot — this class knows nothing
//  about game rules.
//
//  This header (and frontend/renderer.cpp) owns everything that is identical
//  on every platform: the scene construction (board, pieces, HUD), the quad
//  format, the textures (field artwork, the brick/frame SVG raster cache,
//  font atlas), the per-frame draw flow, and the layout.
//
//  The platform side — the GrDirectContext for the platform's backend
//  (Vulkan / GL-on-ANGLE / Metal), the render surface (the offscreen image,
//  the ANGLE pbuffer, the CAMetalLayer drawable), the resize path, the frame
//  handover, the present sync — differs per UI library:
//
//  Linux/Windows (libpurist, TETRIS_USE_LIBPURIST): the frontend IS the
//  libpurist contents handler — the Skia overlay owns the GrDirectContext
//  and the scene surface and hands this class the scene canvas per frame
//  (renderScene). On Linux the overlay is the Vulkan one (an offscreen scene
//  image exported as a dma-buf, blitted 1:1 by the GTK4 GL area); on Windows
//  the ANGLE-over-D3D11 one (a pbuffer over the WindowWin32 backend's scene
//  texture, blitted to the composition swap chain). endFrame/syncPresent are
//  no-ops (the Skia adapter flushes after drawIntoSurface returns); the
//  screenshot reads the overlay's scene surface back through Skia.
//
//  macOS (libpurist, TETRIS_USE_LIBPURIST + __APPLE__): threaded mode —
//  this class drives the libpurist Metal overlay (SkiaMetalOverlay)
//  directly: the frame flow is init (the overlay builds the Metal stack
//  over the CAMetalLayer the WindowCocoa backend installed on the MAIN
//  thread) -> resize -> prepare view (the next drawable, wrapped as the
//  render surface) -> scene build -> draw -> flush -> present (render),
//  endFrame (flush + presentFrame), syncPresent (the synchronous-resize
//  handshake — the frame's present moves to the UI thread, uiPresentFrame)
//  and the screenshot (the overlay's blit readback + writeBmp below).
//
//  The legacy (libgamewindow, !TETRIS_USE_LIBPURIST) build: this class
//  OWNS a platform renderer (gamewindow::createRenderer()) and drives it
//  through render() — the same frame flow, with the platform hooks
//  (libgamewindow/platform/{cocoa,win32}/renderer.*) filling in the marked
//  points. No platform builds this anymore (all three moved to libpurist);
//  it stays until libgamewindow is removed.
//
//  The dependency is one-way: the game depends on the UI library, never the
//  other way around.
// ============================================================================
#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>
#include <chrono>

#include <SkCanvas.h>
#include <modules/svg/include/SkSVGDOM.h>

#include "font.h"
#include "tetris_backend.h"
#ifndef TETRIS_USE_LIBPURIST
#include "ui/renderer.h"
#include "ui/window.h"
#else
#include <include/gpu/ganesh/GrDirectContext.h>
namespace purist::graphics::skia { class SkiaOverlay; }  // full header in renderer.cpp
#endif

class SkSVGDOM;  // Skia's parsed SVG document (the brick/frame sources; the
                 // full header is only needed in renderer.cpp).

namespace tetris::frontend {

// A linear color (the scene palette and the text colors).
struct RGB { float r, g, b; };
// One scene quad: a rect in world coordinates (y up) textured with a rect
// of the atlas (v down, v0 = top), modulated by an r,g,b color.
struct Quad {
    float x0, y0, x1, y1, u0, v0, u1, v1, r, g, b;
    // Brick quads only: the index into the rasterized brick-texture cache
    // (m_brickImgs — one texture per piece color; the brick/frame quads use
    // the full texture, u/v = 0..1, so this picks WHICH image, not a
    // sub-rect). -1 for the field/text quads (their image is fixed per pass).
    int tex = -1;
    // Alpha modulation of the quad's color (0..1, default 1 = opaque). Only
    // the glow-mask quads use it (the per-frame fire-like flicker).
    float a = 1.0f;
    // In-place mirrors of the sampled texture (about the quad's center axes;
    // the rect maps onto itself, so the image stays put). Only the sparkle
    // quads use them (the sparklemasks' random horizontal/vertical flip).
    bool flipX = false, flipY = false;
};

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

#ifndef TETRIS_USE_LIBPURIST
    // Create the platform's GPU context (through the libgamewindow platform
    // renderer this class owns, gamewindow::createRenderer()) on the given
    // native window data (handle + platform type; offscreen flag on the
    // Windows composition path), and build the common textures.
    bool init(const UiWindow* win);
#else
    // Build the common textures on the libpurist overlay's GrDirectContext
    // (the overlay owns the context + the scene surface; this class keeps a
    // reference for the screenshot readback). Linux: the Vulkan overlay's
    // offscreen scene image; Windows: the ANGLE pbuffer; macOS: the Metal
    // overlay's init() runs FIRST (the game thread builds the command queue +
    // the GrDirectContext over the adopted CAMetalLayer's device — the
    // WindowCocoa backend installed the layer on the main thread before the
    // window was shown), the textures upload on that context.
    bool init(std::shared_ptr<purist::graphics::skia::SkiaOverlay> overlay);
#endif

    // Destroy resources and shut the GPU down.
    void shutdown();

    // Build the scene for this frame and draw it into `canvas` (does not end
    // the frame). Returns false when nothing was drawn (the frame's surface
    // is then whatever the previous frame left in it). Shared by every
    // platform: the libgamewindow render() below wraps it with the
    // platform's resize + surface handling; the libpurist frontend passes
    // the overlay's scene canvas (renderScene).
    bool renderScene(const TetrisBackend::Snapshot& s, uint32_t pixelW,
                     uint32_t pixelH, SkCanvas* canvas);

#if !defined(TETRIS_USE_LIBPURIST) || defined(__APPLE__)
    // Build the scene and draw it on the platform's per-frame surface (the
    // frame flow: resize -> prepare view -> scene build -> draw). Legacy
    // (libgamewindow): the platform renderer's surface; macOS (libpurist):
    // the Metal overlay's per-frame drawable (the frame is skipped — false —
    // when the overlay's freeze gate drops it or no drawable is available).
    bool render(const TetrisBackend::Snapshot& s, uint32_t pixelW, uint32_t pixelH);
#endif

    // End the frame (submit the draws; then the platform's frame handover).
    // Linux/Windows (libpurist): a no-op — the Skia adapter
    // flushAndSubmits the context right after drawIntoSurface returns, and
    // the overlay presents the scene image as a dma-buf itself. macOS
    // (libpurist): flushAndSubmit + the overlay's presentFrame (the drawable
    // handover; on a synchronous resize frame the drawable is stashed for the
    // UI thread's uiPresentFrame instead). Legacy (libgamewindow):
    // flushAndSubmit + the platform renderer's present hook.
    void endFrame();

    // Block until the frame submitted by the preceding endFrame() has been
    // presented to the native surface. Linux/Windows (libpurist): a no-op
    // (the dma-buf handover is synchronous inside the frame callback).
    // macOS (libpurist): the overlay's syncPresent (the synchronous-resize
    // handshake; otherwise an empty command buffer on the serial queue).
    // Legacy (libgamewindow): the platform renderer's sync hook.
    void syncPresent();
#if defined(TETRIS_USE_LIBPURIST) && defined(__APPLE__)
    // macOS (libpurist): forwarded to the Metal overlay (the
    // synchronous-resize handshake lives there): mark the NEXT
    // prepareView/presentFrame as a synchronous resize frame (the UI thread
    // is blocked in repaintSynchronous waiting for exactly this frame to be
    // presented), and present the frame flushed by the preceding endFrame()
    // FROM THE CALLER (the UI (main) thread) — inside the resize
    // CATransaction (presentsWithTransaction), so the new-size content and
    // the window's new bounds commit together (same refresh, no one-frame
    // gap on zoom / restore). Defined in renderer.cpp (the overlay's full
    // type is only included there).
    void setSyncResize(bool sync);
    void uiPresentFrame();
#elif defined(TETRIS_USE_LIBPURIST)
    // No-ops on libpurist (Linux/Windows): the synchronous-resize path (a
    // blocked UI thread waiting for one presented frame) only exists on
    // macOS — the other platforms present with the frame.
    void setSyncResize(bool) {}
    void uiPresentFrame() {}
#else
    // Mark the NEXT render()/endFrame() as a synchronous resize frame (the UI
    // thread is blocked in repaintSynchronous waiting for exactly this frame
    // to be presented). The platform renderer's hooks (m_syncResizeFrame,
    // game thread only) then adapt: macOS moves the frame's present to the UI
    // thread (uiPresentFrame) so it commits with the window's new bounds.
    void setSyncResize(bool sync) { m_plat->setSyncResize(sync); }
    // Present the frame flushed by the preceding endFrame() FROM THE CALLER
    // (the UI thread). macOS synchronous resize: the frame's drawable is
    // presented inside the caller's CATransaction (the resize transaction),
    // so the new-size content and the window's new bounds commit together —
    // same refresh, no one-frame "old content at the new size" gap on zoom /
    // restore. Blocks until the game thread has flushed the frame (or there
    // was no drawable). No-op on the other platforms (their present already
    // lands with the frame).
    void uiPresentFrame() { m_plat->uiPresentFrame(); }
#endif

    // Ask for a screenshot: Linux/Windows (libpurist) the overlay's scene
    // surface is read back through Skia; macOS (libpurist) the Metal overlay
    // blits the frame's drawable into a buffer; legacy (libgamewindow) the
    // platform renderer's capture path. All three write the BMP here
    // (frontend/renderer.cpp, writeBmp).
    void requestScreenShot(const char* path);

private:
    // The common texture setup (called from both init() overloads): the font
    // atlas, the field artwork, the brick/frame SVG raster cache and the
    // digit textures — all uploaded through gr().
    bool initTextures();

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
    // Append one tetromino cell as a brick gem into dst: the brick SVG
    // texture of color index t (or a solid-color quad from the font atlas
    // when the brick SVGs are missing), tinted by c. x0,y0 = cell
    // bottom-left, x1,y1 = top-right (world, y up).
    void drawBrickCell(std::vector<Quad>& dst, float x0, float y0, float x1, float y1,
                       int t, const RGB& c, float grow = 0.0f);
    // Append one golden frame (res/brick-frame.svg) into dst over the cell
    // rect (x0,y0 = bottom-left, x1,y1 = top-right, world, y up), untinted
    // and NOT inflated (the frame edges must stay aligned with the cell
    // grid). A no-op when the frame texture is unavailable.
    void drawFrameCell(std::vector<Quad>& dst, float x0, float y0, float x1, float y1);
    // Append the NEXT preview: the 4x4 box with bottom-left (bx,by) and cell
    // size `cell`, built from brick gems into m_nextQuads (drawn over the
    // NEXT glow mask; solid-color quads from the font atlas when the brick
    // SVGs are missing).
    void drawNext(const TetrisBackend::Cell cells[4], float bx, float by,
                  float cell, float grow = 0.0f);
    // Append a numeric value in its panel slot: the golden digits of
    // res/digits.svg (into m_digitQuads), falling back to the dot-matrix font
    // (into v) when the font file is missing. All HUD values share the digit
    // height `fixedH` (world units, the LEVEL slot's size — buildScene passes
    // it), width-capped so long values shrink instead of overflowing, and are
    // centered on the slot — the artwork's painted value area — so the values
    // stay aligned with the background at any window size; dropFrac nudges the
    // value down (screen-down = -y) by that fraction of the drawn height.
    void drawValue(std::vector<Quad>& v, const RectF& slot, int value, int maxDigits,
                   float fixedH, float dropFrac = 0.0f);
    void drawOverlay(std::vector<Quad>& v, const Layout& L, const std::string& head,
                     const std::string& sub, float grow = 0.0f);
    // Build the scene: the golden frames (around the locked cells + the ghost
    // shadow) go into m_frameQuads, drawn behind all bricks; the locked
    // cells' gems into m_brickQuads, the NEXT preview's gems into m_nextQuads
    // and the falling piece's into m_pieceQuads (both over the glow masks);
    // HUD text and overlays into m_quads. Also maintains the glow masks
    // (m_glowPiece / m_glowNext) for the falling piece and the NEXT preview.
    void buildScene(const Layout& L, const TetrisBackend::Snapshot& s, float grow);
    // Draw one scene quad into the canvas (the world CTM is already
    // concatenated): the per-quad UV rect maps the quad's (grown) rect to the
    // texture rect, the paint color modulates the premultiplied texture — the
    // same composition as the old bgfx shader (premultiplied texture * vertex
    // color, src-over over the opaque clear). The quad's alpha (q.a) scales
    // the paint's alpha. constraint defaults to strict (never sample outside
    // src — required for glyph atlases — but it drops mipmaps); pass kFast
    // for full-rect draws of a mipmapped image. blend defaults to src-over;
    // pass kPlus for the glow stack, whose layers SUM (premultiplied src +
    // dst, each channel clamped at 255 — overflow burns to white).
    void drawQuad(SkCanvas* canvas, const Quad& q, SkImage* tex,
                  SkSamplingOptions sampling,
                  SkCanvas::SrcRectConstraint constraint =
                      SkCanvas::kStrict_SrcRectConstraint,
                  SkBlendMode blend = SkBlendMode::kSrcOver);
    // The per-frame layout (board + HUD slots) in world space. The board is
    // the "glass" of field.png mapped through the artwork's contain-fit
    // screen rect into world; without the artwork, the old fixed layout.
    Layout computeLayout(uint32_t pw, uint32_t ph) const;
    // Load res/field.png (next to the executable) into a texture.
    // A failure is non-fatal: the game renders without the background.
    void loadFieldImage();
    // Parse the seven res/brick-<color>.svg and res/brick-frame.svg into
    // SkSVGDOMs (once, at init). A missing brick SVG is non-fatal: the
    // pieces render as solid-color quads instead; a missing frame SVG only
    // drops the frames (the ghost falls back to the dimmed gem).
    void loadBricks();
    // Parse res/digits.svg (the golden digit font) and resolve, per digit,
    // the id of its top-level layer (the whole digit: shadow, top shade and
    // the golden bevel), then pre-render the digits into fixed 256x256
    // mipmapped textures (rasterizeDigits, once — no re-rasterization on
    // resize). Non-fatal: a missing file or a missing digit layer falls the
    // values back to the dot-matrix font (m_digitsOk).
    void loadDigits();
    // Pre-render the parsed digit layers into fixed kDigitTexSize x
    // kDigitTexSize textures (the tone curve baked in pixel-wise, uploaded
    // with a mip chain). The ten digits rasterize concurrently on worker
    // threads (the parsed DOM is read-only for rendering): the SVG's blur
    // filters cost ~150 ms per digit at this size, and sequentially they
    // stalled the startup path. Called once from loadDigits at init — the
    // digit textures are size-independent, so a window resize never
    // re-renders the digits' SVG.
    void rasterizeDigits();
    // Rasterize the parsed SVG DOMs ONCE (at init) into textures sized for
    // the game window zoomed to the FULL SCREEN (the primary monitor's
    // size), each dimension rounded UP to the next power of two and uploaded
    // with a mip chain: the textures are size-independent, so no window
    // resize ever re-renders an SVG — smaller windows would sample the
    // reduced (lower) mip levels on a backend where mip-filtered sampling
    // is safe (on ANGLE/D3D11 every pass but the field draws bilinearly —
    // see the render() pass notes); a larger window magnifies the base
    // level (still smooth, no re-render). Sets m_refPxPerUnit (the
    // same reference scale the glow masks compose at). Called from init().
    void rasterizeBricks();
    // One glowing shape (the falling piece / the NEXT preview): the cells
    // (grid coords, y down — the rebuild key), the composited glow-mask
    // texture (updateGlowMask), and the world rect (y up) the mask maps to:
    // the cells' bbox inflated by the glow box's overhang past the cells.
    // valid = there is something to draw this frame (the piece exists and
    // has in-bounds cells / the NEXT preview has cells).
    struct GlowShape {
        std::vector<std::pair<int, int>> cells;
        sk_sp<SkImage> mask;
        RectF rect{};
        bool valid = false;
        // The shape's natural mask size in world units (one glow box: cell x
        // kGlowSpan/kSvgW) — the 100% reference of the popping sparkles that
        // spawn from this shape's cubes.
        float natW = 0.0f, natH = 0.0f;
        // The world-space centers (x, y) of the shape's cells — the popping
        // sparkles' emission points (one spot per cube, set in buildScene).
        std::vector<std::pair<float, float>> centers;
    };
    // One popping sparkle (the flame effect's upgrade): a cached sparklemask
    // (a Firebase_N + Sparkles_N pair of res/brick-glowing.svg) drawn
    // additively under one cube of the shape it spawned from (the falling
    // piece's or the NEXT preview's), riding along with that cube while the
    // shape lives (its center is refreshed from the shape's per-cell centers
    // every frame), scaling up exponentially (kSparkleScaleMax - B*exp(-A*t))
    // while its opacity decays exponentially, for kSparkleLife seconds. Once
    // the shape is gone (the piece locked) the sparkle keeps its last spot
    // and finishes its life there.
    struct Sparkle {
        bool active = false;
        int mask = 0;                     // sparklemask index (0..2)
        int shape = 0;                    // 0: the falling piece, 1: NEXT
        int cell = 0;                     // the shape's cell index (centers[])
        float cx = 0.0f, cy = 0.0f;       // center, world units — follows the
                                          // cell; kept at its last value once
                                          // the shape is gone
        float natW = 0.0f, natH = 0.0f;   // natural size, world units (100%)
        bool flipX = false, flipY = false;  // random mirror
        float birth = 0.0f;               // s on the glow timeline (m_glowStart)
    };
    // Spawn one wave of sparkles into the ring pool (m_sparkles, `pool`
    // slots, cursor m_sparkleSpawned advanced per sparkle): one sparkle under
    // EACH cube of each live glow shape (the falling piece's / the NEXT
    // preview's per-cell centers), each with a random mask (0..2) and mirror,
    // tagged with the shape and cell it rides. A wave with no live cube
    // spawns nothing.
    void spawnSparkleWave(float t, size_t pool);
    // (Re)build one glow mask (g) from the shape's cells (grid coords; the
    // rebuild key — when the cells are unchanged the cached mask is kept):
    // the union of the per-cell glow boxes (res/brick-glowing.svg, bigger
    // than the cell, centers aligned), additively composited (kPlus) — the
    // overlapping glows merge into a maximum color, so the mask is white
    // inside the shape and yellow-to-transparent at its edges. The mask
    // texture spans the union of the glow boxes: (nx-1)*cw + boxW wide.
    // cw/ch are the cell sizes in world units, pxPerUnit the world-to-pixel
    // scale, box the glow box texture to composite (m_glowBoxImg for board
    // cells, m_glowBoxImgNext for the smaller NEXT preview cells — the halo
    // must scale with the cells it glows).
    void updateGlowMask(GlowShape& g, const std::vector<std::pair<int, int>>& cells,
                        float cw, float ch, float pxPerUnit, const SkImage* box);
    // Append the field background quad (contain-fit to the window, centered)
    // in world space. The window center maps to world (13,13) with
    // min(pw,ph)/26 px per world unit (the world CTM in render()), so the
    // screen-space image rectangle converts to world by dividing by that
    // scale.
    void drawField(std::vector<Quad>& v, uint32_t pw, uint32_t ph);

    // --- state ---------------------------------------------------------------
    bool ok = false;

#ifndef TETRIS_USE_LIBPURIST
    // The platform renderer (libgamewindow, ui/renderer.h): owns the
    // GrDirectContext and the render surface, implements the per-OS hooks
    // (init / resize / prepareView / present / sync / screenshot); obtained
    // from gamewindow::createRenderer() (one implementation per platform,
    // linked from the gamewindow library).
    std::unique_ptr<gamewindow::Renderer> m_plat;
#else
    // The libpurist Vulkan Skia overlay (owned by the contents-handler
    // adapter; this class keeps a reference): its GrDirectContext drives
    // texture creation, its scene surface is the screenshot source.
    sk_sp<GrDirectContext> m_gr;
    std::shared_ptr<purist::graphics::skia::SkiaOverlay> m_overlay;
#endif

    // The GrDirectContext the textures are created with: the platform
    // renderer's (libgamewindow) or the overlay's (libpurist).
    GrDirectContext* gr() const {
#ifdef TETRIS_USE_LIBPURIST
        return m_gr.get();
#else
        return m_plat->gr();
#endif
    }

    // Frame scene assembly: text/HUD (font atlas), the golden frames
    // (frame SVG texture), and the brick gems (per-color SVG textures —
    // locked cells, NEXT preview, falling piece); the passes use different
    // images.
    std::vector<Quad> m_quads;
    std::vector<Quad> m_frameQuads;
    std::vector<Quad> m_brickQuads;
    std::vector<Quad> m_nextQuads;
    std::vector<Quad> m_ghostQuads;
    std::vector<Quad> m_pieceQuads;
    // Font atlas (built at init, 128x72, the 5x7 glyphs + the white strip).
    sk_sp<SkImage> m_fontAtlas;
    // Field background (res/field.png), drawn under the scene; null when the
    // image could not be loaded.
    sk_sp<SkImage> m_fieldTex;
    uint32_t fieldW = 0, fieldH = 0;
    // The parsed brick/frame SVGs (loadBricks, once at init) and their
    // rasterized textures (rasterizeBricks, once at init at the fullscreen
    // reference size, mipmapped). m_brickImgs is indexed by piece color
    // (0..6); m_frameImg is the golden frame. Null when the SVGs could not
    // be loaded (the pieces then render as solid-color quads from the font
    // atlas, and the ghost as the dimmed gem).
    std::vector<sk_sp<SkSVGDOM>> m_svgDoms;
    sk_sp<SkSVGDOM> m_frameDom;
    std::vector<sk_sp<SkImage>> m_brickImgs;
    sk_sp<SkImage> m_frameImg;
    bool m_bricksOk = false;
    bool m_frameOk = false;
    // The golden digit font (res/digits.svg): every digit is a full-artboard
    // top-level layer holding the entire digit. loadDigits parses the DOM,
    // resolves each layer's id from the file text, and pre-renders the
    // digits ONCE (rasterizeDigits) into fixed 256x256 textures — the whole
    // artboard mapped onto the square, the per-channel tone curve
    // kDigitToneR/G/B baked in pixel-wise, uploaded with a mip chain and
    // sampled trilinearly. The textures are size-independent: a window
    // resize NEVER re-renders the digits' SVG (the old per-resize
    // rasterization was the slow path).
    // drawValue draws the values from these (m_digitQuads); a missing file
    // falls back to the dot-matrix font.
    sk_sp<SkSVGDOM> m_digitsDom;
    std::vector<std::string> m_digitLayerIds;  // per digit 0..9
    std::vector<sk_sp<SkImage>> m_digitImgs;
    bool m_digitsOk = false;
    std::vector<Quad> m_digitQuads;
    // The glow box (res/brick-glowing.svg, 300x300 viewBox — its gem matches
    // the 220x219 brick art, centered, with the blurred halo extending past
    // it): only the "Firebase 0" layer of the file is rasterized (renderNode),
    // into m_glowBoxImg at the fullscreen reference cell size (with a margin
    // so the blur tails are not clipped), and composited into the per-shape
    // glow masks. It stays a raster image on purpose: it is the COMPOSITION
    // source of the masks (updateGlowMask draws it into a raster surface),
    // never drawn on the GPU directly. Optional: a missing glow SVG only
    // drops the glow (the pieces render as before).
    sk_sp<SkSVGDOM> m_glowDom;
    sk_sp<SkImage> m_glowBoxImg;
    // The same glow box rasterized at the NEXT preview's cell size (smaller
    // than a board cell): the NEXT halo must be proportionally smaller than
    // the board's, so it gets its own box texture.
    sk_sp<SkImage> m_glowBoxImgNext;
    bool m_glowOk = false;
    // The sparklemasks: each "Firebase N" + "Sparkles N" layer pair
    // (N = 1..3) of res/brick-glowing.svg rasterized into ONE cached image
    // (same box mapping as m_glowBoxImg; pre-rendered once at init,
    // mipmapped — drawn directly on the GPU). The
    // pairs' content fills the box (centered), so a sparkle drawn centered on
    // a cube's center pops under that cube as-is. The popping sparkle effect
    // (below) draws them additively over the glow areas — the flame effect's
    // upgrade. The NEXT preview draws the same textures scaled down, so one
    // board-sized set serves both.
    std::vector<sk_sp<SkImage>> m_sparkleImgs;
    // The live sparkle instances: a ring pool of ceil(kSparkleLife /
    // kSparklePeriod) waves (4 with the defaults) of up to kMaxSparklePoints
    // sparkles each (32 slots with the defaults) — once the pool is full the
    // newest wave replaces the oldest.
    std::vector<Sparkle> m_sparkles;
    // Total sparkles spawned so far — the ring cursor (m_sparkleSpawned %
    // pool size), advanced per sparkle by spawnSparkleWave. NOT the pacing
    // counter (that is m_sparkleWaves: one wave advances the cursor by up to
    // kMaxSparklePoints).
    uint32_t m_sparkleSpawned = 0;
    // Waves spawned so far (the pacing counter: a wave is due whenever
    // floor(elapsed / kSparklePeriod) exceeds it).
    uint32_t m_sparkleWaves = 0;
    // The falling piece's and the NEXT preview's glow masks (updated in
    // buildScene, drawn in render() over the frames, under the gems).
    GlowShape m_glowPiece, m_glowNext;
    // The flicker's time base (set at init; the glow opacity is a function of
    // the elapsed time — see glowFlicker).
    std::chrono::steady_clock::time_point m_glowStart = std::chrono::steady_clock::now();

    // The world-to-pixel scale of the fullscreen reference (the primary
    // monitor's min dimension / 26), set by rasterizeBricks at init: every
    // SVG texture is pre-rendered for that scale (each dimension rounded up
    // to a power of two, uploaded with a mip chain), and the glow masks
    // compose at it too — so neither the textures nor the masks depend on
    // the window size, and a resize never re-renders anything.
    float m_refPxPerUnit = 0.0f;
};

}  // namespace tetris::frontend
