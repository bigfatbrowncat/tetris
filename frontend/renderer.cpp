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
#include <codec/SkCodec.h>
#include <core/SkData.h>
#include <gpu/ganesh/SkImageGanesh.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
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

// The seven brick textures (res/brick-<color>.png), indexed by piece id
// (the same color mapping as kColor): 0 I, 1 O, 2 T, 3 S, 4 Z, 5 J, 6 L.
const char* const kBrickFiles[7] = {
    "brick-teal.png",     // I
    "brick-yellow.png",   // O
    "brick-violet.png",   // T
    "brick-green.png",    // S
    "brick-red.png",      // Z
    "brick-blue.png",     // J
    "brick-orange.png",   // L
};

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
    }
    const Layout L = computeLayout(pw, ph);
    m_quads.clear();
    m_brickQuads.clear();
    // Per-side inflation for the solid/brick quads (world units). The scene
    // spans min(pw,ph) pixels over 26 world units (the world CTM below), so
    // kSolidGrowPx of screen space is kSolidGrowPx/scale world units.
    const float scale = (float)(pw < ph ? pw : ph) / 26.0f;
    const float grow = scale > 0.0f ? kSolidGrowPx / scale : 0.0f;
    buildScene(L, s, grow);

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
    // 2) Brick gems: locked cells, ghost, current piece, NEXT preview. Each
    //    gem is its own mipmapped texture (q.t), so one gem's mip chain can
    //    never bleed into a neighbour the way an atlas's would.
    if (m_bricksOk && !m_brickQuads.empty()) {
        for (const Quad& q : m_brickQuads) {
            drawQuad(canvas, q, m_brickTexs[q.t].get(), kTrilinear,
                     SkCanvas::kFast_SrcRectConstraint);
        }
        submitted = true;
    }
    // 3) Text/HUD (font atlas). When the brick images are missing the brick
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

void Renderer::drawBrickCell(float x0, float y0, float x1, float y1, int t,
                             const RGB& c, float grow) {
    if (m_bricksOk) {
        // Full-rect UVs: each piece is its own (mipmapped) texture, so the
        // quad samples the whole gem image; t selects which one.
        addQuad(m_brickQuads, x0, y0, x1, y1, UVRect{0.0f, 0.0f, 1.0f, 1.0f},
                c.r, c.g, c.b, grow, t);
    } else {
        // No brick images: solid-color quad from the font atlas's white strip.
        addQuad(m_quads, x0, y0, x1, y1, solidUV(), c.r, c.g, c.b, grow);
    }
}

void Renderer::drawNext(const TetrisBackend::Cell cells[4], float bx, float by,
                        float cell, float grow) {
    for (int i = 0; i < 4; i++) {
        int dx = cells[i].x, dy = cells[i].y;
        float x0 = bx + dx * cell, x1 = bx + (dx + 1) * cell;
        float yBot = by + (3 - dy) * cell, yTop = by + (4 - dy) * cell;
        RGB c = m_bricksOk ? kWhite : kColor[cells[i].color];
        drawBrickCell(x0, yBot, x1, yTop, cells[i].color, c, grow);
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

    // Locked cells as brick gems; empty cells stay transparent so the
    // glass bricks of the artwork show through. Inflated (kSolidGrowPx) so
    // adjacent gems never open a rasterization crack.
    for (int y = 0; y < H; y++) {
        for (int x = 0; x < W; x++) {
            int val = s.grid[y][x];
            if (val == EMPTY) continue;
            RectF r = cellRect(x, y);
            RGB c = m_bricksOk ? kWhite : kColor[val];
            drawBrickCell(r.x0, r.y0, r.x1, r.y1, val, c, grow);
        }
    }

    // Ghost (darkened gem) first, current piece (full-color gem) over it.
    if (s.pieceColor >= 0) {
        for (int i = 0; i < 4; i++) {
            int gx = s.ghost[i].x, gy = s.ghost[i].y;
            if (gy >= 0 && gy < H && gx >= 0 && gx < W && s.grid[gy][gx] == EMPTY) {
                RectF r = cellRect(gx, gy);
                RGB c = kColorDim[s.ghost[i].color];
                drawBrickCell(r.x0, r.y0, r.x1, r.y1, s.ghost[i].color, c, grow);
            }
        }
        for (int i = 0; i < 4; i++) {
            int px = s.piece[i].x, py = s.piece[i].y;
            if (py >= 0 && py < H && px >= 0 && px < W) {
                RectF r = cellRect(px, py);
                RGB c = m_bricksOk ? kWhite : kColor[s.piece[i].color];
                drawBrickCell(r.x0, r.y0, r.x1, r.y1, s.piece[i].color, c, grow);
            }
        }
    }

    // HUD values: gold text centered in the artwork's right-side panels
    // (the labels are part of the artwork itself).
    drawValue(m_quads, L.score, s.score, 9);
    drawValue(m_quads, L.level, s.level, 3);
    drawValue(m_quads, L.lines, s.lines, 4);

    // NEXT preview: a 4x4 box of gems centered in the NEXT panel.
    const float nextW = L.next.x1 - L.next.x0, nextH = L.next.y1 - L.next.y0;
    const float ncell = std::min(nextW, nextH) * 0.8f / 4.0f;
    drawNext(s.next, (L.next.x0 + L.next.x1) * 0.5f - 2.0f * ncell,
             (L.next.y0 + L.next.y1) * 0.5f - 2.0f * ncell, ncell, grow);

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
    paint.setColor(SkColorSetARGB(0xFF,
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
    // Decode the seven brick textures; each becomes its own GPU texture with
    // a full mip chain (SkImages::TextureFromImage). Per-piece textures (not
    // one packed atlas) keep one gem's mip levels from bleeding into a
    // neighbour at coarse LODs — adjacent atlas cells share mip texels.
    std::vector<sk_sp<SkImage>> texs(7);
    for (int i = 0; i < 7; i++) {
        const std::string candidates[] = {
            exeDir() + std::string("res/") + kBrickFiles[i],
            std::string("res/") + kBrickFiles[i],
        };
        sk_sp<SkImage> img;
        for (const std::string& path : candidates) {
            img = decodePng(path);
            if (img) break;
        }
        if (!img) {
            fprintf(stderr, "[tetris] brick %s not found (looked next to the executable "
                            "and in the working directory); using solid colors for pieces\n",
                    kBrickFiles[i]);
            return;
        }
        texs[i] = SkImages::TextureFromImage(m_gr.get(), img.get(),
                                             skgpu::Mipmapped::kYes);
        if (!texs[i]) {
            fprintf(stderr, "[tetris] brick %s mip upload failed; using the raster image\n",
                    kBrickFiles[i]);
            texs[i] = std::move(img);
        }
    }
    m_brickTexs = std::move(texs);
    m_bricksOk = true;
    fprintf(stderr, "[tetris] brick gems %ux%u x7 (mipmapped, trilinear)\n",
            (uint32_t)m_brickTexs[0]->width(), (uint32_t)m_brickTexs[0]->height());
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
