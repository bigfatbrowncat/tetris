// Renderer implementation (Skia): the game's platform-agnostic renderer — the
// scene construction and the per-frame draw flow. All drawing is immediate-
// mode on a per-frame SkSurface (Ganesh): one canvas clear, then the scene's
// quads as drawRects with a per-quad UV-mapped shader modulated by a color.
// The platform-specific parts (the GrDirectContext for the platform's backend,
// the render surface, the resize path, the frame handover, the present sync)
// live in the UI library:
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

#include "font.h"

#include <SkCanvas.h>
#include <SkColorSpace.h>
#include <SkImage.h>
#include <SkImageInfo.h>
#include <SkMatrix.h>
#include <SkPaint.h>
#include <SkPixmap.h>
#include <SkSamplingOptions.h>
#include <SkShader.h>
#include <SkStream.h>
#include <codec/SkCodec.h>
#include <core/SkData.h>
#include <gpu/ganesh/SkImageGanesh.h>
#include <modules/svg/include/SkSVGDOM.h>
#include <modules/svg/include/SkSVGRenderContext.h>  // SkSVGPresentationContext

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
#include <cstdlib>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <memory>
#include <random>
#include <sstream>
#include <string>
#include <thread>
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
const ImageRect kLevelSlot {2505,  1214, 3165, 1384};  // LEVEL value area
const ImageRect kLinesSlot {2505,  1611, 3165, 1774};  // LINES value area
const ImageRect kNextSlot  {2590,  2140, 3155,  2495};  // NEXT preview area

// The seven brick SVGs (res/brick-<color>.svg), indexed by piece id (the
// same color mapping as kColor): 0 I, 1 O, 2 T, 3 S, 4 Z, 5 J, 6 L. They are
// parsed once at init (loadBricks) and pre-rendered once at init at the
// fullscreen reference size, mipmapped (rasterizeBricks) — the SVGs are the
// source of truth; no PNGs are shipped. The golden frame
// around the fallen bricks / the ghost shadow is res/brick-frame.svg.
const char* const kBrickFiles[7] = {
    "brick-teal.svg",     // I
    "brick-yellow.svg",   // O
    "brick-violet.svg",   // T
    "brick-green.svg",    // S
    "brick-red.svg",      // Z
    "brick-blue.svg",     // J
    "brick-orange.svg",   // L
};
const char* const kFrameFile = "brick-frame.svg";
// The glow box (res/brick-glowing.svg): the falling piece's and the NEXT
// preview's halo, composited into a mask and painted under the (unlanded)
// bricks, over the frames. The ghost shadow does not glow (only its golden
// frame). Optional (missing file -> no glow).
const char* const kGlowFile = "brick-glowing.svg";

// The golden digit font (res/digits.svg): the beveled golden digits of the
// HUD values (SCORE / LEVEL / LINES), matching the artwork's panels. A font
// file: every digit is a full-artboard top-level layer (id "_0".."_9",
// data-name "0".."9") holding the ENTIRE digit (drop shadow, top shade and
// the screen-blended golden bevel); each layer is rasterized whole (its id
// is resolved from the file text at load). The digit textures get a
// tonemapping baked in at rasterization — a per-channel tone curve
// (kDigitToneR/G/B) — so the values sit in the artwork's gold, the same hue
// as the painted labels. Each digit is pre-rendered ONCE, at init, into a
// fixed kDigitTexSize x kDigitTexSize texture with a mip chain (rasterize
// Digits) — the SVG is never re-rasterized on resize; the digit height on
// screen derives from the LEVEL value area: SCORE and LINES draw at
// kDigitBigFrac x kDigitHFrac of it, LEVEL at kDigitHFrac (drawValue's
// kDigitWFrac width cap only shrinks pathological long values).
const char* const kDigitsFile = "digits.svg";
constexpr float kDigitsW = 360.149f, kDigitsH = 530.688f;  // the shared artboard
// The pre-rendered digit texture's size (square; the whole artboard maps
// onto it, and drawValue's quad carries the artboard's aspect, so the
// non-uniform bake nets out to a uniform on-screen mapping).
constexpr int kDigitTexSize = 256;
// The tonemap: a per-channel piecewise-linear tone curve (input -> output,
// 0..1, monotonic), baked pixel-wise at rasterization. A color-filter matrix
// can only do a per-channel affine, which cannot crush the shadows and keep
// the body on the labels' gold at once. The art carries its own white-hot
// highlight layer (the digits' "Highlight" sublayer); the curve maps that
// layer's near-white tones through unchanged (the last knots reach 1.0),
// shifts the golden body (p50: 185,135,20) onto a saturated orange-gold
// (~255,173,0 — red enough to read beside the painted labels instead of
// lemon), and crushes the shadow end for contrast.
constexpr float kDigitToneR[][2] = { {0.000f, 0.000f}, {0.180f, 0.100f},
                                     {0.450f, 0.520f}, {0.650f, 0.950f},
                                     {0.725f, 1.000f}, {1.000f, 1.000f} };
constexpr float kDigitToneG[][2] = { {0.000f, 0.000f}, {0.120f, 0.050f},
                                     {0.300f, 0.300f}, {0.529f, 0.680f},
                                     {0.750f, 0.840f}, {0.940f, 1.000f} };
constexpr float kDigitToneB[][2] = { {0.000f, 0.000f}, {0.040f, 0.000f},
                                     {0.078f, 0.000f}, {0.300f, 0.260f},
                                     {0.600f, 0.480f}, {0.870f, 1.000f} };
constexpr int kDigitToneN = 6;  // knots per channel table
constexpr float kDigitHFrac = 0.66f;
// SCORE and LINES draw their digits 10% larger than the LEVEL size.
constexpr float kDigitBigFrac = 1.10f;
// SCORE and LINES sit 1/20 of a digit height lower in their slot.
constexpr float kDigitDropFrac = 0.05f;
constexpr float kDigitWFrac = 0.95f;

// The shared SVG viewBox of the brick and frame art (user units). The
// rasterized textures map this box onto the board cell's pixel size.
constexpr float kSvgW = 220.0f, kSvgH = 219.0f;

// The glow SVG's viewBox is 300x300 (its gem matches the 220x219 brick art,
// centered, with the blurred halo extending past it). The glow box texture
// covers the viewBox expanded by kGlowMargin units on every side (kGlowSpan
// = 300 + 2*kGlowMargin), so the blur tails are not clipped (the tails reach
// ~2.6 sigma past the box edge, well under the margin); per cell it is
// drawn cw*kGlowSpan/kSvgW x ch*kGlowSpan/kSvgH, centered on the cell.
constexpr float kGlowView = 300.0f;
constexpr float kGlowMargin = 15.0f;
constexpr float kGlowSpan = kGlowView + 2.0f * kGlowMargin;

// The popping sparklemask effect (the flame glow's upgrade): every
// kSparklePeriod seconds a wave of sparkles pops up — one under EACH cube of
// each live glow shape (the falling piece's and the NEXT preview's cubes),
// each a random cached sparklemask (a "Firebase N" + "Sparkles N" pair of
// res/brick-glowing.svg, N = 1..3), randomly mirrored, scaling up from
// kSparkleScaleMin toward kSparkleScaleMax with the exponential
// kSparkleScaleMax - B*exp(-A*t) (B = max - min, so it starts exactly at
// kSparkleScaleMin and never quite reaches the max) while its opacity decays
// as exp(-kSparkleFadeA*t), living for kSparkleLife seconds. Each sparkle
// rides its cube: its center is refreshed from the shape's per-cell centers
// every frame, so it moves with the piece (falls, slides, rotates) and
// finishes its life in place once the shape is gone. The pool holds
// ceil(kSparkleLife / kSparklePeriod) waves (4 with the defaults) of up to
// kMaxSparklePoints sparkles each, so once it is full the newest wave
// replaces the oldest.
constexpr float kSparklePeriod   = 0.1f;   // s between waves
constexpr float kSparkleLife     = 0.4f;   // s per sparkle
constexpr float kSparkleScaleMin = 0.5f;   // spawn scale (fraction of natural)
constexpr float kSparkleScaleMax = 1.2f;   // asymptotic scale
constexpr float kSparkleScaleA   = 10.0f;  // 1/s — the scale's exp rate
constexpr float kSparkleFadeA    = 7.5f;   // 1/s — the opacity's exp rate

// The emission points of one wave: the falling piece's 4 cubes plus the NEXT
// preview's 4 (the maximum — a shape's glow may be missing, then the wave is
// smaller).
constexpr size_t kMaxSparklePoints = 8;

// The sparklemask layer pairs of res/brick-glowing.svg (top-level <g> nodes,
// addressed by id; each pair is rasterized into one cached sparklemask).
const char* const kSparkleFirebase[3] = {"Firebase_1", "Firebase_2", "Firebase_3"};
const char* const kSparkleSparkles[3] = {"Sparkles_1", "Sparkles_2", "Sparkles_3"};

// The sparkle effect's randomness (which mask pops under each cube, its
// mirror).
std::mt19937& sparkleRng() {
    static std::mt19937 rng{std::random_device{}()};
    return rng;
}

// The glow layer's brightness multiplier on top of the flicker's alpha: the
// single constant layer draws at 1.5x — half of the old three-layer stack's
// summed brightness (three copies of the same flicker, additively blended).
// drawQuad clamps alpha to [0,1], so the flicker's top saturates, exactly
// like the stack's did.
constexpr float kGlowBrightness = 1.5f;

// The glow's per-frame opacity: a fire-like flicker — several INCOMMENSURATE
// sine waves summed together (no common period), so the result is smooth but
// never repeats, with the slow waves drifting the brightness and the fast
// ones licking at it. Range ~[0.23, 0.97].
float glowFlicker(float t) {
    const float f = 0.60f
                  + 0.050f * sinf(t *  3.10f + 0.90f)
                  + 0.120f * sinf(t *  7.10f)
                  + 0.090f * sinf(t * 12.70f + 1.30f)
                  + 0.060f * sinf(t * 19.30f + 4.10f)
                  + 0.045f * sinf(t * 29.70f + 2.60f);
    return std::clamp(f, 0.0f, 1.0f);
}

// The directory containing the executable, with a trailing path separator
// (empty when it cannot be determined). Replaces the old bx::Dir::Executable
// lookup.
std::string exeDir() {
    char buf[4096];
#if defined(__linux__)
    const ssize_t n = readlink("/proc/self/exe", buf, sizeof(buf) - 1);
    if (n > 0) {
        buf[n] = 0;
        const char* sl = strrchr(buf, '/');
        if (sl) return std::string(buf, (size_t)(sl + 1 - buf));
    }
#elif defined(__APPLE__)
    uint32_t sz = sizeof(buf);
    if (_NSGetExecutablePath(buf, &sz) == 0) {
        char resolved[4096];
        if (realpath(buf, resolved)) {
            const char* sl = strrchr(resolved, '/');
            if (sl) return std::string(resolved, (size_t)(sl + 1 - resolved));
        }
    }
#elif defined(_WIN32)
    if (GetModuleFileNameA(nullptr, buf, (DWORD)sizeof(buf)) > 0) {
        const char* sl = strrchr(buf, '\\');
        if (sl) return std::string(buf, (size_t)(sl + 1 - buf));  // keep the separator
    }
#endif
    return std::string();
}

// Decode a PNG file (looked up by the caller) into a premultiplied-N32
// SkImage. Returns nullptr on any failure.
sk_sp<SkImage> decodePng(const std::string& path) {
    sk_sp<const SkData> data = SkData::MakeFromFileName(path.c_str());
    if (!data) return nullptr;
    std::unique_ptr<SkCodec> codec = SkCodec::MakeFromData(std::move(data));
    if (!codec) return nullptr;
    const SkISize d = codec->dimensions();
    SkImageInfo info = SkImageInfo::MakeN32Premul(d.width(), d.height(),
                                                  SkColorSpace::MakeSRGB());
    std::vector<uint8_t> buf((size_t)info.width() * info.height() * 4);
    if (codec->getPixels(info, buf.data(), info.minRowBytes()) != SkCodec::kSuccess) {
        return nullptr;
    }
    SkPixmap pm(info, buf.data(), info.minRowBytes());
    return SkImages::RasterFromPixmapCopy(pm);
}

// Parse one SVG file (looked up by the caller) into an SkSVGDOM; the DOM is
// parsed once and pre-rendered once at init (Renderer::rasterizeBricks).
// Returns nullptr on any failure. The
// container size pins the DOM's viewport to its viewBox (the frame SVG
// carries no width/height attributes; the bricks declare the same box in
// absolute units, where the call is a no-op; the glow SVG declares the 300x300
// box, passed in by the caller).
sk_sp<SkSVGDOM> parseSvg(const std::string& path, float vw, float vh) {
    std::unique_ptr<SkFILEStream> stream = SkFILEStream::Make(path.c_str());
    if (!stream) return nullptr;
    sk_sp<SkSVGDOM> dom = SkSVGDOM::MakeFromStream(*stream);
    if (!dom) return nullptr;
    dom->setContainerSize(SkSize::Make(vw, vh));
    return dom;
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

// Piecewise-linear tone curve lookup over a 0..1 knot table (the digit
// tonemap's per-channel curve; the table is a flat [][2] array of
// input/output knots).
float digitToneCurve(const float* tab, float v) {
    for (int i = 1; i < kDigitToneN; i++) {
        if (v <= tab[2 * i]) {
            const float x0 = tab[2 * i - 2], x1 = tab[2 * i];
            const float y0 = tab[2 * i - 1], y1 = tab[2 * i + 1];
            return x1 > x0 ? y0 + (v - x0) * (y1 - y0) / (x1 - x0)
                           : y1;
        }
    }
    return tab[2 * kDigitToneN - 1];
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
//      and the RG353M panel), NOT artwork geometry; the band heights they
//      are applied to come from the layout at runtime (frameBands()), so
//      this function stays valid for any artwork.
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

// The common texture setup: the font atlas, the field artwork, the
// brick/frame SVG raster cache and the digit textures — all uploaded
// through gr() (the overlay's context).
bool Renderer::initTextures() {
    // Font atlas: build the 128x72 RGBA8 (white glyphs + white strip) into a
    // CPU buffer, then upload it as a raster SkImage. The glyphs are either
    // fully opaque white or fully transparent, so straight == premultiplied
    // and the N32Premul upload is lossless.
    std::vector<uint8_t> atlasData((size_t)ATLAS_W * ATLAS_H * 4);
    buildAtlas(atlasData.data(), ATLAS_W, ATLAS_H);
    SkImageInfo ainfo = SkImageInfo::MakeN32Premul(ATLAS_W, ATLAS_H,
                                                   SkColorSpace::MakeSRGB());
    SkPixmap apm(ainfo, atlasData.data(), ATLAS_W * 4);
    m_fontAtlas = SkImages::RasterFromPixmapCopy(apm);
    if (!m_fontAtlas) {
        fprintf(stderr, "[tetris] font atlas creation failed\n");
        return false;
    }

    loadFieldImage();
    loadBricks();
    // Pre-render every SVG texture ONCE, sized for the window zoomed to the
    // full screen (power-of-two dimensions, mipmapped): no resize ever
    // re-renders an SVG again. Also sets m_refPxPerUnit — the scale the glow
    // masks compose at (buildScene), keeping them size-independent too.
    rasterizeBricks();
    loadDigits();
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
    m_glowPiece.mask = nullptr;
    m_glowNext.mask = nullptr;
    m_fontAtlas = nullptr;
    m_fieldTex = nullptr;
    m_brickImgs.clear();
    m_frameImg = nullptr;
    m_digitImgs.clear();
    m_glowBoxImg = nullptr;
    m_glowBoxImgNext = nullptr;
    m_sparkleImgs.clear();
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
    m_quads.clear();
    m_frameQuads.clear();
    m_brickQuads.clear();
    m_nextQuads.clear();
    m_ghostQuads.clear();
    m_pieceQuads.clear();
    m_digitQuads.clear();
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

    // Trilinear (bilinear + mipmaps) for the field photo layer. It draws
    // its texture's full rect per quad, so kFast_SrcRectConstraint is
    // edge-safe (the texture's clamp-to-edge wrap handles the sub-texel taps
    // at the border) — and required, because the strict constraint drops the
    // mipmaps: SkCanvas.h, "kStrict_SrcRectConstraint disables the use of
    // mipmaps and anisotropic filtering".
    const SkSamplingOptions kTrilinear(SkFilterMode::kLinear, SkMipmapMode::kLinear);

    bool submitted = false;
    // 1) Field background first (it is below everything).
    if (m_fieldTex) {
        std::vector<Quad> fv;
        drawField(fv, pw, ph);
        for (const Quad& q : fv)
            drawQuad(canvas, q, m_fieldTex.get(), kTrilinear,
                     SkCanvas::kFast_SrcRectConstraint);
        submitted = true;
    }
    // 2) The golden frames around the fallen bricks — behind ALL bricks.
    //    Bilinear (strict) like every pass but the field: mip-filtered
    //    sampling on the ANGLE/D3D11 path re-triggers the field's black
    //    coverage wedge (see the digits pass's note).
    if (m_frameOk && m_frameImg && !m_frameQuads.empty()) {
        for (const Quad& q : m_frameQuads) {
            drawQuad(canvas, q, m_frameImg.get(), SkFilterMode::kLinear);
        }
        submitted = true;
    }
    // 3) Brick gems: the locked cells (the NEXT preview's gems are drawn
    //    over the NEXT glow, in its own pass below).
    if (m_bricksOk && !m_brickQuads.empty()) {
        for (const Quad& q : m_brickQuads) {
            SkImage* tex = (q.tex >= 0 && q.tex < (int)m_brickImgs.size())
                               ? m_brickImgs[q.tex].get() : nullptr;
            if (!tex) continue;
            // Bilinear (strict): the gems are pre-rendered once at the
            // fullscreen reference (rasterizeBricks), so a resize never
            // re-rasterizes — but mip-filtered SAMPLING would re-trigger
            // the ANGLE coverage wedge (see the digits pass's note).
            drawQuad(canvas, q, tex, SkFilterMode::kLinear);
        }
        submitted = true;
    }
    // 4) The ghost's golden frame (the shadow): where the shadow was painted —
    //    over the fallen stack, under the falling piece, which overlaps the
    //    frame it is about to land on. The shadow does not glow.
    if (m_frameOk && m_frameImg && !m_ghostQuads.empty()) {
        for (const Quad& q : m_ghostQuads) {
            drawQuad(canvas, q, m_frameImg.get(), SkFilterMode::kLinear);
        }
        submitted = true;
    }
    // 5) The glow masks (the falling piece's and the NEXT preview's halo,
    //    composited from the glow boxes in buildScene): above the frames,
    //    below the bricks. Each mask is ONE constant layer — it never slides —
    //    additively blended (kPlus), its brightness flickering like fire every
    //    frame (glowFlicker — a sum of incommensurate sines, so the brightness
    //    wanders smoothly and never repeats), scaled by kGlowBrightness (1.5x:
    //    half of the old three-layer stack's summed brightness). The glow
    //    disappears with the piece: the locked cells carry frames, never
    //    glow; the ghost shadow carries a frame, never glow. After the glow,
    //    the popping sparkles (the flame's upgrade — see kSparklePeriod) draw
    //    additively in the same pass, at the spots they spawned in.
    if (m_glowOk && m_glowBoxImg) {
        const float t = std::chrono::duration<float>(
            std::chrono::steady_clock::now() - m_glowStart).count();
        for (const GlowShape* g : { &m_glowPiece, &m_glowNext }) {
            if (!g->valid || !g->mask) continue;
            Quad q{g->rect.x0, g->rect.y0, g->rect.x1, g->rect.y1,
                   0.0f, 0.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f, -1,
                   glowFlicker(t) * kGlowBrightness};
            drawQuad(canvas, q, g->mask.get(), SkFilterMode::kLinear,
                     SkCanvas::kStrict_SrcRectConstraint,
                     SkBlendMode::kPlus);
            submitted = true;
        }
        // The sparkles: spawn due waves (one sparkle under EACH cube of each
        // live glow shape per wave; the ring pool holds
        // ceil(life/period) waves of up to kMaxSparklePoints sparkles — once
        // full the newest wave replaces the oldest), then draw the live ones:
        // scale kSparkleScaleMax - B*exp(-A*age) (starting exactly at
        // kSparkleScaleMin, asymptotically approaching kSparkleScaleMax),
        // opacity exp(-fadeA*age) (~5% at the end of life with the defaults),
        // each at its random mirror and riding its cube (the center is
        // refreshed from the shape's centers every frame, so the sparkle moves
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
            if (s.mask < 0 || s.mask >= (int)m_sparkleImgs.size()) continue;
            SkImage* tex = m_sparkleImgs[s.mask].get();
            if (!tex) continue;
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
            const float scale = kSparkleScaleMax
                - (kSparkleScaleMax - kSparkleScaleMin) * expf(-kSparkleScaleA * age);
            const float hw = s.natW * scale * 0.5f, hh = s.natH * scale * 0.5f;
            Quad q{s.cx - hw, s.cy - hh, s.cx + hw, s.cy + hh,
                   0.0f, 0.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f, -1,
                   expf(-kSparkleFadeA * age), s.flipX, s.flipY};
            drawQuad(canvas, q, tex, SkFilterMode::kLinear,
                     SkCanvas::kStrict_SrcRectConstraint, SkBlendMode::kPlus);
            submitted = true;
        }
    }
    // 6) The falling piece, over the ghost frame and its glow.
    if (m_bricksOk && !m_pieceQuads.empty()) {
        for (const Quad& q : m_pieceQuads) {
            SkImage* tex = (q.tex >= 0 && q.tex < (int)m_brickImgs.size())
                               ? m_brickImgs[q.tex].get() : nullptr;
            if (!tex) continue;
            drawQuad(canvas, q, tex, SkFilterMode::kLinear);
        }
        submitted = true;
    }
    // 7) The NEXT preview's gems, over the NEXT glow mask (the glow is below
    //    them, same as the falling piece).
    if (m_bricksOk && !m_nextQuads.empty()) {
        for (const Quad& q : m_nextQuads) {
            SkImage* tex = (q.tex >= 0 && q.tex < (int)m_brickImgs.size())
                               ? m_brickImgs[q.tex].get() : nullptr;
            if (!tex) continue;
            drawQuad(canvas, q, tex, SkFilterMode::kLinear);
        }
        submitted = true;
    }
    // 8) Text/HUD (font atlas). When the brick SVGs are missing the brick
    //    cells land here too (solid quads from the atlas's white strip).
    if (!m_quads.empty()) {
        for (const Quad& q : m_quads) {
            drawQuad(canvas, q, m_fontAtlas.get(), SkFilterMode::kNearest);
        }
        submitted = true;
    }
    // 9) The golden HUD digits (res/digits.svg's digit layers — the values
    //    of SCORE / LEVEL / LINES; drawValue falls back to the font atlas's
    //    dot-matrix digits when the file is missing, so the two never mix).
    //    The digit textures are pre-rendered once at init (fixed 256x256 —
    //    power of two, mip chain: rasterizeDigits) — already size-independent
    //    like the brick/effect textures, and 256px is several times the
    //    digits' on-screen height even at a 4K fullscreen. They still draw
    //    BILINEARLY: on the ANGLE/D3D11 path, having mip-filtered layers in
    //    the frame made the field quad's shared triangle edge rasterize with
    //    a thin diagonal coverage gap — a clear-colour "lens" wedge over the
    //    field (Windows-only; bilinear on either layer removed it). The
    //    digits are small smooth glyphs, so bilinear is visually
    //    indistinguishable. NOTE: the wedge was confirmed to reappear when
    //    the brick/frame/glow/sparkle passes sampled trilinearly — they all
    //    draw BILINEARLY now (strict), like the digits. Their textures keep
    //    the mip chains (one-time cost) for backends — or an ANGLE fix —
    //    where mip-filtered sampling is safe; flipping a pass back to
    //    trilinear is then a one-line change.
    if (m_digitsOk && !m_digitQuads.empty()) {
        for (const Quad& q : m_digitQuads) {
            SkImage* tex = (q.tex >= 0 && q.tex < (int)m_digitImgs.size())
                               ? m_digitImgs[q.tex].get() : nullptr;
            if (!tex) continue;
            drawQuad(canvas, q, tex, SkFilterMode::kLinear);
        }
        submitted = true;
    }
    canvas->restore();
    return submitted;
}

// Screenshot: 4-byte pixels (RGBA premultiplied; the alpha is 255 everywhere,
// so premultiplied == straight); we write a 24-bit BMP (B G R order).
static void writeBmp(const char* path, uint32_t w, uint32_t h, uint32_t pitch,
                     const uint8_t* data, bool yflip, bool isBgra) {
    uint32_t rowBytes = w * 3;
    uint32_t pad = (4 - (rowBytes % 4)) % 4;
    uint32_t stride = rowBytes + pad;
    uint32_t dataSize = stride * h;
    FILE* f = fopen(path, "wb");
    if (!f) { fprintf(stderr, "[tetris] cannot open %s for writing\n", path); return; }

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
                row[x * 3 + 1] = p[1];
                row[x * 3 + 2] = p[0];
            }
        }
        fwrite(row.data(), 1, stride, f);
    }
    fclose(f);
    fprintf(stderr, "[tetris] saved screenshot %ux%u -> %s\n", w, h, path);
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

// y0 = bottom, y1 = top (world y grows up). v grows down in the texture.
// grow (world units, per side) inflates the quad so adjacent solid quads
// overlap by 2*grow in screen space — see kSolidGrowPx. Only pass it for
// solid quads (the uniform white strip makes the stretch invisible).
void Renderer::addQuad(std::vector<Quad>& v, float x0, float y0, float x1, float y1,
                       const UVRect& uv, float r, float g, float b, float grow, int t) {
    x0 -= grow;
    y0 -= grow;
    x1 += grow;
    y1 += grow;
    v.push_back({x0, y0, x1, y1, uv.u0, uv.v0, uv.u1, uv.v1, r, g, b, t});
}

void Renderer::drawText(std::vector<Quad>& v, float x, float y, const std::string& s,
                        const RGB& c, float cell) {
    for (char ch : s) {
        char cc = ch;
        if (cc >= 'a' && cc <= 'z') cc = (char)(cc - 'a' + 'A');
        if (cc < 32 || cc > 126) cc = 32;
        addQuad(v, x, y, x + cell, y + cell, glyphUV(cc), c.r, c.g, c.b);
        x += cell;
    }
}

void Renderer::drawBrickCell(std::vector<Quad>& dst, float x0, float y0,
                             float x1, float y1, int t, const RGB& c, float grow) {
    if (m_bricksOk) {
        // The whole (texW x texH) texture, selected by the piece color.
        addQuad(dst, x0, y0, x1, y1, UVRect{0.0f, 0.0f, 1.0f, 1.0f},
                c.r, c.g, c.b, grow);
        dst.back().tex = t;
    } else {
        // No brick SVGs: solid-color quad from the font atlas's white strip.
        addQuad(m_quads, x0, y0, x1, y1, solidUV(), c.r, c.g, c.b, grow);
    }
}

// The golden frame over a cell (the frame texture, untinted). NOT inflated
// (grow = 0): the frame edges must stay aligned with the cell grid — the
// bricks' own kSolidGrowPx inflation covers the frame's inner edge instead.
void Renderer::drawFrameCell(std::vector<Quad>& dst, float x0, float y0,
                             float x1, float y1) {
    if (!m_frameOk || !m_frameImg) return;
    addQuad(dst, x0, y0, x1, y1, UVRect{0.0f, 0.0f, 1.0f, 1.0f},
            1.0f, 1.0f, 1.0f, 0.0f);
}

void Renderer::drawNext(const TetrisBackend::Cell cells[4], float bx, float by,
                        float cell, float grow) {
    for (int i = 0; i < 4; i++) {
        int dx = cells[i].x, dy = cells[i].y;
        float x0 = bx + dx * cell, x1 = bx + (dx + 1) * cell;
        float yBot = by + (3 - dy) * cell, yTop = by + (4 - dy) * cell;
        RGB c = m_bricksOk ? kWhite : kColor[cells[i].color];
        drawBrickCell(m_nextQuads, x0, yBot, x1, yTop, cells[i].color, c, grow);
    }
}

void Renderer::drawValue(std::vector<Quad>& v, const RectF& slot, int value, int maxDigits,
                         float fixedH, float dropFrac) {
    if (m_digitsOk) {
        // The golden digit font: one full-artboard quad per digit (tabular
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
        const float aspect = kDigitsW / kDigitsH;
        const float sw = slot.x1 - slot.x0;
        const float ah = std::min(fixedH,
                                  sw * kDigitWFrac / ((float)text.size() * aspect));
        const float aw = ah * aspect;
        const float x0 = (slot.x0 + slot.x1) * 0.5f - (float)text.size() * aw * 0.5f;
        const float cy = (slot.y0 + slot.y1) * 0.5f - ah * dropFrac;
        for (size_t i = 0; i < text.size(); i++) {
            addQuad(m_digitQuads, x0 + (float)i * aw, cy - ah * 0.5f,
                    x0 + (float)(i + 1) * aw, cy + ah * 0.5f,
                    UVRect{0.0f, 0.0f, 1.0f, 1.0f}, 1.0f, 1.0f, 1.0f);
            m_digitQuads.back().tex = text[i] - '0';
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

void Renderer::drawOverlay(std::vector<Quad>& v, const Layout& L, const std::string& head,
                           const std::string& sub, float grow) {
    addQuad(v, L.board.x0, L.board.y0, L.board.x1, L.board.y1,
            solidUV(), kOverlayDim.r, kOverlayDim.g, kOverlayDim.b, grow);
    const float cx = (L.board.x0 + L.board.x1) * 0.5f;
    const float cy = (L.board.y0 + L.board.y1) * 0.5f;
    const float cw = (L.board.x1 - L.board.x0) / (float)W;
    const float ch = (L.board.y1 - L.board.y0) / (float)H;
    drawText(v, cx - (float)head.size() * 0.55f * cw, cy + ch, head, kOverlayHead, 1.1f * cw);
    drawText(v, cx - (float)sub.size() * 0.5f * cw, cy - ch, sub, kOverlaySub, 0.55f * cw);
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

    // Locked cells: the golden frame around each fallen brick (m_frameQuads —
    // drawn behind ALL bricks, so adjacent frames merge into one band around
    // the stack), then the brick gem itself (inflated kSolidGrowPx so
    // adjacent gems never open a rasterization crack). Empty cells stay
    // transparent so the glass bricks of the artwork show through.
    for (int y = 0; y < H; y++) {
        for (int x = 0; x < W; x++) {
            int val = s.grid[y][x];
            if (val == EMPTY) continue;
            RectF r = cellRect(x, y);
            drawFrameCell(m_frameQuads, r.x0, r.y0, r.x1, r.y1);
            RGB c = m_bricksOk ? kWhite : kColor[val];
            drawBrickCell(m_brickQuads, r.x0, r.y0, r.x1, r.y1, val, c, grow);
        }
    }

    // Ghost: the golden frame of the landing spot (m_ghostQuads — drawn over
    // the fallen bricks' gems, under the falling piece, which overlaps the
    // frame it is about to land on). Without the frame texture the ghost
    // falls back to the old dimmed gem (into m_pieceQuads, so it stays under
    // the current piece). Then the current piece (full-color gems) over both.
    if (s.pieceColor >= 0) {
        for (int i = 0; i < 4; i++) {
            int gx = s.ghost[i].x, gy = s.ghost[i].y;
            if (gy >= 0 && gy < H && gx >= 0 && gx < W && s.grid[gy][gx] == EMPTY) {
                RectF r = cellRect(gx, gy);
                if (m_frameOk) {
                    drawFrameCell(m_ghostQuads, r.x0, r.y0, r.x1, r.y1);
                } else {
                    RGB c = kColorDim[s.ghost[i].color];
                    drawBrickCell(m_pieceQuads, r.x0, r.y0, r.x1, r.y1,
                                  s.ghost[i].color, c, grow);
                }
            }
        }
        for (int i = 0; i < 4; i++) {
            int px = s.piece[i].x, py = s.piece[i].y;
            if (py >= 0 && py < H && px >= 0 && px < W) {
                RectF r = cellRect(px, py);
                RGB c = m_bricksOk ? kWhite : kColor[s.piece[i].color];
                drawBrickCell(m_pieceQuads, r.x0, r.y0, r.x1, r.y1,
                              s.piece[i].color, c, grow);
            }
        }
    }

    // Glow mask (res/brick-glowing.svg): under the falling piece, over the
    // frames, below the bricks. The mask is the additive composite of the
    // shape's glow boxes (updateGlowMask); here we collect the piece's cells
    // (the mask's rebuild key) and the world rect the mask maps to — the
    // cells' bbox inflated by the glow box's overhang past the cells
    // ((kGlowSpan/kSvgW - 1)/2 of the cell size per side). The ghost shadow
    // does not glow (only its golden frame); the NEXT preview's glow is built
    // where the preview is laid out (below).
    m_glowPiece.valid = false;
    m_glowNext.valid = false;
    if (m_glowOk && m_glowBoxImg && s.pieceColor >= 0) {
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
            updateGlowMask(g, cells, cw, ch, m_refPxPerUnit, m_glowBoxImg.get());
            // The per-cell world centers — the sparkles' emission points (one
            // spot per cube; cellRect: grid y=0 is the top row) — and the
            // cells' world bbox.
            g.centers.clear();
            float x0 = 0.0f, x1 = 0.0f, y0 = 0.0f, y1 = 0.0f;
            for (size_t i = 0; i < cells.size(); i++) {
                RectF r = cellRect(cells[i].first, cells[i].second);
                g.centers.emplace_back((r.x0 + r.x1) * 0.5f, (r.y0 + r.y1) * 0.5f);
                if (i == 0) { x0 = r.x0; x1 = r.x1; y0 = r.y0; y1 = r.y1; }
                else {
                    x0 = std::min(x0, r.x0);
                    y0 = std::min(y0, r.y0);
                    x1 = std::max(x1, r.x1);
                    y1 = std::max(y1, r.y1);
                }
            }
            if (!g.mask || cells.empty()) return;
            g.rect = RectF{x0 - infX, y0 - infY, x1 + infX, y1 + infY};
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
    drawValue(m_quads, L.score, s.score, 9, digH * kDigitBigFrac, kDigitDropFrac);
    drawValue(m_quads, L.level, s.level, 3, digH);
    drawValue(m_quads, L.lines, s.lines, 4, digH * kDigitBigFrac, kDigitDropFrac);

    // NEXT preview: a 4x4 box of gems centered in the NEXT panel.
    const float nextW = L.next.x1 - L.next.x0, nextH = L.next.y1 - L.next.y0;
    const float ncell = std::min(nextW, nextH) * 0.8f / 4.0f;
    const float nbx = (L.next.x0 + L.next.x1) * 0.5f - 2.0f * ncell;
    const float nby = (L.next.y0 + L.next.y1) * 0.5f - 2.0f * ncell;
    drawNext(s.next, nbx, nby, ncell, grow);

    // The NEXT preview's glow: the same additive mask under its gems (drawn
    // in render()'s glow pass, over the panel artwork, under the gems). The
    // mask is composited from the preview-sized glow box (m_glowBoxImgNext —
    // the halo scales with the cells it glows); the cells are the preview's
    // local 4x4 coords (the mask's rebuild key). The world rect follows
    // drawNext's mapping (x: [nbx + dx*ncell, nbx + (dx+1)*ncell];
    // y: [nby + (3-dy)*ncell, nby + (4-dy)*ncell], y up in world) inflated by
    // the glow box's overhang past the cells.
    if (m_glowOk && m_glowBoxImgNext) {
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
        updateGlowMask(m_glowNext, nextCells, ncell, ncell, m_refPxPerUnit,
                       m_glowBoxImgNext.get());
        if (m_glowNext.mask) {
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
    if (s.gameOver) drawOverlay(m_quads, L, "GAME OVER", "r restart  -  q quit", grow);
    else if (s.paused) drawOverlay(m_quads, L, "PAUSED", "press p to resume", grow);
}

// Draw one scene quad into the canvas (the world CTM is already
// concatenated). The per-quad UV rect maps the quad's (grown) world rect to
// the texture rect (u/v both grow to the right/down of the texture), and the
// paint color (opaque, rgb = the modulation) multiplies the premultiplied
// texture — the same composition as the old bgfx shader (premultiplied
// texture * vertex color, src-over over the opaque clear).
//
// constraint: kStrict (the default) never samples outside src — what the font
// atlas needs so glyphs never bleed — but Skia drops the mipmaps under a
// strict constraint, so the mipmapped layers (field, bricks) draw their
// texture's full rect with kFast instead, where the border taps clamp to the
// image edge (correct, since the texture IS the image).
void Renderer::drawQuad(SkCanvas* canvas, const Quad& q, SkImage* tex,
                        SkSamplingOptions sampling,
                        SkCanvas::SrcRectConstraint constraint,
                        SkBlendMode blend) {
    if (tex == nullptr || q.x1 <= q.x0 || q.y1 <= q.y0) return;
    // The quad's texel rect (u,v in [0,1], v=0 is the texture's top) becomes
    // drawImageRect's source rect in pixel space; dst is the quad's rect in
    // world space under the y-up world CTM — the same per-vertex mapping the
    // original engine baked into vertex UVs.
    // drawImageRect places the top of src at dst.y0 in canvas space (y-down),
    // but the world CTM is y-up — mirror about the quad's center (which maps
    // the axis-aligned dst rect onto itself) so the image lands upright.
    // (A manual image shader + drawRect with the equivalent localMatrix
    // rendered wedged/truncated triangles through the GL backend;
    // drawImageRect is the canonical path and renders correctly.)
    const float tw = (float)tex->width();
    const float th = (float)tex->height();
    const SkRect src = SkRect::MakeLTRB(q.u0 * tw, q.v0 * th, q.u1 * tw, q.v1 * th);
    const SkRect dst = SkRect::MakeLTRB(q.x0, q.y0, q.x1, q.y1);
    SkPaint paint;
    paint.setBlendMode(blend);
    const int ai = (int)(std::clamp(q.a, 0.0f, 1.0f) * 255.0f);
    paint.setColor(SkColorSetARGB(ai,
                                  (int)(q.r * 255.0f), (int)(q.g * 255.0f),
                                  (int)(q.b * 255.0f)));
    const float cx = (q.x0 + q.x1) * 0.5f;
    const float cy = (q.y0 + q.y1) * 0.5f;
    canvas->save();
    // The in-place mirrors (the sparklemasks' random flip), about the quad's
    // center axes and BEFORE the y-up correction below: the rect maps onto
    // itself, so the image stays put — a y-mirror cancels the correction
    // (leaving the image vertically flipped), an x-mirror flips it
    // horizontally, both = a 180° turn.
    if (q.flipX) canvas->concat(SkMatrix::MakeAll(-1, 0, 2 * cx, 0, 0, 1, 0, 0, 1));
    if (q.flipY) canvas->concat(SkMatrix::MakeAll(1, 0, 0, 0, -1, 2 * cy, 0, 0, 1));
    canvas->concat(SkMatrix::MakeAll(1, 0, 0, 0, -1, 2 * cy, 0, 0, 1));
    canvas->drawImageRect(tex, src, dst, sampling, &paint, constraint);
    canvas->restore();
}

Layout Renderer::computeLayout(uint32_t pw, uint32_t ph) const {
    Layout L;
    const float pxPerUnit = (float)(pw < ph ? pw : ph) / 26.0f;
    const float cx = (WORLD_X0 + WORLD_X1) * 0.5f, cy = (WORLD_Y0 + WORLD_Y1) * 0.5f;
    auto wx = [&](float sx) { return cx + (sx - (float)pw * 0.5f) / pxPerUnit; };
    auto wy = [&](float sy) { return cy - (sy - (float)ph * 0.5f) / pxPerUnit; };

    if (fieldW == 0) {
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

void Renderer::loadFieldImage() {
    // The res folder is copied next to the executable; look for the image
    // there, then in the working directory (for a source-tree run).
    const std::string candidates[] = {
        exeDir() + "res/field.png",
        "res/field.png",
    };
    for (const std::string& path : candidates) {
        m_fieldTex = decodePng(path);
        if (m_fieldTex) {
            fieldW = (uint32_t)m_fieldTex->width();
            fieldH = (uint32_t)m_fieldTex->height();
            // Upload with a mip chain: the artwork is minified on screen
            // (3300x3000 -> window-sized), so the trilinear sampling needs
            // the levels to avoid shimmer. On failure keep the raster image
            // (it uploads lazily without mips; bilinear still works).
            const char* mips = "raster (mip upload failed)";
            if (sk_sp<SkImage> mip = SkImages::TextureFromImage(
                    gr(), m_fieldTex.get(), skgpu::Mipmapped::kYes)) {
                m_fieldTex = std::move(mip);
                mips = "mipmapped";
            }
            fprintf(stderr, "[tetris] field image %ux%u from %s (%s)\n",
                    fieldW, fieldH, path.c_str(), mips);
            return;
        }
    }
    fprintf(stderr, "[tetris] field image not found (looked next to the executable "
                    "and in the working directory); rendering without it\n");
}

void Renderer::loadBricks() {
    // Parse the seven brick SVGs, the frame SVG and the glow SVG into
    // SkSVGDOMs (once). The rasterization into textures happens per window
    // size in rasterizeBricks(); the DOMs are reused for every resize.
    m_svgDoms.assign(7, nullptr);
    for (int i = 0; i < 7; i++) {
        const std::string candidates[] = {
            exeDir() + std::string("res/") + kBrickFiles[i],
            std::string("res/") + kBrickFiles[i],
        };
        for (const std::string& path : candidates) {
            m_svgDoms[i] = parseSvg(path, kSvgW, kSvgH);
            if (m_svgDoms[i]) break;
        }
        if (!m_svgDoms[i]) {
            fprintf(stderr, "[tetris] brick svg %s not found (looked next to the executable "
                            "and in the working directory); using solid colors for pieces\n",
                    kBrickFiles[i]);
            m_svgDoms.clear();
            return;
        }
    }
    m_bricksOk = true;

    const std::string frameCandidates[] = {
        exeDir() + std::string("res/") + kFrameFile,
        std::string("res/") + kFrameFile,
    };
    for (const std::string& path : frameCandidates) {
        m_frameDom = parseSvg(path, kSvgW, kSvgH);
        if (m_frameDom) break;
    }
    m_frameOk = (m_frameDom != nullptr);
    if (!m_frameOk) {
        fprintf(stderr, "[tetris] frame svg %s not found (looked next to the executable "
                        "and in the working directory); the bricks render without frames\n",
                kFrameFile);
    }

    const std::string glowCandidates[] = {
        exeDir() + std::string("res/") + kGlowFile,
        std::string("res/") + kGlowFile,
    };
    for (const std::string& path : glowCandidates) {
        m_glowDom = parseSvg(path, kGlowView, kGlowView);
        if (m_glowDom) break;
    }
    m_glowOk = (m_glowDom != nullptr);
    if (!m_glowOk) {
        fprintf(stderr, "[tetris] glow svg %s not found (looked next to the executable "
                        "and in the working directory); the pieces render without the glow\n",
                kGlowFile);
    }
    fprintf(stderr, "[tetris] parsed 7 brick svgs + frame svg + glow svg: %s\n",
            m_frameOk ? "ok" : "frame missing");
}

// Parse res/digits.svg (the golden digit font) and resolve, for every digit,
// the id of its top-level layer — the whole digit that gets rasterized. The
// layers are <g id="_N" data-name="N">; the ids are read back from the file
// text so a re-export without them fails loudly instead of drawing nothing.
// A missing file or any missing digit layer is non-fatal: the values fall
// back to the dot-matrix font.
void Renderer::loadDigits() {
    const std::string candidates[] = {
        exeDir() + std::string("res/") + kDigitsFile,
        std::string("res/") + kDigitsFile,
    };
    std::string path;
    for (const std::string& c : candidates) {
        m_digitsDom = parseSvg(c, kDigitsW, kDigitsH);
        if (m_digitsDom) { path = c; break; }
    }
    if (!m_digitsDom) {
        fprintf(stderr, "[tetris] digits svg %s not found (looked next to the executable "
                        "and in the working directory); the values use the dot-matrix font\n",
                kDigitsFile);
        return;
    }
    std::ifstream f(path);
    std::ostringstream ss;
    ss << f.rdbuf();
    const std::string src = ss.str();

    // Each digit is its own top-level layer (id "_0".."_9") holding the whole
    // digit; resolve every layer's id from the file text so a re-export with
    // different ids still fails loudly instead of drawing nothing.
    m_digitLayerIds.assign(10, std::string());
    for (int d = 0; d < 10; d++) {
        const std::string tag = "<g id=\"_" + std::to_string(d) + "\"";
        if (src.find(tag) == std::string::npos) continue;
        m_digitLayerIds[d] = "_" + std::to_string(d);
    }
    bool all = true;
    for (int d = 0; d < 10; d++) all = all && !m_digitLayerIds[d].empty();
    m_digitsOk = all;
    if (!all) {
        fprintf(stderr, "[tetris] digits svg %s: a digit layer (\"_0\"..\"_9\") "
                        "was not found; the values use the dot-matrix font\n",
                kDigitsFile);
        return;
    }
    // Pre-render the digits ONCE (fixed 256x256 mipmapped textures) — the
    // SVG is never re-rasterized on resize (the old per-resize rasterization
    // made every window resize pay for ten full-artboard SVG renders).
    rasterizeDigits();
}

// Pre-render the golden digits into fixed kDigitTexSize x kDigitTexSize
// textures (once, at init — NOT on resize; the digit quads map the whole
// texture, so nothing about the textures depends on the window size). Each
// digit's top-level layer is rendered with the shared artboard mapped onto
// the square (drawValue's quad carries the artboard's aspect, so the
// non-uniform bake nets out to a uniform on-screen mapping), with the
// per-channel tone curve (kDigitToneR/G/B) baked in pixel-wise so the digits
// sit in the artwork's label gold with white-hot bevel highlights. The
// raster image is then uploaded with a mip chain (the digit pass samples it
// trilinearly — the digits are minified on small windows); on a mipmap
// upload failure the raster image is kept (bilinear still works).
//
// The per-digit CPU work is heavy: the SVG's feGaussianBlur filters cost
// ~150 ms per digit at 256x256 (the CPU blur engine), which sequentially
// stalled the startup path for ~1.6 s — the first synchronous (resize)
// frame's present handshake timed out behind it. The parsed DOM is
// read-only for rendering (digits.svg has no <text> nodes; the only mutable
// state in Skia's SVG module is the text-shaping cache), so the ten digits
// rasterize CONCURRENTLY — one digit per worker thread, round-robin — and
// only the (cheap) mip-chain GPU upload stays on this thread. A worker that
// throws leaves its digit empty: the values fall back to the dot-matrix
// font, as for any rasterization failure.
void Renderer::rasterizeDigits() {
    const auto tStart = std::chrono::steady_clock::now();
    m_digitImgs.assign(10, nullptr);
    const float* const tone[3] = { kDigitToneR[0], kDigitToneG[0],
                                   kDigitToneB[0] };
    // The baked pixels, per digit (empty = failed / not rendered).
    std::vector<std::vector<uint8_t>> baked(10);

    auto renderDigit = [&](size_t d) {
        const SkImageInfo info = SkImageInfo::MakeN32Premul(
            kDigitTexSize, kDigitTexSize, SkColorSpace::MakeSRGB());
        sk_sp<SkSurface> surf = SkSurfaces::Raster(info);
        if (!surf) return;
        SkCanvas* c = surf->getCanvas();
        c->clear(SK_ColorTRANSPARENT);
        // The shared artboard maps onto the whole square texture.
        c->scale((float)kDigitTexSize / kDigitsW,
                 (float)kDigitTexSize / kDigitsH);
        SkSVGPresentationContext pctx;
        m_digitsDom->renderNode(c, pctx, m_digitLayerIds[d].c_str());
        // Bake the tone curve into the pixels: unpremultiply each RGB
        // channel, map it through the curve, premultiply again, and copy
        // the result into its own texture. kN32Premul's byte order is
        // platform-dependent — B,G,R,A in memory on Linux/Windows, but
        // R,G,B,A on Apple platforms (there kN32 IS kRGBA_8888, Skia's
        // SK_PMCOLOR_BYTE_ORDER(R,G,B,A)) — so resolve each channel's
        // byte from the color type. A fixed 2-k indexing ran the R and B
        // curves swapped on Mac, turning the golden digits olive.
        const bool rgbaOrder = info.colorType() == kRGBA_8888_SkColorType;
        const int chByte[3] = { rgbaOrder ? 0 : 2, 1, rgbaOrder ? 2 : 0 };
        const size_t rowB = (size_t)kDigitTexSize * 4;
        std::vector<uint8_t> px(rowB * kDigitTexSize);
        if (!surf->readPixels(info, px.data(), rowB, 0, 0)) return;
        for (uint8_t* p = px.data(), *end = p + px.size(); p < end; p += 4) {
            const int a = p[3];
            if (!a) continue;
            const float af = a / 255.0f;
            uint8_t out[4];
            out[3] = (uint8_t)a;
            for (int k = 0; k < 3; k++) {
                const float v = (p[chByte[k]] / 255.0f) / af;
                const float t = digitToneCurve(tone[k], v);
                int o = std::lround(t * af * 255.0f);
                out[chByte[k]] = (uint8_t)(o > 255 ? 255 : o);
            }
            p[0] = out[0];
            p[1] = out[1];
            p[2] = out[2];
            p[3] = out[3];
        }
        baked[d] = std::move(px);
    };

    const unsigned hw = std::thread::hardware_concurrency();
    const size_t nthreads = std::min<size_t>(10, hw ? hw : 1);
    std::vector<std::thread> workers;
    workers.reserve(nthreads);
    for (size_t t = 0; t < nthreads; t++) {
        workers.emplace_back([&, t] {
            for (size_t d = t; d < 10; d += nthreads) {
                try {
                    renderDigit(d);
                } catch (...) {
                    // Leave the digit empty: the dot-matrix fallback covers
                    // it (the per-digit check below reports it).
                }
            }
        });
    }
    for (std::thread& w : workers) w.join();

    // The GPU uploads (mip chains) on this thread — ~2 ms each, negligible.
    const size_t rowB = (size_t)kDigitTexSize * 4;
    for (int d = 0; d < 10; d++) {
        if (baked[d].empty()) continue;
        const SkImageInfo info = SkImageInfo::MakeN32Premul(
            kDigitTexSize, kDigitTexSize, SkColorSpace::MakeSRGB());
        const SkPixmap pm(info, baked[d].data(), rowB);
        sk_sp<SkImage> img = SkImages::RasterFromPixmapCopy(pm);
        if (!img) continue;
        // Upload with a mip chain (like the field image); keep the raster
        // image when the mipmap upload fails.
        if (sk_sp<SkImage> mip = SkImages::TextureFromImage(
                gr(), img.get(), skgpu::Mipmapped::kYes)) {
            img = std::move(mip);
        }
        m_digitImgs[d] = std::move(img);
    }
    for (int d = 0; d < 10 && m_digitsOk; d++) {
        if (!m_digitImgs[d]) {
            fprintf(stderr, "[tetris] digit %d rasterization failed at %dx%d; "
                            "the values use the dot-matrix font\n",
                    d, kDigitTexSize, kDigitTexSize);
            m_digitsOk = false;
        }
    }
    fprintf(stderr, "[tetris] digit textures: 10 x %dx%dx4 mipmapped in %.0f ms "
                    "(%zu worker threads)\n",
            kDigitTexSize, kDigitTexSize,
            std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - tStart).count(),
            nthreads);
}

// Rasterize the parsed SVG DOMs ONCE (at init) into textures sized for the
// game window zoomed to the FULL SCREEN (the primary monitor's size —
// fullscreenSize). The GPU-drawn textures (bricks, frame, sparklemasks) get
// each dimension rounded UP to the next power of two (po2Up) and a mip
// chain; the two glow BOXES keep their exact reference size — they are the
// masks' composition source, whose pixel geometry depends on the box-to-cell
// ratio (updateGlowMask), and they are never GPU textures. Everything is
// size-independent: no window resize ever re-renders an SVG (the old per-
// resize rasterization stalled drag-resizes for 15-45 ms per step, and the
// textures stretched between settles artifacted when the window grew).
// Smaller windows would sample the reduced (lower) mip levels on a backend
// where mip-filtered sampling is safe (on ANGLE/D3D11 every pass but the
// field draws bilinearly — mip-filtered sampling re-triggers the field's
// black coverage wedge, see the render() pass notes); a window larger than
// the reference magnifies the base level (still smooth, no re-render).
// Also sets m_refPxPerUnit — the scale the glow masks compose at
// (buildScene), so they are size-independent too. A rasterization failure
// degrades to the solid-color fallback (bricks) / no frames / no glow.
void Renderer::rasterizeBricks() {
    if (!m_bricksOk && !m_frameOk && !m_glowOk) return;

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

    auto rasterize = [&](const SkSVGDOM* dom) -> sk_sp<SkImage> {
        if (!dom) return nullptr;
        SkImageInfo info = SkImageInfo::MakeN32Premul(texW, texH,
                                                      SkColorSpace::MakeSRGB());
        sk_sp<SkSurface> surf = SkSurfaces::Raster(info);
        if (!surf) return nullptr;
        SkCanvas* c = surf->getCanvas();
        c->clear(SK_ColorTRANSPARENT);
        // Map the SVG's 220x219 viewBox onto the texture.
        c->scale((float)texW / kSvgW, (float)texH / kSvgH);
        dom->render(c);
        return surf->makeImageSnapshot();
    };
    // Upload with a mip chain. The draw passes sample BILINEARLY on the
    // ANGLE/D3D11 path (mip-filtered sampling re-triggers the field's black
    // coverage wedge — see the render() pass notes), so the chains are not
    // sampled there; they are kept for backends — or an ANGLE fix — where
    // trilinear is safe. Keep the raster image when the upload fails
    // (bilinear still works).
    auto mipped = [&](sk_sp<SkImage> img) -> sk_sp<SkImage> {
        if (!img) return img;
        if (sk_sp<SkImage> mip = SkImages::TextureFromImage(
                gr(), img.get(), skgpu::Mipmapped::kYes))
            return mip;
        return img;
    };

    if (m_bricksOk) {
        m_brickImgs.assign(7, nullptr);
        for (int i = 0; i < 7; i++) {
            m_brickImgs[i] = mipped(rasterize(m_svgDoms[i].get()));
            if (!m_brickImgs[i]) {
                fprintf(stderr, "[tetris] brick svg rasterization failed at %dx%d; "
                                "using solid colors for pieces\n", texW, texH);
                m_brickImgs.clear();
                m_bricksOk = false;
                break;
            }
        }
    }
    if (m_frameOk) {
        m_frameImg = mipped(rasterize(m_frameDom.get()));
        if (!m_frameImg) {
            fprintf(stderr, "[tetris] frame svg rasterization failed at %dx%d; "
                            "the bricks render without frames\n", texW, texH);
            m_frameOk = false;
        }
    }
    // The golden digits are NOT rasterized here anymore: they are pre-rendered
    // once, at init, into fixed 256x256 mipmapped textures (rasterizeDigits),
    // so a window resize never re-renders the digits' SVG.
    // The glow box: the same density as the brick art (the glow SVG's gem
    // matches the 220x219 brick box, centered), over the kGlowSpan-wide box
    // (the viewBox + margin), at the fullscreen reference — at the EXACT
    // (rounded) pixel size, NOT power-of-two: the box is the COMPOSITION
    // source of the glow masks, whose pixel geometry is the box size against
    // the cell pixel size (updateGlowMask) — a po2 round-up (67.5 -> 128)
    // would nearly double the box relative to the cells, overlapping the
    // halos ~2x and distorting the composited fire. The box is never a GPU
    // texture, so po2 buys nothing. The masks composite from it at
    // m_refPxPerUnit (buildScene) — size-independent, no resize invalidation.
    if (m_glowOk) {
        // Only the "Firebase 0" layer of the file is the glow mask (the rest
        // of the file are the sparkle effect's layers, below): renderNode
        // draws it as if it were the root's only child — same user space and
        // the same top-level <defs> filters as the full render.
        SkSVGPresentationContext pctx;
        const int gwTex = std::max(1, (int)std::lround(cwPx * kGlowSpan / kSvgW));
        const int ghTex = std::max(1, (int)std::lround(chPx * kGlowSpan / kSvgH));
        SkImageInfo info = SkImageInfo::MakeN32Premul(gwTex, ghTex,
                                                      SkColorSpace::MakeSRGB());
        sk_sp<SkSurface> surf = SkSurfaces::Raster(info);
        if (surf) {
            SkCanvas* c = surf->getCanvas();
            c->clear(SK_ColorTRANSPARENT);
            // Map the SVG box [-kGlowMargin, kGlowView+kGlowMargin] onto the
            // texture (the translate puts SVG (0,0) at the margin).
            c->scale((float)gwTex / kGlowSpan, (float)ghTex / kGlowSpan);
            c->translate(kGlowMargin, kGlowMargin);
            m_glowDom->renderNode(c, pctx, "Firebase_0");
            // Stays a raster image: it is the COMPOSITION source of the glow
            // masks (updateGlowMask draws it into a raster surface), never
            // drawn on the GPU directly — no mip chain needed.
            m_glowBoxImg = surf->makeImageSnapshot();
        }
        if (!m_glowBoxImg) {
            fprintf(stderr, "[tetris] glow svg rasterization failed at %dx%d; "
                            "the pieces render without the glow\n", gwTex, ghTex);
            m_glowOk = false;
        }
        // The sparklemasks: each "Firebase N" + "Sparkles N" pair (N = 1..3)
        // rendered into ONE cached image — two renderNode calls on the same
        // canvas (both layers share the 300x300 user space and the top-level
        // <defs> filters), with the same box mapping as the glow box above.
        // The pairs' content fills the box (measured: the alpha bbox spans
        // ~78% of it, centered), so a sparkle drawn centered on a cube's
        // center pops under that cube as-is. The NEXT preview draws these
        // scaled down (drawQuad maps the texture onto the target rect), so
        // one board-sized set serves both.
        m_sparkleImgs.assign(3, nullptr);
        for (int i = 0; i < 3; i++) {
            SkImageInfo sinfo = SkImageInfo::MakeN32Premul(gwTex, ghTex,
                                                           SkColorSpace::MakeSRGB());
            sk_sp<SkSurface> ssurf = SkSurfaces::Raster(sinfo);
            if (!ssurf) continue;
            SkCanvas* c = ssurf->getCanvas();
            c->clear(SK_ColorTRANSPARENT);
            c->scale((float)gwTex / kGlowSpan, (float)ghTex / kGlowSpan);
            c->translate(kGlowMargin, kGlowMargin);
            m_glowDom->renderNode(c, pctx, kSparkleFirebase[i]);
            m_glowDom->renderNode(c, pctx, kSparkleSparkles[i]);
            // The sparklemasks ARE drawn on the GPU (additively) — upload
            // with a mip chain like the bricks (bilinear on ANGLE/D3D11,
            // see the render() pass notes).
            m_sparkleImgs[i] = mipped(ssurf->makeImageSnapshot());
            if (!m_sparkleImgs[i]) {
                fprintf(stderr, "[tetris] sparklemask %d rasterization failed "
                                "at %dx%d; the sparkles will not pop\n",
                        i + 1, gwTex, ghTex);
            }
        }
    }
    // The NEXT preview's glow box, rasterized at the preview's cell size AT
    // THE FULLSCREEN REFERENCE: the NEXT cells are smaller than the board
    // cells, so reusing the board-sized box would make the NEXT halo
    // proportionally too big. Same mapping as above (the gem in the glow SVG
    // matches the 220x219 brick art, centered). EXACT sizes, not
    // power-of-two — same reason as the board's box: it is the NEXT mask's
    // composition source, never a GPU texture.
    m_glowBoxImgNext = nullptr;
    if (m_glowOk) {
        SkSVGPresentationContext pctx;
        const float ncell = std::min(L.next.x1 - L.next.x0, L.next.y1 - L.next.y0)
                            * 0.8f / 4.0f;
        const float ncellPx = ncell * pxPerUnit;
        const int gwnTex = std::max(1, (int)std::lround(ncellPx * kGlowSpan / kSvgW));
        const int ghnTex = std::max(1, (int)std::lround(ncellPx * kGlowSpan / kSvgH));
        SkImageInfo info = SkImageInfo::MakeN32Premul(gwnTex, ghnTex,
                                                      SkColorSpace::MakeSRGB());
        sk_sp<SkSurface> surf = SkSurfaces::Raster(info);
        if (surf) {
            SkCanvas* c = surf->getCanvas();
            c->clear(SK_ColorTRANSPARENT);
            c->scale((float)gwnTex / kGlowSpan, (float)ghnTex / kGlowSpan);
            c->translate(kGlowMargin, kGlowMargin);
            m_glowDom->renderNode(c, pctx, "Firebase_0");
            m_glowBoxImgNext = surf->makeImageSnapshot();
        }
        if (!m_glowBoxImgNext) {
            fprintf(stderr, "[tetris] glow svg rasterization failed at %dx%d "
                            "(next box); the NEXT preview renders without the glow\n",
                    gwnTex, ghnTex);
        }
    }
    fprintf(stderr, "[tetris] svg textures pre-rendered once at the fullscreen "
                    "reference (%ux%u): bricks/frame %dx%d, mipmapped\n",
            rw, rh, texW, texH);
}

// (Re)build one glow mask (see the declaration in renderer.h). The mask is
// the ADDITIVE (kPlus) composite of the shape's glow boxes: overlapping
// glows merge into a maximum color (yellow over yellow stays yellow, over
// white becomes white) with the semi-transparent blur edges accumulating
// gradually — the mask is white inside the shape, yellow-to-transparent at
// its edges. Cached per cell-set: the falling piece moves one row per drop
// step and the ghost with it, so the mask rebuilds only when the shape's
// cells actually change (rotation / new piece). The pxPerUnit passed in is
// the fullscreen reference scale (m_refPxPerUnit), so the mask is
// size-independent: a resize never rebuilds it.
void Renderer::updateGlowMask(GlowShape& g, const std::vector<std::pair<int, int>>& cells,
                              float cw, float ch, float pxPerUnit, const SkImage* box) {
    if (cells == g.cells && g.mask) return;  // unchanged shape: keep the cache
    g.cells = cells;
    g.mask = nullptr;
    if (cells.empty() || !box) return;

    // The cells' bounding box (grid coords, y down).
    int bx0 = cells[0].first, bx1 = cells[0].first;
    int by0 = cells[0].second, by1 = cells[0].second;
    for (const auto& c : cells) {
        bx0 = std::min(bx0, c.first);
        bx1 = std::max(bx1, c.first);
        by0 = std::min(by0, c.second);
        by1 = std::max(by1, c.second);
    }
    const float boxW = (float)box->width();
    const float boxH = (float)box->height();
    const float cwPx = cw * pxPerUnit, chPx = ch * pxPerUnit;
    // The mask canvas spans the union of the glow boxes: from the leftmost
    // box's left edge to the rightmost box's right edge (same in y).
    const int mw = std::max(1, (int)std::ceil((bx1 - bx0) * cwPx + boxW));
    const int mh = std::max(1, (int)std::ceil((by1 - by0) * chPx + boxH));
    SkImageInfo info = SkImageInfo::MakeN32Premul(mw, mh, SkColorSpace::MakeSRGB());
    sk_sp<SkSurface> surf = SkSurfaces::Raster(info);
    if (!surf) return;
    SkCanvas* c = surf->getCanvas();
    c->clear(SK_ColorTRANSPARENT);
    // The mask's origin: the leftmost/topmost box's top-left corner. Each
    // box is centered on its cell (cell size cw/ch, box size boxW/boxH).
    const float offX = (bx0 + 0.5f) * cwPx - boxW * 0.5f;
    const float offY = (by0 + 0.5f) * chPx - boxH * 0.5f;
    const SkRect src = SkRect::MakeWH(boxW, boxH);
    SkPaint paint;
    paint.setBlendMode(SkBlendMode::kPlus);  // additive: the max-color merge
    for (const auto& cell : cells) {
        const float dx = (cell.first + 0.5f) * cwPx - offX - boxW * 0.5f;
        const float dy = (cell.second + 0.5f) * chPx - offY - boxH * 0.5f;
        c->drawImageRect(box, src, SkRect::MakeXYWH(dx, dy, boxW, boxH),
                         SkSamplingOptions(SkFilterMode::kLinear), &paint,
                         SkCanvas::kStrict_SrcRectConstraint);
    }
    g.mask = surf->makeImageSnapshot();
}

// Spawn one wave of sparkles (see the declaration): one under EACH cube of
// each live glow shape, written into the ring pool starting at the cursor
// (m_sparkleSpawned, advanced per sparkle — so a full pool's oldest wave is
// replaced by the newest one). The mask (0..2) and the mirror are random per
// sparkle. The wave pops at the cube's center — under it (the glow pass draws
// below the gems), like fire rising from the cube itself — and is tagged with
// the shape (0: piece, 1: NEXT) and cell index it rides, so the draw pass can
// move it along with the cube. A wave with no live cube spawns nothing (the
// caller's wave counter still advances).
void Renderer::spawnSparkleWave(float t, size_t pool) {
    if (m_sparkleImgs.empty()) return;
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
        s.mask = (int)(rng() % m_sparkleImgs.size());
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
void Renderer::drawField(std::vector<Quad>& v, uint32_t pw, uint32_t ph) {
    const ArtworkView av = artworkView(pw, ph);
    const float pxPerUnit = (float)(pw < ph ? pw : ph) / 26.0f;
    const float cx = (WORLD_X0 + WORLD_X1) * 0.5f;
    const float cy = (WORLD_Y0 + WORLD_Y1) * 0.5f;
    // The artwork's screen corners -> world corners. drawQuad mirrors the
    // image about the quad's center (v = 0 is the texture's top), so the
    // image's top (artwork row 0, screen y = av.top) lands on the quad's
    // world-top edge (y1) and its bottom on y0 — the same convention as
    // before the frame zoom; the zoom only moves/enlarges this rect.
    const float x0 = cx + (av.left - (float)pw * 0.5f) / pxPerUnit;
    const float x1 = cx + (av.left + (float)FIELD_W * av.scale
                            - (float)pw * 0.5f) / pxPerUnit;
    const float yTop = cy - (av.top - (float)ph * 0.5f) / pxPerUnit;
    const float yBot = cy - (av.top + (float)FIELD_H * av.scale
                            - (float)ph * 0.5f) / pxPerUnit;
    const UVRect full{0.0f, 0.0f, 1.0f, 1.0f};
    addQuad(v, x0, yBot, x1, yTop, full, 1.0f, 1.0f, 1.0f);
}

}  // namespace tetris::frontend
