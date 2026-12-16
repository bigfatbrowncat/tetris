// Renderer implementation (Skia): the common, platform-agnostic part — the
// scene construction and the per-frame draw flow. All drawing is immediate-
// mode on a per-frame SkSurface (Ganesh): one canvas clear, then the scene's
// quads as drawRects with a per-quad UV-mapped shader modulated by a color.
// The platform-specific parts (the GrDirectContext for the platform's backend
// (Vulkan / GL-on-ANGLE / Metal), the render surface, the resize path, the
// frame handover, the present sync, the screenshot capture) live in the
// platform modules:
//   platform/cocoa/renderer.mm    Metal
//   platform/gtk/renderer.cpp     headless Vulkan (offscreen, dma-buf export)
//   platform/win32/renderer.cpp   GL (GLES) on ANGLE over the UI's D3D11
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

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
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
const ImageRect kScoreSlot {2545,  775,  3205,  975};   // SCORE value area
const ImageRect kLevelSlot {2560,  1240, 3190,  1400};  // LEVEL value area
const ImageRect kLinesSlot {2575,  1670, 3180,  1780};  // LINES value area
const ImageRect kNextSlot  {2590,  2140, 3155,  2495};  // NEXT preview area

// The seven brick SVGs (res/brick-<color>.svg), indexed by piece id (the
// same color mapping as kColor): 0 I, 1 O, 2 T, 3 S, 4 Z, 5 J, 6 L. They are
// parsed once at init (loadBricks) and rasterized into textures at the
// current board-cell pixel size on every window size change (rasterizeBricks)
// — the SVGs are the source of truth; no PNGs are shipped. The golden frame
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

// The shared SVG viewBox of the brick and frame art (user units). The
// rasterized textures map this box onto the board cell's pixel size.
constexpr float kSvgW = 220.0f, kSvgH = 219.0f;

// The glow SVG's viewBox is 240x240 (its gem matches the 220x219 brick art,
// centered, with the blurred halo extending past it). The glow box texture
// covers the viewBox expanded by kGlowMargin units on every side (kGlowSpan
// = 240 + 2*kGlowMargin), so the blur tails are not clipped; per cell it is
// drawn cw*kGlowSpan/kSvgW x ch*kGlowSpan/kSvgH, centered on the cell.
constexpr float kGlowView = 240.0f;
constexpr float kGlowMargin = 10.0f;
constexpr float kGlowSpan = kGlowView + 2.0f * kGlowMargin;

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
// parsed once and rasterized into textures at the current cell size on every
// resize (Renderer::rasterizeBricks). Returns nullptr on any failure. The
// container size pins the DOM's viewport to its viewBox (the frame SVG
// carries no width/height attributes; the bricks declare the same box in
// absolute units, where the call is a no-op; the glow SVG declares the 240x240
// box, passed in by the caller).
sk_sp<SkSVGDOM> parseSvg(const std::string& path, float vw, float vh) {
    std::unique_ptr<SkFILEStream> stream = SkFILEStream::Make(path.c_str());
    if (!stream) return nullptr;
    sk_sp<SkSVGDOM> dom = SkSVGDOM::MakeFromStream(*stream);
    if (!dom) return nullptr;
    dom->setContainerSize(SkSize::Make(vw, vh));
    return dom;
}

}  // namespace

// Screenshot: 4-byte pixels (RGBA premultiplied; the alpha is 255 everywhere,
// so premultiplied == straight); we write a 24-bit BMP (B G R order).
void writeBmp(const char* path, uint32_t w, uint32_t h, uint32_t pitch,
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

Renderer::Renderer() {}
Renderer::~Renderer() {}

bool Renderer::init(const UiWindow* win) {
    if (!platformInit(win)) return false;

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
    ok = true;
    return true;
}

void Renderer::shutdown() {
    if (!ok) return;
    // The GL backend needs its context current while the surface and the
    // GrDirectContext are destroyed (their destructors issue GL calls); the
    // other backends have nothing to do here.
    platformPreContextDestroy();
    // Release the render surface (it holds backend views into the platform's
    // resources), then the GrDirectContext (its destructor flushes and syncs
    // the outstanding GPU work on the platform device, so it must still be
    // alive), and finally the platform's own objects.
    m_surface.reset();
    m_gr.reset();
    platformShutdown();
    ok = false;
}

bool Renderer::render(const TetrisBackend::Snapshot& s, uint32_t pw, uint32_t ph) {
    if (!ok || pw == 0 || ph == 0) return false;
    if (pw != lastW || ph != lastH) {
        if (!platformResize(pw, ph)) return false;
        lastW = pw;
        lastH = ph;
        // The board cell's pixel size changed with the window: re-rasterize
        // the brick/frame SVGs into the texture cache (a no-op between sizes
        // — the cached textures are reused every frame).
        rasterizeBricks(pw, ph);
    }
    const Layout L = computeLayout(pw, ph);
    m_quads.clear();
    m_frameQuads.clear();
    m_brickQuads.clear();
    m_nextQuads.clear();
    m_ghostQuads.clear();
    m_pieceQuads.clear();
    // Per-side inflation for the solid/brick quads (world units). The scene
    // spans min(pw,ph) pixels over 26 world units (the world CTM below), so
    // kSolidGrowPx of screen space is kSolidGrowPx/scale world units.
    const float scale = (float)(pw < ph ? pw : ph) / 26.0f;
    const float grow = scale > 0.0f ? kSolidGrowPx / scale : 0.0f;
    buildScene(L, s, grow, scale);

    // Per-frame view setup (the Metal nextDrawable + surface wrap; the GL
    // context bind). Must run before the canvas is obtained: it (re)creates
    // m_surface.
    platformPrepareView();
    if (!m_surface) return false;
    SkCanvas* canvas = m_surface->getCanvas();

    // Clear to the background (the same 0x101018 as the window bg / GTK CSS).
    canvas->drawColor(SkColorSetARGB(0xFF, 0x10, 0x10, 0x18), SkBlendMode::kSrc);

    // World CTM: the window center maps to world (13,13) with min(pw,ph)/26
    // px per world unit, and world y grows up (hence the -scale on y). This
    // is the Skia equivalent of the old ortho projection.
    SkMatrix world;
    world.setTranslate((float)pw * 0.5f, (float)ph * 0.5f);
    world.preScale(scale, -scale);
    world.preTranslate(-13.0f, -13.0f);
    canvas->save();
    canvas->concat(world);

    // Trilinear (bilinear + mipmaps) for the two photo layers. Both draw
    // their texture's full rect per quad, so kFast_SrcRectConstraint is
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
    //    below the bricks, with the fire-like flicker (a sum of incommensurate
    //    sines — smooth but random-looking). The glow disappears with the
    //    piece: the locked cells carry frames, never glow; the ghost shadow
    //    carries a frame, never glow.
    if (m_glowOk && m_glowBoxImg) {
        const float t = std::chrono::duration<float>(
            std::chrono::steady_clock::now() - m_glowStart).count();
        const float flick = glowFlicker(t);
        for (const GlowShape* g : { &m_glowPiece, &m_glowNext }) {
            if (!g->valid || !g->mask) continue;
            Quad q{g->rect.x0, g->rect.y0, g->rect.x1, g->rect.y1,
                   0.0f, 0.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f, -1, flick};
            drawQuad(canvas, q, g->mask.get(), SkFilterMode::kLinear);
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
    canvas->restore();
    return submitted;
}

void Renderer::endFrame() {
    if (!ok) return;
    // flushAndSubmit, not flush: in this Skia (Ganesh, post-GrDrawingManager split)
    // flush() only RECORDS the ops into the current backend command buffer; a separate
    // submit() is required to send the work to the GPU queue (GrDirectContext.h).
    // With flush() alone the Vulkan queue was only submitted by Skia's internal
    // 100-render-pass safety cap (kMaxRenderPassesBeforeFlush), so the scene image
    // (and its dma-buf) updated once per ~100 frames instead of every frame.
    static uint32_t s_endFrameCount = 0;
    static bool s_abandonedLogged = false;
    if (m_gr) {
        auto fr = m_gr->flushAndSubmit();
        ++s_endFrameCount;
        if (!fr.fSuccess) {
            fprintf(stderr, "[tetris] endFrame #%u: flushAndSubmit FAILED\n",
                    s_endFrameCount);
        }
        if (m_gr->abandoned() && !s_abandonedLogged) {
            s_abandonedLogged = true;
            fprintf(stderr, "[tetris] endFrame #%u: context ABANDONED\n",
                    s_endFrameCount);
        }
    }
    platformPresentFrame();
}

void Renderer::syncPresent() {
    if (!ok) return;
    platformSyncPresent();
}

void Renderer::requestScreenShot(const char* path) {
    if (!ok) return;
    platformRequestScreenShot(path);
}

void Renderer::platformRequestScreenShot(const char* path) {
    // Default capture: read the surface back through Skia. Correct for the
    // offscreen-image platforms (headless Vulkan on Linux). The Metal
    // platform OVERRIDES this — reading the drawable render target through
    // Skia's readPixels flushes it through the drawing manager, and any
    // failure there abandons the whole GrDirectContext (black screen after),
    // so Metal reads its drawable texture back with its own blit instead.
    if (!m_surface) { fprintf(stderr, "[tetris] screenshot: no surface\n"); return; }
    sk_sp<SkImage> snap = m_surface->makeImageSnapshot();
    if (!snap) { fprintf(stderr, "[tetris] screenshot: makeImageSnapshot() null\n"); return; }
    SkImageInfo info = snap->imageInfo();
    std::vector<uint8_t> px((size_t)info.width() * info.height() * 4);
    if (!snap->readPixels(info, px.data(), info.minRowBytes(), 0, 0)) {
        fprintf(stderr, "[tetris] screenshot: readPixels failed\n");
        return;
    }
    // kBGRA_8888 and kN32 are both B,G,R,A bytes on little-endian.
    const bool bgra = info.colorType() == kBGRA_8888_SkColorType ||
                      info.colorType() == kN32_SkColorType;
    writeBmp(path, (uint32_t)info.width(), (uint32_t)info.height(),
             (uint32_t)info.width() * 4, px.data(), /*yflip=*/false, /*isBgra=*/bgra);
}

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

void Renderer::drawValue(std::vector<Quad>& v, const RectF& slot, int value, int maxDigits) {
    const std::string text = std::to_string(value);
    const float sw = slot.x1 - slot.x0, sh = slot.y1 - slot.y0;
    // Cell: half the panel's height, but never wider than the panel for the
    // worst-case digit count (so a long score shrinks instead of overflowing).
    const float cell = std::min(sh * 0.5f, sw * 0.9f / (float)maxDigits);
    const float w = (float)text.size() * cell;
    drawText(v, (slot.x0 + slot.x1) * 0.5f - w * 0.5f,
             (slot.y0 + slot.y1) * 0.5f - cell * 0.5f, text, kValue, cell);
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

void Renderer::buildScene(const Layout& L, const TetrisBackend::Snapshot& s, float grow,
                          float pxPerUnit) {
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
            updateGlowMask(g, cells, cw, ch, pxPerUnit, m_glowBoxImg.get());
            if (!g.mask || cells.empty()) return;
            // The cells' world bbox (cellRect: grid y=0 is the top row).
            float x0 = cellRect(cells[0].first, cells[0].second).x0;
            float x1 = x0 + cw, y0 = cellRect(cells[0].first, cells[0].second).y0;
            float y1 = y0 + ch;
            for (const auto& c : cells) {
                RectF r = cellRect(c.first, c.second);
                x0 = std::min(x0, r.x0);
                y0 = std::min(y0, r.y0);
                x1 = std::max(x1, r.x1);
                y1 = std::max(y1, r.y1);
            }
            g.rect = RectF{x0 - infX, y0 - infY, x1 + infX, y1 + infY};
            g.valid = true;
        };
        fillGlow(m_glowPiece, pieceCells);
    }

    // HUD values: gold text centered in the artwork's right-side panels
    // (the labels are part of the artwork itself).
    drawValue(m_quads, L.score, s.score, 9);
    drawValue(m_quads, L.level, s.level, 3);
    drawValue(m_quads, L.lines, s.lines, 4);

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
        updateGlowMask(m_glowNext, nextCells, ncell, ncell, pxPerUnit,
                       m_glowBoxImgNext.get());
        if (m_glowNext.mask) {
            const float x0 = nbx + dx0 * ncell;
            const float x1 = nbx + (dx1 + 1) * ncell;
            const float y0 = nby + (3 - dy1) * ncell;
            const float y1 = nby + (4 - dy0) * ncell;
            m_glowNext.rect = RectF{x0 - infXN, y0 - infYN, x1 + infXN, y1 + infYN};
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
                        SkCanvas::SrcRectConstraint constraint) {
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
    const int ai = (int)(std::clamp(q.a, 0.0f, 1.0f) * 255.0f);
    paint.setColor(SkColorSetARGB(ai,
                                  (int)(q.r * 255.0f), (int)(q.g * 255.0f),
                                  (int)(q.b * 255.0f)));
    const float cy = (q.y0 + q.y1) * 0.5f;
    canvas->save();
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

    // The artwork's screen rect (contain-fit + centered, as drawField).
    const float imgAspect = (float)fieldW / (float)fieldH;
    const float winAspect = (float)pw / (float)ph;
    float dw, dh;
    if (winAspect > imgAspect) { dh = (float)ph; dw = (float)ph * imgAspect; }
    else { dw = (float)pw; dh = (float)pw / imgAspect; }
    const float sx0 = ((float)pw - dw) * 0.5f;
    const float sy0 = ((float)ph - dh) * 0.5f;
    // An image rect (top-left origin, y down) to a world rect (y up).
    auto mapRect = [&](const ImageRect& r) {
        const float x0 = wx(sx0 + (float)r.x0 * (dw / (float)FIELD_W));
        const float x1 = wx(sx0 + (float)r.x1 * (dw / (float)FIELD_W));
        const float yTop = wy(sy0 + (float)r.y0 * (dh / (float)FIELD_H));
        const float yBot = wy(sy0 + (float)r.y1 * (dh / (float)FIELD_H));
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
                    m_gr.get(), m_fieldTex.get(), skgpu::Mipmapped::kYes)) {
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

// Rasterize the parsed SVG DOMs into textures at the board cell's current
// pixel size (the cell's world size under the world CTM: min(pw,ph)/26 px
// per world unit). Re-run on every window size change; the raster SkImages
// are cached and the GPU backend uploads each once, so the per-frame cost
// stays a plain textured draw. A rasterization failure degrades to the
// solid-color fallback (bricks) / no frames.
void Renderer::rasterizeBricks(uint32_t pw, uint32_t ph) {
    if (!m_bricksOk && !m_frameOk && !m_glowOk) return;

    // The cell's pixel size at this window size.
    const Layout L = computeLayout(pw, ph);
    const float pxPerUnit = (float)(pw < ph ? pw : ph) / 26.0f;
    const float cwPx = (L.board.x1 - L.board.x0) / (float)W * pxPerUnit;
    const float chPx = (L.board.y1 - L.board.y0) / (float)H * pxPerUnit;
    const int texW = std::max(1, (int)std::lround(cwPx));
    const int texH = std::max(1, (int)std::lround(chPx));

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

    if (m_bricksOk) {
        m_brickImgs.assign(7, nullptr);
        for (int i = 0; i < 7; i++) {
            m_brickImgs[i] = rasterize(m_svgDoms[i].get());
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
        m_frameImg = rasterize(m_frameDom.get());
        if (!m_frameImg) {
            fprintf(stderr, "[tetris] frame svg rasterization failed at %dx%d; "
                            "the bricks render without frames\n", texW, texH);
            m_frameOk = false;
        }
    }
    // The glow box: the same density as the brick art (the glow SVG's gem
    // matches the 220x219 brick box, centered), over the kGlowSpan-wide box
    // (the viewBox + margin), so the texture is (kGlowSpan/kSvgW x
    // kGlowSpan/kSvgH) times the brick texture's size. The glow masks are
    // rasterized at the cell size too: drop them (the cells key no longer
    // matches) so buildScene rebuilds them at the new size.
    m_glowPiece.cells.clear();
    m_glowPiece.mask = nullptr;
    m_glowPiece.valid = false;
    m_glowNext.cells.clear();
    m_glowNext.mask = nullptr;
    m_glowNext.valid = false;
    if (m_glowOk) {
        const int gwTex = std::max(1, (int)std::lround(texW * kGlowSpan / kSvgW));
        const int ghTex = std::max(1, (int)std::lround(texH * kGlowSpan / kSvgH));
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
            m_glowDom->render(c);
            m_glowBoxImg = surf->makeImageSnapshot();
        }
        if (!m_glowBoxImg) {
            fprintf(stderr, "[tetris] glow svg rasterization failed at %dx%d; "
                            "the pieces render without the glow\n", gwTex, ghTex);
            m_glowOk = false;
        }
        // The NEXT preview's glow box, at the preview's cell size (the NEXT
        // gems are smaller than board cells, so the halo must be
        // proportionally smaller — same SVG box mapping, smaller texture).
        const float ncell = std::min(L.next.x1 - L.next.x0, L.next.y1 - L.next.y0)
                            * 0.8f / 4.0f;
        const float ncellPx = ncell * pxPerUnit;
        const int gwnTex = std::max(1, (int)std::lround(ncellPx * kGlowSpan / kSvgW));
        const int ghnTex = std::max(1, (int)std::lround(ncellPx * kGlowSpan / kSvgH));
        SkImageInfo ninfo = SkImageInfo::MakeN32Premul(gwnTex, ghnTex,
                                                       SkColorSpace::MakeSRGB());
        sk_sp<SkSurface> nsurf = SkSurfaces::Raster(ninfo);
        if (nsurf) {
            SkCanvas* c = nsurf->getCanvas();
            c->clear(SK_ColorTRANSPARENT);
            c->scale((float)gwnTex / kGlowSpan, (float)ghnTex / kGlowSpan);
            c->translate(kGlowMargin, kGlowMargin);
            m_glowDom->render(c);
            m_glowBoxImgNext = nsurf->makeImageSnapshot();
        }
        if (!m_glowBoxImgNext) {
            fprintf(stderr, "[tetris] glow svg rasterization failed at %dx%d; "
                            "the NEXT preview renders without the glow\n",
                    gwnTex, ghnTex);
            m_glowBoxImgNext = nullptr;
        }
    }
    // The NEXT preview's glow box, rasterized at the preview's cell size: the
    // NEXT cells are smaller than the board cells, so reusing the board-sized
    // box would make the NEXT halo proportionally too big. Same mapping as
    // above (the gem in the glow SVG matches the 220x219 brick art, centered).
    m_glowBoxImgNext = nullptr;
    if (m_glowOk) {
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
            m_glowDom->render(c);
            m_glowBoxImgNext = surf->makeImageSnapshot();
        }
        if (!m_glowBoxImgNext) {
            fprintf(stderr, "[tetris] glow svg rasterization failed at %dx%d "
                            "(next box); the NEXT preview renders without the glow\n",
                    gwnTex, ghnTex);
        }
    }
}

// (Re)build one glow mask (see the declaration in renderer.h). The mask is
// the ADDITIVE (kPlus) composite of the shape's glow boxes: overlapping
// glows merge into a maximum color (yellow over yellow stays yellow, over
// white becomes white) with the semi-transparent blur edges accumulating
// gradually — the mask is white inside the shape, yellow-to-transparent at
// its edges. Cached per cell-set: the falling piece moves one row per drop
// step and the ghost with it, so the mask rebuilds only when the shape's
// cells actually change (rotation / new piece / resize).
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

// Contain-fit: the image keeps its aspect and touches left+right or
// top+bottom, centered in the window. The world CTM maps the 26x26 world
// (center (13,13)) to the window with min(pw,ph)/26 px per world unit, so the
// image's screen-space half-extents become world half-extents by dividing by
// that scale.
void Renderer::drawField(std::vector<Quad>& v, uint32_t pw, uint32_t ph) {
    const float imgAspect = (float)fieldW / (float)fieldH;
    const float winAspect = (float)pw / (float)ph;
    float dw, dh;  // image size in window pixels
    if (winAspect > imgAspect) { dh = (float)ph; dw = (float)ph * imgAspect; }
    else { dw = (float)pw; dh = (float)pw / imgAspect; }
    const float pxPerUnit = (float)(pw < ph ? pw : ph) / 26.0f;
    const float hw = dw * 0.5f / pxPerUnit, hh = dh * 0.5f / pxPerUnit;
    const float cx = (WORLD_X0 + WORLD_X1) * 0.5f;
    const float cy = (WORLD_Y0 + WORLD_Y1) * 0.5f;
    const UVRect full{0.0f, 0.0f, 1.0f, 1.0f};
    addQuad(v, cx - hw, cy - hh, cx + hw, cy + hh, full, 1.0f, 1.0f, 1.0f);
}

}  // namespace tetris::frontend
