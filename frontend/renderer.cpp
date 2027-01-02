// Renderer implementation (Skia): the game's platform-agnostic renderer — the
// scene construction and the per-frame draw flow. All drawing is immediate-
// mode on a per-frame SkSurface (Ganesh): one canvas clear, then the scene's
// Nodes (each binding a Sprite — its texture cache and timeline — with its world
// position and modifiers) as textured drawImageRects. The platform-specific
// parts (the GrDirectContext for the platform's backend, the render surface, the
// resize path, the frame handover, the present sync) live in the UI library:
//   Linux (libpurist): the Vulkan Skia overlay owns the context + the
//       offscreen scene image (dma-buf export, blitted by the GTK4 GL area);
//       the frontend hands this class the scene canvas per frame
//       (renderScene) — endFrame/syncPresent are no-ops, the screenshot
//       reads the overlay's scene surface back (writeBmp below).
//   Windows (libpurist): the ANGLE-over-D3D11 overlay owns the context +
//       the pbuffer scene texture (blitted to the composition swap chain);
//       the frontend hands this class the scene canvas per frame
//       (renderScene) — endFrame/syncPresent are no-ops.
//   macOS   (libpurist, SkiaMetalOverlay): this class drives the Metal
//       overlay directly (render: resize -> prepareView -> the drawable's
//       surface; endFrame: flush + presentFrame; the screenshot: the
//       overlay's blit readback + writeBmp below).
#include "renderer.h"

#include <SkCanvas.h>
#include <SkColor.h>
#include <SkColorType.h>
#include <SkImage.h>
#include <SkImageInfo.h>
#include <SkMatrix.h>
#include <SkPixmap.h>
#include <SkSurface.h>
#include <purist/graphics/skia/SkiaOverlay.h>
#include <utility>  // std::swap (the screenshot readback)
#ifdef __APPLE__
// The Metal overlay (the frontend's Renderer drives it directly on macOS:
// the frame flow, the synchronous-resize handshake, the screenshot readback).
#include <purist/graphics/skia/SkiaMetalOverlay.h>
#endif

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <string>
#include <vector>

#if defined(__linux__)
#include <unistd.h>
#elif defined(__APPLE__)
#include <mach-o/dyld.h>
#include <cstdlib>
#elif defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX  // keep windows.h from defining min/max macros (std::min below)
#endif
#include <windows.h>
#endif

namespace tetris::frontend {

namespace {

constexpr int W = TetrisBackend::kCols;
constexpr int H = TetrisBackend::kRows;
constexpr int EMPTY = -1;

const RGB kColor[7] = {
    {0.20f, 0.90f, 1.00f},  // I cyan
    {1.00f, 0.95f, 0.20f},  // O yellow
    {0.85f, 0.30f, 1.00f},  // T purple
    {0.30f, 1.00f, 0.40f},  // S green
    {1.00f, 0.35f, 0.35f},  // Z red
    {0.30f, 0.40f, 1.00f},  // J blue
    {1.00f, 0.60f, 0.25f},  // L orange
};
const RGB kColorDim[7] = {
    {0.10f, 0.45f, 0.50f},
    {0.50f, 0.48f, 0.10f},
    {0.42f, 0.15f, 0.50f},
    {0.15f, 0.50f, 0.20f},
    {0.50f, 0.17f, 0.17f},
    {0.15f, 0.20f, 0.50f},
    {0.50f, 0.30f, 0.12f},
};
const RGB kWhite      {1.00f, 1.00f, 1.00f};
const RGB kValue      {0.98f, 0.80f, 0.40f};  // gold (the artwork's value style)
const RGB kOverlayDim {0.05f, 0.05f, 0.07f};
const RGB kOverlayHead{1.00f, 0.30f, 0.30f};
const RGB kOverlaySub {0.75f, 0.78f, 0.85f};

// Per-side screen-space inflation of solid (opaque, white-strip-textured)
// quads, in pixels: adjacent solid quads overlap by 2*kSolidGrowPx. Closes
// the 1px rasterization crack that opens when a shared edge lands exactly on
// a pixel row/column CENTER: there the rasterizer's edge function is pure
// float noise (signal ~1e-4 px^2 vs rounding ~0.01 px^2), so that pixel row
// is only partly covered and whatever is behind (the light border ring) shows
// through as a "white" horizontal/vertical line — at certain window sizes
// only (e.g. the mid-board row when the client height is odd; every other
// row when the px/unit scale is x.5). At a pixel BOUNDARY the tiling is exact
// and no crack opens. The overlap puts the seam pixel ~kSolidGrowPx strictly
// inside both quads, far beyond the noise; text quads are NOT inflated (the
// atlas alpha must stay aligned to the glyph).
constexpr float kSolidGrowPx = 0.75f;

// World layout. y grows up; the window center maps to world (13,13) with
// min(pw,ph)/26 px per world unit (the world CTM in render()).
const float WORLD_X0 = 0.0f, WORLD_Y0 = 0.0f, WORLD_X1 = 26.0f, WORLD_Y1 = 26.0f;

// field.png (the UI artwork) in image pixels (top-left origin, y down).
// The board aligns with the "glass" — the dark-brick background — and the
// HUD values sit in the artwork's right-side panels, so all rects are
// measured in the image (full-res pixel analysis).
constexpr uint32_t FIELD_W = 3300, FIELD_H = 3000;
const ImageRect kGlass     {1052,  282,  2305,  2634};  // dark-brick background
// The HUD value areas, measured from the artwork: horizontally centered on
// the panel's topaz stones (center x 2835), vertically the space the value
// digits sit in — from the label's bottom (the SCORE plate: its divider
// line) to the top of the topaz ornament below the plate.
const ImageRect kScoreSlot {2505,  740,  3165,  947};   // SCORE value area
const ImageRect kLevelSlot {2505,  1214, 3165,  1384};  // LEVEL value area
const ImageRect kLinesSlot {2505,  1611, 3165,  1774};  // LINES value area
const ImageRect kNextSlot  {2590,  2140, 3155,  2495};  // NEXT preview area

// The golden digit layout fractions (the digit TEXTURES live in DigitSprite;
// these are the on-screen sizing rules of the HUD values).
constexpr float kDigitHFrac = 0.66f;
// SCORE and LINES draw their digits 10% larger than the LEVEL size.
constexpr float kDigitBigFrac = 1.10f;
// SCORE and LINES sit 1/20 of a digit height lower in their slot.
constexpr float kDigitDropFrac = 0.05f;
constexpr float kDigitWFrac = 0.95f;

// The popping sparklemask effect (the flame glow's upgrade): every
// kSparklePeriod seconds a wave of sparkles pops up — one under EACH cube of
// each live glow shape (the falling piece's and the NEXT preview's cubes),
// each a random cached sparklemask, randomly mirrored, living for kSparkleLife
// seconds (the scale/opacity curves are the SparkleSprite's timeline). Each
// sparkle rides its cube: its center is refreshed from the shape's per-cell
// centers every frame, so it moves with the piece (falls, slides, rotates) and
// finishes its life in place once the shape is gone. The pool holds
// ceil(kSparkleLife / kSparklePeriod) waves (4 with the defaults) of up to
// kMaxSparklePoints sparkles each, so once it is full the newest wave
// replaces the oldest.
constexpr float kSparklePeriod   = 0.1f;   // s between waves
constexpr float kSparkleLife     = 0.4f;  // s per sparkle

// The emission points of one wave: the falling piece's 4 cubes plus the NEXT
// preview's 4 (the maximum — a shape's glow may be missing, then the wave is
// smaller).
constexpr size_t kMaxSparklePoints = 8;

// The falling piece's visual slide (cosmetic — the model teleports the piece):
// the slide lasts a SIXTH of the gravity interval (the per-row fall time at
// the level — TetrisBackend::gravityIntervalMs), so the piece slides for 1/6 of
// the time and rests on its grid spot for the other 5/6 between gravity
// steps. The floor keeps the slide visible (~1.5 frames) at the fastest levels,
// where a sixth of the interval would be sub-frame. Easing: ease-in-out
// (smoothstep) — see easeInOut below.
constexpr float kSlideFrac = 1.0f / 6.0f;
constexpr float kSlideMinSec = 0.025f;

// The ease-in-out curve (smoothstep): p clamped to [0,1], eased 3p² - 2p³.
float easeInOut(float p) {
    p = std::clamp(p, 0.0f, 1.0f);
    return p * p * (3.0f - 2.0f * p);
}

// The slide duration (s) at a level: a sixth of the per-row fall time, floored
// by kSlideMinSec (see kSlideFrac).
float slideDuration(int level) {
    const float rowSec = (float)TetrisBackend::gravityIntervalMs(level) * 0.001f;
    return std::max(rowSec * kSlideFrac, kSlideMinSec);
}

// The sparkle effect's randomness (which mask pops under each cube, its
// mirror).
std::mt19937& sparkleRng() {
    static std::mt19937 rng{std::random_device{}()};
    return rng;
}

// Round v UP to the next power of two — the pre-rendered texture sizes.
// Rounding up (not to the nearest) guarantees the texture is never smaller
// than the fullscreen reference it was rasterized for: no window size ever
// MAGNIFIES it (smaller windows sample the reduced mip levels instead), and
// a power of two keeps the mip chain exact.
int po2Up(float v) {
    int n = 1;
    while ((float)n < v) n <<= 1;
    return n;
}

// The primary monitor's pixel size — the window's size when "zoomed to the
// full screen", the reference every SVG texture is pre-rendered for
// (rasterizeBricks). The process is per-monitor DPI aware (see win32's
// window.cpp), so the metrics are physical pixels. Fallback (other
// platforms / headless): 1920x1080.
void fullscreenSize(uint32_t& w, uint32_t& h) {
    w = 0; h = 0;
#if defined(_WIN32)
    w = (uint32_t)GetSystemMetrics(SM_CXSCREEN);
    h = (uint32_t)GetSystemMetrics(SM_CYSCREEN);
#endif
    if (w == 0 || h == 0) { w = 1920; h = 1080; }
}

// ----------------------------------------------------------------------------
//  Smart zoom for low-resolution screens (the "frame zoom").
//  ---------------------------------------------------------------------------
//  The field artwork is placed in two steps:
//
//    Step 1 — contain-fit: the artwork is scaled to fit the window and
//    centered (the historical behaviour). On a landscape window the artwork
//    exactly fills the window height, so the decorative frame bands (the
//    strips above and below the playfield "glass") sit flush against the top
//    and bottom screen edges.
//
//    Step 2 — the frame zoom: on a SHORT window the whole picture is zoomed
//    in additionally, so the playfield (and with it the blocks) grows at the
//    expense of the frame bands, which are pure decoration. How much is
//    cropped is a function of the window height alone (frameCropFraction
//    below): nothing at 720px and above, an ever-larger fraction below 720px,
//    half of each band at 480px (the RG353M's panel height).
//
//  The frame bands are NOT hardcoded anywhere: their heights are measured at
//  runtime from the layout itself (frameBands() — the distance from the top
//  of the artwork to the top of the glass, and from the bottom of the glass
//  to the bottom of the artwork), so the zoom keeps its meaning — "crop this
//  fraction of the decorative frame" — even if the artwork's layout changes.
// ----------------------------------------------------------------------------

// The artwork's decorative frame bands, in artwork pixels (y down), measured
// from the layout at runtime: the top band is the distance from the top edge
// of the artwork to the top of the playfield glass (kGlass.y0), the bottom
// band from the bottom of the glass to the bottom edge of the artwork
// (FIELD_H - kGlass.y1). On a landscape window these are exactly the
// on-screen "top frame height" / "bottom frame height" (screen edge to the
// top / bottom line of the boxes), scaled by the fit scale. Nothing here is
// hardcoded: if the artwork's layout ever changes, the bands — and therefore
// the zoom — follow automatically.
struct FrameBands { float top, bottom; };

FrameBands frameBands() {
    return { (float)kGlass.y0, (float)(FIELD_H - kGlass.y1) };
}

// ----------------------------------------------------------------------------
//  The frame-zoom interpolation: how much of each decorative frame band (the
//  strips above and below the playfield glass) is pushed off-screen, as a
//  fraction of the band's own height, for a given window height.
//
//  Why it works like this:
//    * The bands are pure decoration — everything gameplay-relevant (the
//      board, the HUD) lives inside or beside the glass. On a tall screen
//      there is room to show the whole artwork, so nothing is cropped
//      (factor 0). On a short screen the same artwork would shrink the
//      playfield to a useless size, so the bands are sacrificed to zoom the
//      blocks up.
//    * Policy (piecewise-linear, so the transition has no visible jump):
//        window height >= 720px -> 0.0   (the full frame stays visible)
//        window height == 480px -> 0.5   (half of the top band AND half of
//                                         the bottom band fall off-screen)
//        in between             -> linear interpolation of the two.
//    * 0.5 is the ceiling: the crop is always a fraction OF EACH BAND, never
//      of the whole frame, so the playfield glass stays fully visible at any
//      crop — at 0.5 each band still shows half of its decoration. Cropping
//      further would eat into the playfield, which the zoom must never do.
//    * The heights 720/480 are screen-size policy (the fullscreen reference
//      and the RG353M panel), NOT artwork geometry; the band heights they are
//      applied to come from the layout at runtime (frameBands()), so this
//      function stays valid for any artwork.
// ----------------------------------------------------------------------------
float frameCropFraction(float ph) {
    constexpr float kFullFramePx = 720.0f;  // >= this: no crop at all
    constexpr float kHalfFramePx = 480.0f;  // <= this: half of each band cropped
    constexpr float kMaxCrop     = 0.5f;    // never crop more than half a band
    if (ph >= kFullFramePx) return 0.0f;
    if (ph <= kHalfFramePx) return kMaxCrop;
    return kMaxCrop * (kFullFramePx - ph) / (kFullFramePx - kHalfFramePx);
}

// The artwork's final screen rect: the result of step 1 (contain-fit) + step
// 2 (the frame zoom). `scale` is the uniform screen-pixels-per-artwork-pixel
// scale; (left, top) is where artwork pixel (0,0) lands. At crop = 0 this is
// exactly the plain contain-fit (the historical layout); the zoom only ever
// grows `scale` and pushes the outer frame rows off-screen.
struct ArtworkView { float scale, left, top; };

ArtworkView artworkView(uint32_t pw, uint32_t ph) {
    const float pwf = (float)pw, phf = (float)ph;

    // Step 1 — contain-fit + centered (the historical layout): the artwork
    // fills the window's larger dimension and is centered in the other.
    const float imgAspect = (float)FIELD_W / (float)FIELD_H;
    const float winAspect = pwf / phf;
    float dw, dh;
    if (winAspect > imgAspect) { dh = phf; dw = phf * imgAspect; }
    else                       { dw = pwf; dh = pwf / imgAspect; }
    const float fit = dw / (float)FIELD_W;  // px per artwork px (== dh/FIELD_H)

    // Step 2 — the frame zoom. The visible artwork rows are the window
    // [crop*topBand, FIELD_H - crop*bottomBand]: each band loses its own
    // crop fraction (frameCropFraction), measured in the band's own pixels,
    // so the glass is never touched whatever the layout is.
    const FrameBands bands = frameBands();
    const float crop = frameCropFraction(phf);
    const float visH = (float)FIELD_H - crop * (bands.top + bands.bottom);
    // The zoom factor: the screen must now show visH artwork rows over the
    // window height, so the scale grows by FIELD_H/visH over the fit scale.
    const float scale = fit * (float)FIELD_H / visH;

    // Horizontal: unchanged — the zoomed artwork stays horizontally centered.
    const float left = (pwf - (float)FIELD_W * scale) * 0.5f;

    // Vertical: the visible window's CENTER maps to the screen center. The
    // window center is FIELD_H/2 + crop*(top-bottom)/2: the last term is the
    // vertical shift that keeps each band cropped by the SAME fraction. The
    // two bands have different heights (the top one is the shorter one), so
    // a plain symmetric zoom about the artwork center would push a smaller
    // fraction of the taller band off-screen; this shift compensates, so
    // e.g. at crop = 0.5 both bands lose exactly half of their own height.
    // (In windows MORE PORTRAIT than the artwork the fit is width-limited
    // and letterboxed — the bands no longer sit at the screen edges, and the
    // same formula degrades gracefully: the crop relaxes toward zero while
    // the playfield stays fully visible.)
    const float winCenter = (float)FIELD_H * 0.5f
                         + crop * (bands.top - bands.bottom) * 0.5f;
    const float top = phf * 0.5f - winCenter * scale;
    return { scale, left, top };
}

// Append a Node at the world rect (x0,y0)-(x1,y1) (y up; y0 = bottom, y1 = top)
// tinted by `c`. grow (world units, per side) inflates the bounds so adjacent
// solid quads overlap by 2*grow in screen space — see kSolidGrowPx. Only pass it
// for solid quads (the uniform white strip makes the stretch invisible).
void addNode(std::vector<Node>& v, const Sprite& sprite, int variant,
             float x0, float y0, float x1, float y1, const RGB& c, float grow = 0.0f) {
    v.push_back(Node(sprite, variant,
                      RectF{x0 - grow, y0 - grow, x1 + grow, y1 + grow}, c));
}

}  // namespace

Renderer::Renderer() {}
Renderer::~Renderer() {}

bool Renderer::init(std::shared_ptr<purist::graphics::skia::SkiaOverlay> overlay) {
    // The overlay (owned by the contents-handler adapter) owns the GPU
    // stack + the GrDirectContext; keep a reference (the scene surface is
    // the screenshot source) and build the textures on its context.
    m_overlay = std::move(overlay);
    if (!m_overlay) return false;
#ifdef __APPLE__
    // macOS: the Metal stack (the command queue + the GrDirectContext over
    // the adopted CAMetalLayer's device) is built HERE, on the game thread —
    // the WindowCocoa backend installed the layer on the MAIN thread before
    // the window was shown and adopted the overlay's handles through
    // setNativeGraphicsContext (the overlay only picks the layer up here, it
    // never creates or installs it). init() returns false (never throws)
    // when the adopted handles are missing or the stack fails to build.
    purist::graphics::skia::SkiaMetalOverlay* mo = m_overlay->asMetalOverlay();
    if (!mo || !mo->init()) {
        fprintf(stderr, "[tetris] metal overlay init failed\n");
        return false;
    }
#endif
    m_gr = m_overlay->getSkiaContext();
    if (!m_gr) return false;
    return initTextures();
}

// The common texture setup: every sprite loads its own cache (the font
// atlas, the field artwork, the brick/frame/glow SVG caches), then
// rasterizeBricks pre-renders the SVG textures at the fullscreen reference
// size and the digit sprite pre-renders the golden digits — all uploaded
// through gr() (the overlay's context).
bool Renderer::initTextures() {
    // Font atlas: build the 128x72 RGBA8 (white glyphs + white strip) and
    // upload it as a raster SkImage.
    if (!m_fontSprite.load()) {
        fprintf(stderr, "[tetris] font atlas creation failed\n");
        return false;
    }

    m_fieldSprite.load(gr());
    m_brickSprite.load();
    m_frameSprite.load();
    // The glow SVG is parsed ONCE (owned by the piece sprite) and borrowed by
    // the NEXT sprite and the sparklemasks (the same file holds both).
    if (m_glowPieceSprite.load()) {
        m_glowNextSprite.load(&m_glowPieceSprite);
        m_sparkleSprite.load(&m_glowPieceSprite);
    }
    fprintf(stderr, "[tetris] parsed 7 brick svgs + frame svg + glow svg: %s\n",
            m_frameSprite.ok() ? "ok" : "frame missing");
    // Pre-render every SVG texture ONCE, sized for the window zoomed to the
    // full screen (power-of-two dimensions, mipmapped): no resize ever
    // re-renders an SVG again. Also sets m_refPxPerUnit — the scale the glow
    // masks compose at (buildScene), keeping them size-independent too.
    rasterizeBricks();
    m_digitSprite.load(gr());
    ok = true;
    return true;
}

void Renderer::shutdown() {
    if (!ok) return;
    // Release every GPU-backed image first: each one holds a reference to the
    // GrDirectContext's image context, and unref'ing the last one destroys the
    // context — whose destructor flushes and submits outstanding GPU work on
    // the platform device. If any image outlived the platform's shutdown
    // (which destroys the VkDevice/VkInstance), that final unref in ~Renderer
    // would submit on a dead device and crash. Releasing them here keeps the
    // context (and the device) alive through the whole teardown.
    m_glowPieceSprite.release();
    m_glowNextSprite.release();
    m_fontSprite.release();
    m_fieldSprite.release();
    m_brickSprite.release();
    m_frameSprite.release();
    m_digitSprite.release();
    m_sparkleSprite.release();
    // The overlay (and with it the GrDirectContext + the GPU stack) is
    // owned by the libpurist contents-handler adapter, which outlives this
    // call: drop this class's references now, while everything is still
    // alive. main() calls shutdown() right after the event loop returns,
    // before the adapter is destroyed. The CONTEXT reference matters most:
    // ~GrDirectContext flushes and submits the outstanding GPU work on the
    // platform device — if the last reference died only in ~Renderer (after
    // the adapter had destroyed the overlay's VkDevice), that final submit
    // would run on a dead device and crash (ANV segfault at exit). Dropping
    // it here — and the overlay reference after it — keeps every context
    // destruction inside the overlay's own shutdown, where the device is
    // still alive.
#ifdef __APPLE__
    // macOS: the overlay's shutdown FIRST — it releases the render surface
    // and its GrDirectContext reference (the surface holds backend views
    // into the context's resources; the context's destructor flushes the
    // outstanding GPU work while the device is still alive) and releases the
    // adopted device/view retains (the WindowCocoa contract: this runs on
    // the game thread, BEFORE main() destroys the display backend). Our own
    // context reference drops below — its flush runs while the device is
    // still alive.
    if (m_overlay) m_overlay->asMetalOverlay()->shutdown();
#endif
    m_gr.reset();
    m_overlay.reset();
    ok = false;
}

#ifdef __APPLE__
bool Renderer::render(const TetrisBackend::Snapshot& s, uint32_t pw, uint32_t ph) {
    if (!ok || pw == 0 || ph == 0) return false;
    // The Metal overlay drives the frame through a fixed order: resize (the
    // overlay tracks the size itself — contentsScale + drawableSize in
    // device pixels) -> prepareView (the freeze gate + the next drawable
    // wrapped as the render surface) -> the scene into the drawable's
    // canvas. When no drawable is available (the freeze gate drops the
    // free-running frame during a full-screen transition, or the triple-
    // buffered pool is starved) the surface stays null: the frame is skipped
    // — the last presented frame stays on screen.
    purist::graphics::skia::SkiaMetalOverlay* o =
        m_overlay ? m_overlay->asMetalOverlay() : nullptr;
    if (!o) return false;
    o->resize(pw, ph);
    o->prepareView();
    const sk_sp<SkSurface> surface = o->getSkiaSurface();
    if (!surface) return false;
    return renderScene(s, pw, ph, surface->getCanvas());
}

// The synchronous-resize handshake (the header's macOS branch): forwarded to
// the Metal overlay, which owns it (the frame's present moves to the UI
// thread — uiPresentFrame — so it commits inside the resize CATransaction).
void Renderer::setSyncResize(bool sync) {
    if (m_overlay) m_overlay->asMetalOverlay()->setSyncResize(sync);
}

void Renderer::uiPresentFrame() {
    if (m_overlay) m_overlay->asMetalOverlay()->uiPresentFrame();
}
#endif

// Build the scene for this frame and draw it into `canvas` (the world CTM is
// set up here). macOS's render() above wraps this with the overlay's resize +
// drawable handling; the libpurist frontend passes the overlay's scene canvas
// (the overlay re-creates it on resize, so there is nothing to resize here).
bool Renderer::renderScene(const TetrisBackend::Snapshot& s, uint32_t pw,
                            uint32_t ph, SkCanvas* canvas) {
    if (!ok || pw == 0 || ph == 0 || !canvas) return false;
    // A resize only changes the SAMPLING scale of the scene: every SVG
    // texture was pre-rendered once at init for the fullscreen reference
    // size (rasterizeBricks, mipmapped) and the glow masks compose at the
    // same reference scale — so there is nothing to refresh here. (The old
    // per-resize re-rasterization stalled drag-resizes for 15-45 ms per
    // step, and the stretched textures artifacted when the window grew.)
    const Layout L = computeLayout(pw, ph);
    m_nodes.clear();
    m_frameNodes.clear();
    m_brickNodes.clear();
    m_nextNodes.clear();
    m_ghostNodes.clear();
    m_pieceNodes.clear();
    m_digitNodes.clear();
    // Per-side inflation for the solid/brick quads (world units). The scene
    // spans min(pw,ph) pixels over 26 world units (the world CTM below), so
    // kSolidGrowPx of screen space is kSolidGrowPx/scale world units.
    const float scale = (float)(pw < ph ? pw : ph) / 26.0f;
    const float grow = scale > 0.0f ? kSolidGrowPx / scale : 0.0f;
    buildScene(L, s, grow);

    // Clear to the background (the same 0x101018 as the window bg / GTK CSS).
    canvas->drawColor(SkColorSetARGB(0xFF, 0x10, 0x10, 0x18), SkBlendMode::kSrc);

    // World CTM: the window center maps to world (13,13) with min(pw,ph)/26
    // px per world unit. World y grows up while Skia's canvas y grows down,
    // so this maps the scene into the canvas vertically mirrored: the game
    // hands libpurist its raw world orientation, and the mirror compensation
    // is owned by libpurist (DisplayContentsHandlerForSkia::drawIntoBuffer),
    // which orients the canvas per presentation platform. This is the Skia
    // equivalent of the old ortho projection.
    SkMatrix world;
    world.setTranslate((float)pw * 0.5f, (float)ph * 0.5f);
    world.preScale(scale, scale);
    world.preTranslate(-13.0f, -13.0f);
    canvas->save();
    canvas->concat(world);

    bool submitted = false;
    // 1) Field background first (it is below everything). The field sprite
    //    samples trilinearly (its texture's mip chain) with the kFast constraint.
    if (m_fieldSprite.loaded()) {
        std::vector<Node> fv;
        drawField(fv, pw, ph);
        for (const Node& q : fv) q.draw(canvas);
        submitted = true;
    }
    // 2) The golden frames around the fallen bricks — behind ALL bricks.
    if (m_frameSprite.ok() && !m_frameNodes.empty()) {
        for (const Node& q : m_frameNodes) q.draw(canvas);
        submitted = true;
    }
    // 3) Brick gems: the locked cells (the NEXT preview's gems are drawn
    //    over the NEXT glow, in its own pass below).
    if (m_brickSprite.ok() && !m_brickNodes.empty()) {
        for (const Node& q : m_brickNodes) q.draw(canvas);
        submitted = true;
    }
    // 4) The ghost's golden frame (the shadow): where the shadow was painted —
    //    over the fallen stack, under the falling piece, which overlaps the
    //    frame it is about to land on. The shadow does not glow.
    if (m_frameSprite.ok() && !m_ghostNodes.empty()) {
        for (const Node& q : m_ghostNodes) q.draw(canvas);
        submitted = true;
    }
    // 5) The glow masks (the falling piece's and the NEXT preview's halo,
    //    composited from the glow boxes by the glow sprites): above the frames,
    //    below the bricks. Each mask is ONE constant layer — it never slides —
    //    additively blended (the sprite's blend mode), its brightness flickering
    //    like fire every frame (the GlowSprite's timeline — a sum of incommensurate
    //    sines, so the brightness wanders smoothly and never repeats), scaled by
    //    the sprite's brightness factor. The glow disappears with the piece: the
    //    locked cells carry frames, never glow; the ghost shadow carries a
    //    frame, never glow. After the glow, the popping sparkles draw additively
    //    in the same pass, at the spots they spawned in.
    if (m_glowPieceSprite.ok()) {
        const float t = std::chrono::duration<float>(
            std::chrono::steady_clock::now() - m_glowStart).count();
        GlowShape* shapes[2] = { &m_glowPiece, &m_glowNext };
        GlowSprite* sprites[2] = { &m_glowPieceSprite, &m_glowNextSprite };
        for (int i = 0; i < 2; i++) {
            if (!shapes[i]->valid || !sprites[i]->mask()) continue;
            Node q(*sprites[i], 0, shapes[i]->rect, kWhite);
            q.setTime(t);
            q.draw(canvas);
            submitted = true;
        }
        // The sparkles: spawn due waves (one sparkle under EACH cube of each
        // live glow shape per wave; the ring pool holds
        // ceil(life/period) waves of up to kMaxSparklePoints sparkles — once
        // full the newest wave replaces the oldest), then draw the live ones:
        // the SparkleSprite's timeline scales each up (kSparkleScaleMin ->
        // kSparkleScaleMax exponentially) while its opacity decays, each at its
        // random mirror and riding its cube (the center is refreshed from the
        // shape's per-cell centers every frame, so the sparkle moves
        // with the piece).
        const size_t pool = (size_t)std::ceil(kSparkleLife / kSparklePeriod)
                            * kMaxSparklePoints;
        if (m_sparkles.size() != pool) m_sparkles.assign(pool, Sparkle{});
        // One wave per period — paced by the WAVE counter (m_sparkleWaves),
        // not by m_sparkleSpawned (the ring cursor), which advances by up to
        // kMaxSparklePoints per wave.
        const uint32_t due = (uint32_t)(t / kSparklePeriod);
        while (m_sparkleWaves < due) {
            spawnSparkleWave(t, pool);
            m_sparkleWaves++;
        }
        for (Sparkle& s : m_sparkles) {
            if (!s.active) continue;
            const float age = t - s.birth;
            if (age < 0.0f || age >= kSparkleLife) continue;
            if (s.mask < 0 || s.mask >= m_sparkleSprite.variantCount()) continue;
            if (!m_sparkleSprite.texture(s.mask)) continue;
            // Ride the cube: refresh the center from the shape's per-cell
            // centers (buildScene keeps them current), so the sparkle moves
            // with the piece (falls, slides, rotates). Once the shape is gone
            // the last refreshed spot is kept — the sparkle finishes its life
            // where the cube locked.
            const GlowShape* g = (s.shape == 0) ? &m_glowPiece : &m_glowNext;
            if (g->valid && s.cell < (int)g->centers.size()) {
                s.cx = g->centers[s.cell].first;
                s.cy = g->centers[s.cell].second;
            }
            // The natural-size rect (the timeline's scale grows/shrinks it about
            // the center at draw time).
            const float hw = s.natW * 0.5f, hh = s.natH * 0.5f;
            Node q(m_sparkleSprite, s.mask,
                   RectF{s.cx - hw, s.cy - hh, s.cx + hw, s.cy + hh}, kWhite);
            q.setFlip(s.flipX, s.flipY);
            q.setTime(age);
            q.draw(canvas);
            submitted = true;
        }
    }
    // 6) The falling piece, over the ghost frame and its glow.
    if (m_brickSprite.ok() && !m_pieceNodes.empty()) {
        for (const Node& q : m_pieceNodes) q.draw(canvas);
        submitted = true;
    }
    // 7) The NEXT preview's gems, over the NEXT glow mask (the glow is below
    //    them, same as the falling piece).
    if (m_brickSprite.ok() && !m_nextNodes.empty()) {
        for (const Node& q : m_nextNodes) q.draw(canvas);
        submitted = true;
    }
    // 8) Text/HUD (font atlas). When the brick SVGs are missing the brick
    //    cells land here too (solid quads from the atlas's white strip).
    if (!m_nodes.empty()) {
        for (const Node& q : m_nodes) q.draw(canvas);
        submitted = true;
    }
    // 9) The golden HUD digits (res/digits.svg's digit layers — the values
    //    of SCORE / LEVEL / LINES; drawValue falls back to the font atlas's
    //    dot-matrix digits when the file is missing, so the two never mix).
    //    The digit textures are pre-rendered once at init (fixed 256x256 —
    //    power of two, mip chain). They draw BILINEARLY: on the ANGLE/D3D11
    //    path, having mip-filtered layers in the frame made the field quad's
    //    shared triangle edge rasterize with a thin diagonal coverage gap
    //    — a clear-colour "lens" wedge over the field (Windows-only; bilinear
    //    on either layer removed it). The digits are small smooth glyphs, so
    //    bilinear is visually indistinguishable. NOTE: the wedge was confirmed
    //    to reappear when the brick/frame/glow/sparkle passes sampled trilinearly
    //    — they all draw BILINEARLY now (strict), like the digits. Their textures
    //    keep the mip chains (one-time cost) for backends — or an ANGLE fix —
    //    where mip-filtered sampling is safe; flipping a pass back to
    //    trilinear is then a one-line change (the sprite's sampling()).
    if (m_digitSprite.ok() && !m_digitNodes.empty()) {
        for (const Node& q : m_digitNodes) q.draw(canvas);
        submitted = true;
    }
    canvas->restore();
    return submitted;
}

// Screenshot: 4-byte pixels (RGBA premultiplied; the alpha is 255 everywhere,
// so premultiplied == straight); we write a 24-bit BMP (B G R order).
static void writeBmp(const std::string& path, uint32_t w, uint32_t h, uint32_t pitch,
                     const uint8_t* data, bool yflip, bool isBgra) {
    uint32_t rowBytes = w * 3;
    uint32_t pad = (4 - (rowBytes % 4)) % 4;
    uint32_t stride = rowBytes + pad;
    uint32_t dataSize = stride * h;
    FILE* f = fopen(path.c_str(), "wb");
    if (!f) { fprintf(stderr, "[tetris] cannot open %s for writing\n", path.c_str()); return; }

    auto w16 = [&](uint16_t v) { fwrite(&v, 2, 1, f); };
    auto w32 = [&](uint32_t v) { fwrite(&v, 4, 1, f); };

    // 14-byte file header
    fputc('B', f); fputc('M', f);
    w32(54 + dataSize);   // file size
    w16(0); w16(0);       // reserved
    w32(54);              // offset to pixel data
    // 40-byte DIB header (BITMAPINFOHEADER)
    w32(40);              // header size
    int32_t iw = (int32_t)w; w32((uint32_t)iw);
    int32_t ih = (int32_t)h; w32((uint32_t)ih);  // positive = bottom-up
    w16(1);               // planes
    w16(24);              // bits per pixel
    w32(0);               // compression (BI_RGB)
    w32(dataSize);        // image size
    w32(2835); w32(2835); // ~72 dpi
    w32(0); w32(0);       // palette sizes

    std::vector<uint8_t> row(stride, 0);
    for (uint32_t bmpRow = 0; bmpRow < h; bmpRow++) {
        // bottom-up BMP: row 0 is the image bottom
        uint32_t srcRow = yflip ? bmpRow : (h - 1 - bmpRow);
        const uint8_t* src = data + (size_t)srcRow * pitch;
        for (uint32_t x = 0; x < w; x++) {
            const uint8_t* p = src + (size_t)x * 4;
            if (isBgra) {  // p = B G R A
                row[x * 3 + 0] = p[0];
                row[x * 3 + 1] = p[1];
                row[x * 3 + 2] = p[2];
            } else {  // p = R G B A
                row[x * 3 + 0] = p[2];
                row[x * 3 + 1] = p[0];
                row[x * 3 + 2] = p[1];
            }
        }
        fwrite(row.data(), 1, stride, f);
    }
    fclose(f);
    fprintf(stderr, "[tetris] saved screenshot %ux%u -> %s\n", w, h, path.c_str());
}

#ifndef __APPLE__
void Renderer::endFrame() {
    // No-op: the libpurist Skia adapter flushAndSubmits the context right
    // after drawIntoSurface returns (DisplayContentsSkia.cpp), and the
    // overlay presents the scene image as a dma-buf in takePresentedFrame.
}

void Renderer::syncPresent() {
    // No-op: the dma-buf handover is synchronous inside the frame callback.
}

void Renderer::requestScreenShot(const char* path) {
    if (!ok || !m_overlay) return;
    // The current frame's draws are still pending (the adapter flushes only
    // after drawIntoSurface returns): submit them first, so the readback
    // sees the frame that is about to be presented.
    if (GrDirectContext* gr = m_gr.get()) gr->flushAndSubmit();
    // Default capture: read the overlay's scene surface back through Skia.
    const sk_sp<SkSurface> surface = m_overlay->getSkiaSurface();
    if (!surface) { fprintf(stderr, "[tetris] screenshot: no surface\n"); return; }
    sk_sp<SkImage> snap = surface->makeImageSnapshot();
    if (!snap) { fprintf(stderr, "[tetris] screenshot: makeImageSnapshot() null\n"); return; }
    SkImageInfo info = snap->imageInfo();
    std::vector<uint8_t> px((size_t)info.width() * info.height() * 4);
    if (!snap->readPixels(info, px.data(), info.minRowBytes(), 0, 0)) {
        fprintf(stderr, "[tetris] screenshot: readPixels failed\n");
        return;
    }
    // The readback arrives with R and B swapped relative to the rendered
    // frame on the Vulkan readback path (Linux): swapping them back here is
    // what makes the saved BMP match what the window shows. The ANGLE-over-
    // D3D11 path (Windows) reads the kRGBA_8888 scene surface back through
    // glReadPixels — native RGBA order, no swap.
#ifndef _WIN32
    for (size_t i = 0; i + 3 < px.size(); i += 4) std::swap(px[i], px[i + 2]);
#endif
    // kBGRA_8888 and kN32 are both B,G,R,A bytes on little-endian.
    const bool bgra = info.colorType() == kBGRA_8888_SkColorType ||
                      info.colorType() == kN32_SkColorType;
    writeBmp(path, (uint32_t)info.width(), (uint32_t)info.height(),
             (uint32_t)info.width() * 4, px.data(), /*yflip=*/false, /*isBgra=*/bgra);
}
#else  // __APPLE__ — the Metal overlay drives the frame flow
void Renderer::endFrame() {
    if (!ok) return;
    // flushAndSubmit, not flush: in this Skia (Ganesh, post-GrDrawingManager
    // split) flush() only RECORDS the ops into the current backend command
    // buffer; a separate submit() is required to send the work to the GPU
    // queue (GrDirectContext.h) — with flush() alone the draws would sit in
    // the command buffer until the next frame's submit.
    if (GrDirectContext* gr = m_gr.get()) gr->flushAndSubmit();
    // Hand the rendered drawable to the presentation path: on a synchronous
    // resize frame it is stashed for the UI thread's uiPresentFrame (the
    // present commits inside the resize CATransaction — the new-size content
    // and the window's new bounds in the same refresh); otherwise a command
    // buffer presents it after Skia's draws on the serial queue.
    if (m_overlay) m_overlay->asMetalOverlay()->presentFrame();
}

void Renderer::syncPresent() {
    if (!ok) return;
    // The synchronous-resize handshake: on a sync frame wait for the UI
    // thread's present to be committed; otherwise commit an empty command
    // buffer and wait for IT (on the serial queue it finishes after
    // everything committed before it — the Metal 4 queue class has no
    // waitUntilCompleted: of its own).
    if (m_overlay) m_overlay->asMetalOverlay()->syncPresent();
}

void Renderer::requestScreenShot(const char* path) {
    if (!ok) return;
    purist::graphics::skia::SkiaMetalOverlay* o =
        m_overlay ? m_overlay->asMetalOverlay() : nullptr;
    if (!o) return;
    // The caller (doFrame) runs this hook right after endFrame(): the frame's
    // draws are submitted + presented already, and the blit below is
    // enqueued on the serial queue AFTER both — it reads the frame that is
    // on screen.
    uint32_t w = 0, h = 0;
    std::vector<uint8_t> px;
    // The blit readback (deliberately OUTSIDE Skia's readPixels — a
    // readPixels failure on a drawable render target abandons the whole
    // GrDirectContext): the kept drawable's MTLPixelFormatBGRA8Unorm pixels,
    // B G R A order, top-left origin (the surface is wrapped kTopLeft).
    if (!o->readFramePixels(&w, &h, &px)) {
        fprintf(stderr, "[tetris] screenshot: readFramePixels failed\n");
        return;
    }
    writeBmp(path, w, h, w * 4, px.data(), /*yflip=*/false, /*isBgra=*/true);
}
#endif  // __APPLE__

void Renderer::drawText(std::vector<Node>& v, float x, float y, const std::string& s,
                         const RGB& c, float cell) {
    for (char ch : s) {
        char cc = ch;
        if (cc >= 'a' && cc <= 'z') cc = (char)(cc - 'a' + 'A');
        if (cc < 32 || cc > 126) cc = 32;
        addNode(v, m_fontSprite, FontAtlasSprite::glyphVariant(cc),
                x, y, x + cell, y + cell, c);
        x += cell;
    }
}

void Renderer::drawBrickCell(std::vector<Node>& dst, float x0, float y0,
                             float x1, float y1, int t, const RGB& c, float grow) {
    if (m_brickSprite.ok()) {
        // The whole (texW x texH) texture, selected by the piece color.
        addNode(dst, m_brickSprite, t, x0, y0, x1, y1, c, grow);
    } else {
        // No brick SVGs: solid-color node from the font atlas's white strip.
        addNode(m_nodes, m_fontSprite, FontAtlasSprite::kSolidVariant,
                x0, y0, x1, y1, c, grow);
    }
}

// The golden frame over a cell (the frame texture, untinted). NOT inflated
// (grow = 0): the frame edges must stay aligned with the cell grid — the
// bricks' own kSolidGrowPx inflation covers the frame's inner edge instead.
void Renderer::drawFrameCell(std::vector<Node>& dst, float x0, float y0,
                             float x1, float y1) {
    if (!m_frameSprite.ok()) return;
    addNode(dst, m_frameSprite, 0, x0, y0, x1, y1, kWhite, 0.0f);
}

void Renderer::drawNext(const TetrisBackend::Cell cells[4], float bx, float by,
                        float cell, float grow) {
    for (int i = 0; i < 4; i++) {
        int dx = cells[i].x, dy = cells[i].y;
        float x0 = bx + dx * cell, x1 = bx + (dx + 1) * cell;
        float yBot = by + (3 - dy) * cell, yTop = by + (4 - dy) * cell;
        RGB c = m_brickSprite.ok() ? kWhite : kColor[cells[i].color];
        drawBrickCell(m_nextNodes, x0, yBot, x1, yTop, cells[i].color, c, grow);
    }
}

void Renderer::drawValue(std::vector<Node>& v, const RectF& slot, int value, int maxDigits,
                         float fixedH, float dropFrac) {
    if (m_digitSprite.ok()) {
        // The golden digit font: one full-artboard node per digit (tabular
        // advance — every digit layer shares the artboard, so the spacing and
        // the baseline come from the font itself). The height is fixedH,
        // passed by buildScene (the LEVEL slot's size, x kDigitBigFrac for
        // SCORE/LINES), width-capped by kDigitWFrac so a pathological long
        // value shrinks instead of overflowing the plate. The value is
        // centered on its slot — the artwork's painted value area — so it
        // stays aligned with the background at any window size; dropFrac then
        // nudges it down (screen-down = -y) by that fraction of the drawn
        // digit height. The brightness boost is baked into the textures.
        const std::string text = std::to_string(value);
        const float aspect = DigitSprite::kArtboardW / DigitSprite::kArtboardH;
        const float sw = slot.x1 - slot.x0;
        const float ah = std::min(fixedH,
                                  sw * kDigitWFrac / ((float)text.size() * aspect));
        const float aw = ah * aspect;
        const float x0 = (slot.x0 + slot.x1) * 0.5f - (float)text.size() * aw * 0.5f;
        const float cy = (slot.y0 + slot.y1) * 0.5f - ah * dropFrac;
        for (size_t i = 0; i < text.size(); i++) {
            addNode(m_digitNodes, m_digitSprite, text[i] - '0',
                    x0 + (float)i * aw, cy - ah * 0.5f,
                    x0 + (float)(i + 1) * aw, cy + ah * 0.5f, kWhite);
        }
        return;
    }
    const std::string text = std::to_string(value);
    const float sw = slot.x1 - slot.x0, sh = slot.y1 - slot.y0;
    // Cell: half the panel's height, but never wider than the panel for the
    // worst-case digit count (so a long score shrinks instead of overflowing).
    const float cell = std::min(sh * 0.5f, sw * 0.9f / (float)maxDigits);
    const float w = (float)text.size() * cell;
    drawText(v, (slot.x0 + slot.x1) * 0.5f - w * 0.5f,
             (slot.y0 + slot.y1) * 0.5f - cell * (0.5f + dropFrac), text, kValue, cell);
}

void Renderer::drawOverlay(std::vector<Node>& v, const Layout& L, const std::string& head,
                           const std::string& sub, float grow) {
    addNode(v, m_fontSprite, FontAtlasSprite::kSolidVariant,
            L.board.x0, L.board.y0, L.board.x1, L.board.y1, kOverlayDim, grow);
    const float cx = (L.board.x0 + L.board.x1) * 0.5f;
    const float cy = (L.board.y0 + L.board.y1) * 0.5f;
    const float cw = (L.board.x1 - L.board.x0) / (float)W;
    const float ch = (L.board.y1 - L.board.y0) / (float)H;
    drawText(v, cx - (float)head.size() * 0.55f * cw, cy + ch, head, kOverlayHead, 1.1f * cw);
    drawText(v, cx - (float)sub.size() * 0.5f * cw, cy - ch, sub, kOverlaySub, 0.55f * cw);
}

// How many rows the piece at `cells` (board coords, y down) drops on `grid`
// (row-major H*W, y*W + x) — the landing distance of a lock slide. The grid
// is the PRE-lock one: the piece's own cells were empty there, so the drop
// matches the backend's move() collision (the board bottom stops it; cells
// above the board (y < 0) are free space). The minimum over the piece's cells
// is the distance the whole piece can travel.
int Renderer::dropDistance(const int cells[4][2], const std::vector<int>& grid) {
    int dist = H;  // the board height caps any drop
    for (int i = 0; i < 4; i++) {
        const int x = cells[i][0], y = cells[i][1];
        if (x < 0 || x >= W) continue;
        int d = 0;
        for (;;) {
            const int ny = y + d + 1;
            if (ny >= H) break;
            if (ny >= 0 && grid[ny * W + x] != EMPTY) break;
            d++;
        }
        dist = std::min(dist, d);
    }
    return dist;
}

// The visual piece slide (cosmetic — the model teleports the piece; see the
// header). Classify this frame's piece motion against the previous frame's
// memory and (re)start the slides; leave the falling piece's current visual
// offset (cells, world axes) in m_slideOffX / m_slideOffY, then remember this
// frame for the next one's detection.
void Renderer::updatePieceSlide(const TetrisBackend::Snapshot& s, float t) {
    m_slideOffX = 0.0f;
    m_slideOffY = 0.0f;

    const bool alive = s.pieceColor >= 0 && !s.gameOver;
    bool gridChanged = !m_havePrevScene;
    if (!gridChanged) {
        for (int i = 0; i < H * W && !gridChanged; i++)
            gridChanged = s.grid[i / W][i % W] != m_prevGrid[i];
    }

    // A board that went from filled to EMPTY is a restart (or a perfect clear —
    // the landing slide would land on rows that were just cleared anyway):
    // snap instead of sliding a ghost across the emptied board. Needs the
    // previous frame's memory (the first frame has none — m_prevGrid is still
    // empty, and there is no lock to slide into anyway).
    bool boardEmptied = false;
    if (gridChanged && m_havePrevScene) {
        bool wasFilled = false, isFilled = false;
        for (int i = 0; i < H * W; i++) {
            if (m_prevGrid[i] != EMPTY) wasFilled = true;
            if (s.grid[i / W][i % W] != EMPTY) isFilled = true;
        }
        boardEmptied = wasFilled && !isFilled;
    }

    m_lockSlide.active = false;
    if (gridChanged && alive && m_prevPieceAlive && !boardEmptied &&
        s.score >= m_prevScore) {
        // The piece locked this frame (gravity lock or hard drop): the piece
        // that was on screen last frame keeps sliding from its last cells to
        // the landing cells (the drop distance on the PRE-lock grid — a
        // gravity lock that could not move drops 0 rows and does not slide).
        const int dist = dropDistance(m_prevPiece, m_prevGrid);
        if (dist > 0) {
            m_lockSlide.active = true;
            m_lockSlide.type = m_prevPieceColor;
            for (int i = 0; i < 4; i++) {
                m_lockSlide.cells[i][0] = m_prevPiece[i][0];
                m_lockSlide.cells[i][1] = m_prevPiece[i][1];
            }
            m_lockSlide.dist = dist;
            m_lockSlide.t0 = t;
            m_lockSlide.dur = slideDuration(s.level);
        }
        // The sliding piece locked: its in-flight translation slide ends here
        // (the landing slide takes over from the logical cells).
        m_slide.active = false;
    } else if (alive && m_prevPieceAlive && !gridChanged) {
        // The piece moved without the grid changing: a PURE translation (all
        // four cells moved by the same delta — a gravity step, a horizontal
        // move, a soft drop) slides; a rotation (or a kick) snaps. A frame
        // where the piece did NOT move leaves a running slide untouched (it
        // keeps easing toward the logical spot between steps).
        bool moved = false;
        for (int i = 0; i < 4; i++) {
            moved = moved || s.piece[i].x != m_prevPiece[i][0]
                          || s.piece[i].y != m_prevPiece[i][1];
        }
        const int dx = s.piece[0].x - m_prevPiece[0][0];
        const int dy = s.piece[0].y - m_prevPiece[0][1];
        bool translated = (dx != 0 || dy != 0);
        for (int i = 0; translated && i < 4; i++) {
            translated = (s.piece[i].x - m_prevPiece[i][0] == dx)
                        && (s.piece[i].y - m_prevPiece[i][1] == dy);
        }
        if (!moved) {
            // Stationary frame: keep the running slide as it is.
        } else if (translated) {
            // The old position relative to the new one, in world cells: x grows
            // the same way in both, board y grows DOWN while world y grows UP — a
            // piece that moved down (dy > 0) visually starts ABOVE its logical
            // position (+y).
            const float wdx = (float)-dx;
            const float wdy = (float)dy;
            if (m_slide.active) {
                // Rebase: the new slide starts at the CURRENT visual offset (plus
                // the step just taken), so chained steps glide instead of
                // snapping back to the previous step's start.
                const float e = easeInOut((t - m_slide.t0) / m_slide.dur);
                m_slide.fromX = m_slide.fromX * (1.0f - e) + wdx;
                m_slide.fromY = m_slide.fromY * (1.0f - e) + wdy;
            } else {
                m_slide.fromX = wdx;
                m_slide.fromY = wdy;
            }
            m_slide.t0 = t;
            m_slide.dur = slideDuration(s.level);
            m_slide.active = true;
        } else {
            m_slide.active = false;
        }
    } else {
        // A spawn, a game over, or no previous frame: snap (no slide).
        m_slide.active = false;
    }

    // Expire the finished slides and compute this frame's offsets.
    if (m_slide.active) {
        if (t >= m_slide.t0 + m_slide.dur) {
            m_slide.active = false;
        } else {
            const float e = easeInOut((t - m_slide.t0) / m_slide.dur);
            m_slideOffX = m_slide.fromX * (1.0f - e);
            m_slideOffY = m_slide.fromY * (1.0f - e);
        }
    }
    if (m_lockSlide.active && t >= m_lockSlide.t0 + m_lockSlide.dur)
        m_lockSlide.active = false;

    // Remember this frame for the next one's detection.
    m_havePrevScene = true;
    m_prevPieceAlive = alive;
    m_prevPieceColor = s.pieceColor;
    if (alive) {
        for (int i = 0; i < 4; i++) {
            m_prevPiece[i][0] = s.piece[i].x;
            m_prevPiece[i][1] = s.piece[i].y;
        }
    }
    if ((int)m_prevGrid.size() != H * W) m_prevGrid.assign(H * W, EMPTY);
    for (int y = 0; y < H; y++)
        for (int x = 0; x < W; x++)
            m_prevGrid[y * W + x] = s.grid[y][x];
    m_prevScore = s.score;
}

void Renderer::buildScene(const Layout& L, const TetrisBackend::Snapshot& s, float grow) {
    // Per-axis cell size: the glass is not exactly 1:2 (its aspect ~0.53 vs
    // the board's 0.5), so the gems are slightly wider than tall — accepted
    // in favor of the grid filling the glass exactly.
    const float cw = (L.board.x1 - L.board.x0) / (float)W;
    const float ch = (L.board.y1 - L.board.y0) / (float)H;
    // The world rect of board cell (x, y); grid y=0 is the top row.
    auto cellRect = [&](int x, int y) {
        return RectF{L.board.x0 + x * cw, L.board.y0 + (H - 1 - y) * ch,
                      L.board.x0 + (x + 1) * cw, L.board.y0 + (H - y) * ch};
    };

    // The visual slide of the falling piece (cosmetic; the model teleports it —
    // see updatePieceSlide): advance the animation and get this frame's world
    // offset (the piece's gems, its glow rect/centers — the sparkles ride the
    // centers). The just-locked piece's landing slide draws below the piece.
    const float animT = std::chrono::duration<float>(
        std::chrono::steady_clock::now() - m_glowStart).count();
    updatePieceSlide(s, animT);
    const float slOffX = m_slideOffX * cw;
    const float slOffY = m_slideOffY * ch;

    // Locked cells: the golden frame around each fallen brick (m_frameNodes —
    // drawn behind ALL bricks, so adjacent frames merge into one band around
    // the stack), then the brick gem itself (inflated kSolidGrowPx so
    // adjacent gems never open a rasterization crack). Empty cells stay
    // transparent so the glass bricks of the artwork show through.
    for (int y = 0; y < H; y++) {
        for (int x = 0; x < W; x++) {
            int val = s.grid[y][x];
            if (val == EMPTY) continue;
            RectF r = cellRect(x, y);
            drawFrameCell(m_frameNodes, r.x0, r.y0, r.x1, r.y1);
            RGB c = m_brickSprite.ok() ? kWhite : kColor[val];
            drawBrickCell(m_brickNodes, r.x0, r.y0, r.x1, r.y1, val, c, grow);
        }
    }

    // Ghost: the golden frame of the landing spot (m_ghostNodes — drawn over
    // the fallen bricks' gems, under the falling piece, which overlaps the
    // frame it is about to land on). Without the frame texture the ghost
    // falls back to the old dimmed gem (into m_pieceNodes, so it stays under
    // the current piece). Then the current piece (full-color gems) over both.
    if (s.pieceColor >= 0) {
        for (int i = 0; i < 4; i++) {
            int gx = s.ghost[i].x, gy = s.ghost[i].y;
            if (gy >= 0 && gy < H && gx >= 0 && gx < W && s.grid[gy][gx] == EMPTY) {
                RectF r = cellRect(gx, gy);
                if (m_frameSprite.ok()) {
                    drawFrameCell(m_ghostNodes, r.x0, r.y0, r.x1, r.y1);
                } else {
                    RGB c = kColorDim[s.ghost[i].color];
                    drawBrickCell(m_pieceNodes, r.x0, r.y0, r.x1, r.y1,
                                  s.ghost[i].color, c, grow);
                }
            }
        }
        for (int i = 0; i < 4; i++) {
            int px = s.piece[i].x, py = s.piece[i].y;
            if (py >= 0 && py < H && px >= 0 && px < W) {
                RectF r = cellRect(px, py);
                // The slide's visual offset (world units; see updatePieceSlide).
                r.x0 += slOffX; r.x1 += slOffX;
                r.y0 += slOffY; r.y1 += slOffY;
                RGB c = m_brickSprite.ok() ? kWhite : kColor[s.piece[i].color];
                drawBrickCell(m_pieceNodes, r.x0, r.y0, r.x1, r.y1,
                              s.piece[i].color, c, grow);
            }
        }
    }

    // The piece that just locked keeps sliding to its landing spot (gravity
    // lock / hard drop — see updatePieceSlide): its gems interpolate from the
    // last cells (board rows, y down) down `dist` rows with the same
    // ease-in-out, over the gems the grid already drew at the landing spot
    // (they overlap exactly when the slide ends).
    if (m_lockSlide.active) {
        const float e = easeInOut((animT - m_lockSlide.t0) / m_lockSlide.dur);
        for (int i = 0; i < 4; i++) {
            const int x = m_lockSlide.cells[i][0];
            const float rowY = (float)m_lockSlide.cells[i][1]
                               + (float)m_lockSlide.dist * e;
            RectF r{L.board.x0 + x * cw,
                     L.board.y0 + (H - 1.0f - rowY) * ch,
                     L.board.x0 + (x + 1.0f) * cw,
                     L.board.y0 + (H - rowY) * ch};
            RGB c = m_brickSprite.ok() ? kWhite : kColor[m_lockSlide.type];
            drawBrickCell(m_pieceNodes, r.x0, r.y0, r.x1, r.y1,
                           m_lockSlide.type, c, grow);
        }
    }

    // Glow mask (res/brick-glowing.svg): under the falling piece, over the
    // frames, below the bricks. The mask is the additive composite of the
    // shape's glow boxes (GlowSprite::updateMask); here we collect the piece's
    // cells (the mask's rebuild key) and the world rect the mask maps to — the
    // cells' bbox inflated by the glow box's overhang past the cells
    // ((kGlowSpan/kSvgW - 1)/2 of the cell size per side). The ghost shadow
    // does not glow (only its golden frame); the NEXT preview's glow is built
    // where the preview is laid out (below).
    m_glowPiece.valid = false;
    m_glowNext.valid = false;
    if (m_glowPieceSprite.ok() && s.pieceColor >= 0) {
        const float infX = cw * (kGlowSpan / kSvgW - 1.0f) * 0.5f;
        const float infY = ch * (kGlowSpan / kSvgH - 1.0f) * 0.5f;
        std::vector<std::pair<int, int>> pieceCells;
        for (int i = 0; i < 4; i++) {
            int px = s.piece[i].x, py = s.piece[i].y;
            if (py >= 0 && py < H && px >= 0 && px < W)
                pieceCells.push_back({px, py});
        }
        auto fillGlow = [&](GlowShape& g, const std::vector<std::pair<int, int>>& cells) {
            // Composed at the FULLSCREEN REFERENCE scale (m_refPxPerUnit),
            // not the window's: the mask is size-independent, so a resize
            // never rebuilds it (and it matches the glow box's resolution).
            m_glowPieceSprite.updateMask(cells, cw, ch, m_refPxPerUnit);
            // The per-cell world centers — the sparkles' emission points (one
            // spot per cube; cellRect: grid y=0 is the top row) — and the
            // cells' world bbox.
            g.centers.clear();
            float x0 = 0.0f, x1 = 0.0f, y0 = 0.0f, y1 = 0.0f;
            for (size_t i = 0; i < cells.size(); i++) {
                RectF r = cellRect(cells[i].first, cells[i].second);
                // The slide's visual offset: the halo (and the sparkles riding
                // the centers) follow the piece while it slides.
                g.centers.emplace_back((r.x0 + r.x1) * 0.5f + slOffX,
                                          (r.y0 + r.y1) * 0.5f + slOffY);
                if (i == 0) { x0 = r.x0; x1 = r.x1; y0 = r.y0; y1 = r.y1; }
                else {
                    x0 = std::min(x0, r.x0);
                    y0 = std::min(y0, r.y0);
                    x1 = std::max(x1, r.x1);
                    y1 = std::max(y1, r.y1);
                }
            }
            if (!m_glowPieceSprite.mask() || cells.empty()) return;
            g.rect = RectF{x0 - infX + slOffX, y0 - infY + slOffY,
                             x1 + infX + slOffX, y1 + infY + slOffY};
            g.natW = cw * kGlowSpan / kSvgW;  // one glow box (the sparkles' 100%)
            g.natH = ch * kGlowSpan / kSvgH;
            g.valid = true;
        };
        fillGlow(m_glowPiece, pieceCells);
    }

    // HUD values: gold digits in the artwork's right-side panels (the labels
    // are part of the artwork itself). SCORE and LINES draw their digits at
    // kDigitBigFrac x the LEVEL slot's kDigitHFrac height, LEVEL at kDigitHFrac
    // — centered on their slot, the artwork's painted value area, SCORE and
    // LINES dropped by kDigitDropFrac of the digit height (inside drawValue).
    const float digH = (L.level.y1 - L.level.y0) * kDigitHFrac;
    drawValue(m_nodes, L.score, s.score, 9, digH * kDigitBigFrac, kDigitDropFrac);
    drawValue(m_nodes, L.level, s.level, 3, digH);
    drawValue(m_nodes, L.lines, s.lines, 4, digH * kDigitBigFrac, kDigitDropFrac);

    // NEXT preview: a 4x4 box of gems centered in the NEXT panel.
    const float nextW = L.next.x1 - L.next.x0, nextH = L.next.y1 - L.next.y0;
    const float ncell = std::min(nextW, nextH) * 0.8f / 4.0f;
    const float nbx = (L.next.x0 + L.next.x1) * 0.5f - 2.0f * ncell;
    const float nby = (L.next.y0 + L.next.y1) * 0.5f - 2.0f * ncell;
    drawNext(s.next, nbx, nby, ncell, grow);

    // The NEXT preview's glow: the same additive mask under its gems (drawn
    // in renderScene's glow pass, over the panel artwork, under the gems).
    // The mask is composited from the preview-sized glow box (the NEXT sprite's
    // box — the halo scales with the cells it glows); the cells are the preview's
    // local 4x4 coords (the mask's rebuild key). The world rect follows
    // drawNext's mapping (x: [nbx + dx*ncell, nbx + (dx+1)*ncell];
    // y: [nby + (3-dy)*ncell, nby + (4-dy)*ncell], y up in world) inflated by
    // the glow box's overhang past the cells.
    if (m_glowNextSprite.ok()) {
        const float infXN = ncell * (kGlowSpan / kSvgW - 1.0f) * 0.5f;
        const float infYN = ncell * (kGlowSpan / kSvgH - 1.0f) * 0.5f;
        std::vector<std::pair<int, int>> nextCells;
        int dx0 = 4, dx1 = -1, dy0 = 4, dy1 = -1;
        for (int i = 0; i < 4; i++) {
            const int dx = s.next[i].x, dy = s.next[i].y;
            nextCells.push_back({dx, dy});
            dx0 = std::min(dx0, dx);
            dx1 = std::max(dx1, dx);
            dy0 = std::min(dy0, dy);
            dy1 = std::max(dy1, dy);
        }
        m_glowNextSprite.updateMask(nextCells, ncell, ncell, m_refPxPerUnit);
        if (m_glowNextSprite.mask()) {
            const float x0 = nbx + dx0 * ncell;
            const float x1 = nbx + (dx1 + 1) * ncell;
            const float y0 = nby + (3 - dy1) * ncell;
            const float y1 = nby + (4 - dy0) * ncell;
            m_glowNext.rect = RectF{x0 - infXN, y0 - infYN, x1 + infXN, y1 + infYN};
            m_glowNext.natW = ncell * kGlowSpan / kSvgW;  // one glow box
            m_glowNext.natH = ncell * kGlowSpan / kSvgH;
            // The per-cell world centers — the sparkles' emission points (one
            // spot per preview cube; drawNext's mapping: dx right, dy down).
            m_glowNext.centers.clear();
            for (const auto& c : nextCells) {
                m_glowNext.centers.emplace_back(
                    nbx + (c.first + 0.5f) * ncell,
                    nby + (3 - c.second + 0.5f) * ncell);
            }
            m_glowNext.valid = true;
        }
    }

    // Overlays (dim the board rect only).
    if (s.gameOver) drawOverlay(m_nodes, L, "GAME OVER", "r restart  -  q quit", grow);
    else if (s.paused) drawOverlay(m_nodes, L, "PAUSED", "press p to resume", grow);
}

Layout Renderer::computeLayout(uint32_t pw, uint32_t ph) const {
    Layout L;
    const float pxPerUnit = (float)(pw < ph ? pw : ph) / 26.0f;
    const float cx = (WORLD_X0 + WORLD_X1) * 0.5f, cy = (WORLD_Y0 + WORLD_Y1) * 0.5f;
    auto wx = [&](float sx) { return cx + (sx - (float)pw * 0.5f) / pxPerUnit; };
    auto wy = [&](float sy) { return cy - (sy - (float)ph * 0.5f) / pxPerUnit; };

    if (!m_fieldSprite.loaded()) {
        // No artwork: the old fixed layout (10x20 board at (12,3); value
        // slots where the left info panel used to be).
        L.board = {12.0f, 3.0f, 22.0f, 23.0f};
        L.score = {2.0f, 20.2f, 12.0f, 21.8f};
        L.level = {2.0f, 16.6f, 12.0f, 18.2f};
        L.lines = {2.0f, 13.2f, 12.0f, 14.8f};
        L.next = {3.0f, 6.0f, 7.0f, 10.0f};
        return L;
    }

    // The artwork's screen rect: contain-fit + centered (step 1) plus the
    // low-res frame zoom (step 2) — artworkView() is the single source of
    // truth, shared with drawField, so the layout always tracks the artwork.
    const ArtworkView av = artworkView(pw, ph);
    // An image rect (top-left origin, y down) to a world rect (y up).
    auto mapRect = [&](const ImageRect& r) {
        const float x0 = wx(av.left + (float)r.x0 * av.scale);
        const float x1 = wx(av.left + (float)r.x1 * av.scale);
        const float yTop = wy(av.top + (float)r.y0 * av.scale);
        const float yBot = wy(av.top + (float)r.y1 * av.scale);
        return RectF{x0, yBot, x1, yTop};
    };
    L.board = mapRect(kGlass);
    L.score = mapRect(kScoreSlot);
    L.level = mapRect(kLevelSlot);
    L.lines = mapRect(kLinesSlot);
    L.next = mapRect(kNextSlot);
    return L;
}

// Rasterize the parsed SVG DOMs ONCE (at init) into textures sized for the
// game window zoomed to the FULL SCREEN (the primary monitor's size —
// fullscreenSize). The GPU-drawn textures (bricks, frame, sparklemasks) get
// each dimension rounded UP to the next power of two (po2Up) and a mip
// chain; the two glow BOXES keep their exact reference size — they are the
// masks' composition source, whose pixel geometry depends on the box-to-cell
// ratio (GlowSprite::updateMask), and they are never GPU textures. Everything is
// size-independent: no window resize ever re-renders an SVG (the old per-
// resize rasterization stalled drag-resizes for 15-45 ms per step, and the
// textures stretched between settles artifacted when the window grew).
// Smaller windows would sample the reduced (lower) mip levels on a backend
// where mip-filtered sampling is safe (on ANGLE/D3D11 every pass but the
// field draws bilinearly — mip-filtered sampling re-triggers the field's
// black coverage wedge, see the renderScene pass notes); a window larger than
// the reference magnifies the base level (still smooth, no re-render).
// Also sets m_refPxPerUnit — the scale the glow masks compose at
// (buildScene), so they are size-independent too. A rasterization failure
// degrades to the solid-color fallback (bricks) / no frames / no glow.
void Renderer::rasterizeBricks() {
    if (!m_brickSprite.ok() && !m_frameSprite.ok() && !m_glowPieceSprite.ok()) return;

    // The fullscreen reference: the layout the window would have covering
    // the primary monitor, and its world-to-pixel scale.
    uint32_t rw = 0, rh = 0;
    fullscreenSize(rw, rh);
    const Layout L = computeLayout(rw, rh);
    const float pxPerUnit = (float)(rw < rh ? rw : rh) / 26.0f;
    m_refPxPerUnit = pxPerUnit;
    // The board cell's pixel size at the reference; the SVG viewBox maps
    // onto the texture, each dimension rounded up to a power of two.
    const float cwPx = (L.board.x1 - L.board.x0) / (float)W * pxPerUnit;
    const float chPx = (L.board.y1 - L.board.y0) / (float)H * pxPerUnit;
    const int texW = po2Up(cwPx);
    const int texH = po2Up(chPx);

    m_brickSprite.rasterize(texW, texH, gr());
    m_frameSprite.rasterize(texW, texH, gr());
    // The glow box: the same density as the brick art (the glow SVG's gem
    // matches the 220x219 brick box, centered), over the kGlowSpan-wide box
    // (the viewBox + margin), at the fullscreen reference — at the EXACT
    // (rounded) pixel size, NOT power-of-two: the box is the COMPOSITION
    // source of the glow masks, whose pixel geometry is the box size against
    // the cell pixel size (GlowSprite::updateMask) — a po2 round-up (67.5 -> 128)
    // would nearly double the box relative to the cells, overlapping the
    // halos ~2x and distorting the composited fire. The masks composite from
    // it at m_refPxPerUnit (buildScene) — size-independent, no resize invalidation.
    if (m_glowPieceSprite.ok()) {
        const int gwTex = std::max(1, (int)std::lround(cwPx * kGlowSpan / kSvgW));
        const int ghTex = std::max(1, (int)std::lround(chPx * kGlowSpan / kSvgH));
        m_glowPieceSprite.rasterizeBox(gwTex, ghTex);
        if (m_glowPieceSprite.ok()) {
            // The sparklemasks: each "Firebase N" + "Sparkles N" pair (N = 1..3)
            // rendered into ONE cached image, at the board box's size (the NEXT
            // preview draws them scaled down — one board-sized set serves both).
            m_sparkleSprite.rasterize(gwTex, ghTex, gr());
            // The NEXT preview's glow box, rasterized at the preview's cell size AT
            // THE FULLSCREEN REFERENCE: the NEXT cells are smaller than the board
            // cells, so reusing the board-sized box would make the NEXT halo
            // proportionally too big. EXACT sizes, not power-of-two — same reason
            // as the board's box: it is the NEXT mask's composition source,
            // never a GPU texture.
            const float ncell = std::min(L.next.x1 - L.next.x0, L.next.y1 - L.next.y0)
                                * 0.8f / 4.0f;
            const float ncellPx = ncell * pxPerUnit;
            const int gwnTex = std::max(1, (int)std::lround(ncellPx * kGlowSpan / kSvgW));
            const int ghnTex = std::max(1, (int)std::lround(ncellPx * kGlowSpan / kSvgH));
            m_glowNextSprite.rasterizeBox(gwnTex, ghnTex);
        }
    }
    fprintf(stderr, "[tetris] svg textures pre-rendered once at the fullscreen "
                    "reference (%ux%u): bricks/frame %dx%d, mipmapped\n",
            rw, rh, texW, texH);
}

// Spawn one wave of sparkles (see the declaration): one under EACH cube of
// each live glow shape, written into the ring pool starting at the cursor
// (m_sparkleSpawned, advanced per sparkle — so a full pool's oldest wave is
// replaced by the newest one). The mask (0..2) and the mirror are random per
// sparkle. The wave pops at the cube's center — under it (the glow pass draws
// below the gems), like fire rising from the cube itself — and is tagged with
// the shape (0: piece, 1: NEXT) and cell index it rides, so the draw pass can
// move it along with the cube. The sparkle's scale/opacity animation is the
// SparkleSprite's timeline (frameAt) — this only places the spawn data. A wave
// with no live cube spawns nothing (the caller's wave counter still advances).
void Renderer::spawnSparkleWave(float t, size_t pool) {
    if (!m_sparkleSprite.loaded()) return;
    // The emission points: one per cube of each valid glow shape (the
    // piece's first, then the preview's) — each tagged with the shape (0/1)
    // and the cell index, so the sparkle can ride that cube afterwards.
    const GlowShape* shapes[2] = {
        (m_glowPiece.valid && !m_glowPiece.centers.empty()) ? &m_glowPiece : nullptr,
        (m_glowNext.valid && !m_glowNext.centers.empty()) ? &m_glowNext : nullptr,
    };
    struct Pt { const GlowShape* g; int shape; int cell; };
    std::vector<Pt> pts;
    for (int si = 0; si < 2; si++) {
        const GlowShape* g = shapes[si];
        if (!g) continue;
        for (int ci = 0; ci < (int)g->centers.size(); ci++)
            pts.push_back({g, si, ci});
    }
    std::mt19937& rng = sparkleRng();
    for (const Pt& p : pts) {
        Sparkle& s = m_sparkles[m_sparkleSpawned % pool];
        s = Sparkle{};
        s.active = true;
        s.mask = (int)(rng() % m_sparkleSprite.variantCount());
        s.shape = p.shape;
        s.cell = p.cell;
        s.flipX = (rng() & 1u) != 0u;
        s.flipY = (rng() & 1u) != 0u;
        s.cx = p.g->centers[p.cell].first;
        s.cy = p.g->centers[p.cell].second;
        s.natW = p.g->natW;
        s.natH = p.g->natH;
        s.birth = t;
        m_sparkleSpawned++;
    }
}

// Draws the field artwork at its artworkView() rect — contain-fit + centered
// (step 1) plus the low-res frame zoom (step 2), the same rect the layout is
// derived from. The world CTM maps the 26x26 world (center (13,13)) to the
// window with min(pw,ph)/26 px per world unit, so the rect's screen corners
// become world corners by dividing the offsets by that scale.
void Renderer::drawField(std::vector<Node>& v, uint32_t pw, uint32_t ph) {
    const ArtworkView av = artworkView(pw, ph);
    const float pxPerUnit = (float)(pw < ph ? pw : ph) / 26.0f;
    const float cx = (WORLD_X0 + WORLD_X1) * 0.5f;
    const float cy = (WORLD_Y0 + WORLD_Y1) * 0.5f;
    // The artwork's screen corners -> world corners. Node::draw mirrors the
    // image about the node's center (v = 0 is the texture's top), so the
    // image's top (artwork row 0, screen y = av.top) lands on the node's
    // world-top edge (y1) and its bottom on y0 — the same convention as
    // before the frame zoom; the zoom only moves/enlarges this rect.
    const float x0 = cx + (av.left - (float)pw * 0.5f) / pxPerUnit;
    const float x1 = cx + (av.left + (float)FIELD_W * av.scale
                            - (float)pw * 0.5f) / pxPerUnit;
    const float yTop = cy - (av.top - (float)ph * 0.5f) / pxPerUnit;
    const float yBot = cy - (av.top + (float)FIELD_H * av.scale
                            - (float)ph * 0.5f) / pxPerUnit;
    v.push_back(Node(m_fieldSprite, 0, RectF{x0, yBot, x1, yTop}, kWhite));
}

}  // namespace tetris::frontend