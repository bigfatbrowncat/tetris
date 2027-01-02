// ============================================================================
//  Renderer — the game's platform-agnostic Skia renderer.
//  ---------------------------------------------------------------------------
//  Immediate-mode drawing on a per-frame SkSurface (Ganesh): one canvas
//  clear, then the scene's Nodes (field artwork, brick gems, font-atlas
//  text/HUD) as textured drawImageRects — every Node binds a Sprite
//  (the prepared texture cache + timeline, sprite.h) and carries the
//  position/modifiers to draw it with. All drawing is derived from the
//  TetrisBackend::Snapshot — this class knows nothing about game rules.
//
//  This header (and frontend/renderer.cpp) owns everything that is identical
//  on every platform: the scene construction (board, pieces, HUD), the
//  sprite caches (font atlas, field artwork, the brick/frame SVG raster cache,
//  the digit textures, the glow/sparkle effects), the per-frame draw flow, and
//  the layout.
//
//  The platform side — the GrDirectContext for the platform's backend
//  (Vulkan / GL-on-ANGLE / Metal), the render surface (the offscreen image,
//  the ANGLE pbuffer, the CAMetalLayer drawable), the resize path, the frame
//  handover, the present sync — differs per UI library:
//
//  Linux/Windows (libpurist): the frontend IS the
//  libpurist contents handler — the Skia overlay owns the GrDirectContext
//  and the scene surface and hands this class the scene canvas per frame
//  (renderScene). On Linux the overlay is the Vulkan one (an offscreen scene
//  image exported as a dma-buf, blitted 1:1 by the GTK4 GL area); on Windows
//  the ANGLE-over-D3D11 one (a pbuffer over the WindowWin32 backend's scene
//  texture, blitted to the composition swap chain). endFrame/syncPresent are
//  no-ops (the Skia adapter flushes after drawIntoSurface returns); the
//  screenshot reads the overlay's scene surface back through Skia.
//
//  macOS (libpurist): threaded mode —
//  this class drives the libpurist Metal overlay (SkiaMetalOverlay)
//  directly: the frame flow is init (the overlay builds the Metal stack
//  over the CAMetalLayer the WindowCocoa backend installed on the MAIN
//  thread) -> resize -> prepare view (the next drawable, wrapped as the
//  render surface) -> scene build -> draw -> flush -> present (render),
//  endFrame (flush + presentFrame), syncPresent (the synchronous-resize
//  handshake — the frame's present moves to the UI thread, uiPresentFrame)
//  and the screenshot (the overlay's blit readback + writeBmp below).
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

#include "sprite.h"
#include "tetris_backend.h"
#include <include/gpu/ganesh/GrDirectContext.h>
namespace purist::graphics::skia { class SkiaOverlay; }  // full header in renderer.cpp

namespace tetris::frontend {

// A rectangle in field.png pixel coordinates (top-left origin, y down).
struct ImageRect { int x0, y0, x1, y1; };

// The per-frame layout in world space: the board rect (aligned with the
// "glass" of field.png, the dark-brick background) and the HUD value slots
// (the artwork's right-side SCORE / LEVEL / LINES panels and the NEXT
// preview area). Recomputed every frame from the window size, because the
// artwork is contain-fit + centered in the window and additionally frame-
// zoomed on low-res screens (see artworkView() in renderer.cpp).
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

    // Build the common textures on the libpurist overlay's GrDirectContext
    // (the overlay owns the context + the scene surface; this class keeps a
    // reference for the screenshot readback). Linux: the Vulkan overlay's
    // offscreen scene image; Windows: the ANGLE pbuffer; macOS: the Metal
    // overlay's init() runs FIRST (the game thread builds the command queue +
    // the GrDirectContext over the adopted CAMetalLayer's device — the
    // WindowCocoa backend installed the layer on the main thread before the
    // window was shown), the textures upload on that context.
    bool init(std::shared_ptr<purist::graphics::skia::SkiaOverlay> overlay);

    // Destroy resources and shut the GPU down.
    void shutdown();

    // Build the scene for this frame and draw it into `canvas` (does not end
    // the frame). Returns false when nothing was drawn (the frame's surface
    // is then whatever the previous frame left in it). Shared by every
    // platform: the libpurist frontend passes the overlay's scene canvas
    // (renderScene); macOS's render() (below) wraps it with the overlay's
    // drawable handling.
    bool renderScene(const TetrisBackend::Snapshot& s, uint32_t pixelW,
                     uint32_t pixelH, SkCanvas* canvas);

#ifdef __APPLE__
    // Build the scene and draw it on the Metal overlay's per-frame drawable
    // (the frame flow: resize -> prepare view -> scene build -> draw; the
    // frame is skipped — false — when the overlay's freeze gate drops it or
    // no drawable is available). macOS only: the other platforms present with
    // the frame callback (renderScene above).
    bool render(const TetrisBackend::Snapshot& s, uint32_t pixelW, uint32_t pixelH);
#endif

    // End the frame (submit the draws; then the platform's frame handover).
    // Linux/Windows (libpurist): a no-op — the Skia adapter
    // flushAndSubmits the context right after drawIntoSurface returns, and
    // the overlay presents the scene image as a dma-buf itself. macOS
    // (libpurist): flushAndSubmit + the overlay's presentFrame (the drawable
    // handover; on a synchronous resize frame the drawable is stashed for the
    // UI thread's uiPresentFrame instead).
    void endFrame();

    // Block until the frame submitted by the preceding endFrame() has been
    // presented to the native surface. Linux/Windows (libpurist): a no-op
    // (the dma-buf handover is synchronous inside the frame callback).
    // macOS (libpurist): the overlay's syncPresent (the synchronous-resize
    // handshake; otherwise an empty command buffer on the serial queue).
    void syncPresent();
#ifdef __APPLE__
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
#else
    // No-ops on Linux/Windows: the synchronous-resize path (a blocked UI
    // thread waiting for one presented frame) only exists on macOS — the
    // other platforms present with the frame.
    void setSyncResize(bool) {}
    void uiPresentFrame() {}
#endif

    // Ask for a screenshot: Linux/Windows (libpurist) the overlay's scene
    // surface is read back through Skia; macOS (libpurist) the Metal overlay
    // blits the frame's drawable into a buffer. Both write the BMP here
    // (frontend/renderer.cpp, writeBmp).
    void requestScreenShot(const char* path);

private:
    // Build the common textures on gr() (the overlay's context): every
    // sprite loads its own cache (the font atlas, the field artwork, the
    // brick/frame/glow SVG caches, the digit textures), then rasterizeBricks
    // pre-renders the SVG textures at the fullscreen reference size.
    bool initTextures();

    // --- scene construction (all from the Snapshot; defined in renderer.cpp)
    // Build the scene: the golden frames (around the locked cells + the ghost
    // shadow) go into m_frameNodes, the locked cells' gems into m_brickNodes,
    // the NEXT preview's gems into m_nextNodes and the falling piece's into
    // m_pieceNodes (both over the glow masks); HUD text and overlays into
    // m_nodes. Also maintains the glow sprites (m_glowPieceSprite /
    // m_glowNextSprite — the per-shape halo masks, GlowSprite::updateMask) and
    // their glow shapes (the world rects the masks map to).
    void buildScene(const Layout& L, const TetrisBackend::Snapshot& s, float grow);
    // The per-frame layout (board + HUD slots) in world space. The board is
    // the "glass" of field.png mapped through the artwork's contain-fit
    // screen rect into world; without the artwork, the old fixed layout.
    Layout computeLayout(uint32_t pw, uint32_t ph) const;
    // Append the field background node (contain-fit to the window, centered)
    // in world space.
    void drawField(std::vector<Node>& v, uint32_t pw, uint32_t ph);
    // Append the scene's text/HUD nodes (the font atlas glyphs) — the overlay
    // texts and the dot-matrix fallback values.
    void drawText(std::vector<Node>& v, float x, float y, const std::string& s,
                  const RGB& c, float cell = 1.0f);
    // Append one tetromino cell as a brick gem into dst: the brick SVG texture
    // of color index t (or a solid-color node from the font atlas when the
    // brick SVGs are missing), tinted by c. x0,y0 = cell
    // bottom-left, x1,y1 = top-right (world, y up).
    void drawBrickCell(std::vector<Node>& dst, float x0, float y0, float x1, float y1,
                        int t, const RGB& c, float grow = 0.0f);
    // Append one golden frame (res/brick-frame.svg) into dst over the cell
    // rect (x0,y0 = bottom-left, x1,y1 = top-right, world, y up), untinted
    // and NOT inflated (the frame edges must stay aligned with the cell
    // grid). A no-op when the frame texture is unavailable.
    void drawFrameCell(std::vector<Node>& dst, float x0, float y0, float x1, float y1);
    // Append the NEXT preview: the 4x4 box with bottom-left (bx,by) and cell
    // size `cell`, built from brick gems into m_nextNodes (drawn over the NEXT
    // glow mask; solid-color nodes from the font atlas when the brick SVGs
    // are missing).
    void drawNext(const TetrisBackend::Cell cells[4], float bx, float by,
                  float cell, float grow = 0.0f);
    // Append a numeric value in its panel slot: the golden digits of
    // res/digits.svg (into m_digitNodes), falling back to the dot-matrix font
    // (into v) when the font file is missing. All HUD values share the digit
    // height `fixedH` (world units, the LEVEL slot's size — buildScene passes
    // it), width-capped so long values shrink instead of overflowing, and are
    // centered on the slot — the artwork's painted value area — so the values
    // stay aligned with the background at any window size; dropFrac nudges the
    // value down (screen-down = -y) by that fraction of the drawn height.
    void drawValue(std::vector<Node>& v, const RectF& slot, int value, int maxDigits,
                   float fixedH, float dropFrac = 0.0f);
    void drawOverlay(std::vector<Node>& v, const Layout& L, const std::string& head,
                     const std::string& sub, float grow = 0.0f);
    // Rasterize the parsed SVG DOMs ONCE (at init) into textures sized for
    // the game window zoomed to the FULL SCREEN (the primary monitor's
    // size), each brick/frame dimension rounded UP to the next power of two
    // and uploaded with a mip chain: the textures are size-independent, so
    // no window resize ever re-renders an SVG. Also sets m_refPxPerUnit (the
    // same reference scale the glow masks compose at) and delegates the
    // rasterization to the brick/frame/glow/sparkle sprites. Called from
    // initTextures().
    void rasterizeBricks();
    // Spawn one wave of sparkles into the ring pool (m_sparkles, `pool`
    // slots, cursor m_sparkleSpawned advanced per sparkle): one sparkle under
    // EACH cube of each live glow shape (the falling piece's / the NEXT preview's
    // per-cell centers), each with a random mask (0..2) and mirror, tagged with
    // the shape and cell it rides. A wave with no live cube
    // spawns nothing. The sparkle's scale/opacity animation is the
    // SparkleSprite's timeline (frameAt) — this only places the spawn data.
    void spawnSparkleWave(float t, size_t pool);

    // --- the visual piece slide (cosmetic; the model teleports) ---------
    // Advance the falling piece's slide animation for this frame: classify
    // the piece's motion against the previous frame's memory (m_prevPiece /
    // m_prevGrid) — a pure translation (gravity step, horizontal move, soft
    // drop) starts/rebases m_slide; a lock (the grid changed under a live piece:
    // gravity lock or hard drop) starts m_lockSlide, the piece that just
    // locked keeps sliding from its last cells to the landing cells (the
    // drop distance on the PRE-lock grid); a spawn, a restart, a rotation or
    // a game over snaps. Leaves the falling piece's current visual offset in
    // m_slideOffX / m_slideOffY (cells: x right, y up — world axes) for buildScene.
    void updatePieceSlide(const TetrisBackend::Snapshot& s, float t);
    // How many rows the piece at `cells` (board coords, y down) drops on
    // `grid` (row-major H*W, y*W + x) — the landing distance of a lock slide
    // (the grid is the PRE-lock one: the piece's own cells were empty there).
    static int dropDistance(const int cells[4][2], const std::vector<int>& grid);

    // --- state ---------------------------------------------------------------
    bool ok = false;

    // The libpurist Vulkan Skia overlay (owned by the contents-handler
    // adapter; this class keeps a reference): its GrDirectContext drives
    // texture creation, its scene surface is the screenshot source.
    sk_sp<GrDirectContext> m_gr;
    std::shared_ptr<purist::graphics::skia::SkiaOverlay> m_overlay;

    // The GrDirectContext the textures are created with: the overlay's.
    GrDirectContext* gr() const { return m_gr.get(); }

    // Frame scene assembly: one Node vector per draw pass (the passes use
    // different sprites/images — the draw order is the order renderScene
    // touches them). Text/HUD (font atlas), the golden frames (frame SVG
    // texture), the brick gems (per-color SVG textures — locked cells,
    // NEXT preview, falling piece) and the golden HUD digits.
    std::vector<Node> m_nodes;
    std::vector<Node> m_frameNodes;
    std::vector<Node> m_brickNodes;
    std::vector<Node> m_nextNodes;
    std::vector<Node> m_ghostNodes;
    std::vector<Node> m_pieceNodes;
    std::vector<Node> m_digitNodes;
    // The sprite caches (loaded once at init, released on shutdown): the
    // font atlas, the field artwork, the brick gems, the golden frame, the
    // golden digits, the two glow halos (the falling piece's board-sized box
    // and the NEXT preview's smaller one) and the three sparklemasks.
    FontAtlasSprite m_fontSprite;
    FieldSprite m_fieldSprite;
    BrickSprite m_brickSprite;
    FrameSprite m_frameSprite;
    DigitSprite m_digitSprite;
    GlowSprite m_glowPieceSprite, m_glowNextSprite;
    SparkleSprite m_sparkleSprite;

    // One glowing shape (the falling piece / the NEXT preview): the world
    // rect (y up) the shape's glow mask maps to (the cells' bbox inflated by
    // the glow box's overhang past the cells) and the shape's metadata. The
    // mask itself (and its cell rebuild key) lives in the shape's GlowSprite.
    // valid = there is something to draw this frame (the piece exists and
    // has in-bounds cells / the NEXT preview has cells).
    struct GlowShape {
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
    // every frame), for kSparkleLife seconds (the scale/opacity animation is the
    // SparkleSprite's timeline). Once the shape is gone (the piece locked) the
    // sparkle keeps its last spot and finishes its life there.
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
    // The falling piece's and the NEXT preview's glow shapes (updated in
    // buildScene, drawn in renderScene's glow pass over the frames, under
    // the gems — the halos themselves live in the glow sprites).
    GlowShape m_glowPiece, m_glowNext;
    // The flicker's time base (set at init; the glow opacity is a function of
    // the elapsed time — see GlowSprite::frameAt). The slide animations share
    // the same clock (t = seconds since m_glowStart).
    std::chrono::steady_clock::time_point m_glowStart = std::chrono::steady_clock::now();

    // --- the visual piece slide (cosmetic; see updatePieceSlide) --------
    // One eased slide (ease-in-out, smoothstep) of the falling piece's gems:
    // the visual offset starts at (fromX, fromY) — CELLS, world axes (x right,
    // y up) — and eases to 0 (the logical position) over dur seconds (a sixth
    // of the gravity interval — see slideDuration in renderer.cpp). A slide
    // that starts while another one runs rebases from the current visual
    // offset, so chained steps (held-key repeats, fast gravity) glide
    // continuously instead of snapping back to the start.
    struct PieceSlide {
        bool active = false;
        float fromX = 0.0f, fromY = 0.0f;  // offset at the slide's start (cells)
        float t0 = 0.0f;                  // start time (s on the glow clock)
        float dur = 0.0f;                 // duration (s)
    };
    PieceSlide m_slide;
    // The just-locked piece's landing slide (gravity lock / hard drop): the
    // piece is gone from the snapshot (the grid draws its cells now), but it
    // keeps drawing as it slides — ease-in-out, the same duration — from its
    // last cells (board coords, y down) down `dist` rows to the landing.
    struct LockSlide {
        bool active = false;
        int type = 0;
        int cells[4][2];  // the piece's last board cells (x, y — y down)
        int dist = 0;     // rows to the landing spot
        float t0 = 0.0f, dur = 0.0f;
    };
    LockSlide m_lockSlide;
    // The falling piece's current visual offset for this frame (cells, world
    // axes: x right, y up) — buildScene applies it to the piece's gems, its
    // glow rect/centers (the sparkles ride along); 0 when nothing slides.
    float m_slideOffX = 0.0f, m_slideOffY = 0.0f;
    // The previous frame's memory for the slide detection: the piece's cells
    // (board coords) + color, the grid (row-major H*W, y*W + x), the score and
    // whether a piece was alive.
    bool m_havePrevScene = false;
    bool m_prevPieceAlive = false;
    int m_prevPiece[4][2] = {{0, 0}, {0, 0}, {0, 0}, {0, 0}};
    int m_prevPieceColor = -1;
    std::vector<int> m_prevGrid;
    long m_prevScore = 0;

    // The world-to-pixel scale of the fullscreen reference (the primary
    // monitor's min dimension / 26), set by rasterizeBricks at init: every
    // SVG texture is pre-rendered for that scale (each dimension rounded up
    // to a power of two, uploaded with a mip chain), and the glow masks compose
    // at it too — so neither the textures nor the masks depend on the window
    // size, and a resize never re-renders anything.
    float m_refPxPerUnit = 0.0f;
};

}  // namespace tetris::frontend