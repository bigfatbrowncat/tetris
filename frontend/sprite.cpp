// Sprite / Node implementation (Skia): the texture caches (the loaders and the
// one-time rasterizations), the animation timelines, and the Node draw call
// (the per-quad UV mapping, the y-up mirror and the flip matrices that used
// to live in Renderer::drawQuad).
#include "sprite.h"

#include "font.h"

#include <SkColor.h>
#include <SkColorSpace.h>
#include <SkColorType.h>
#include <SkData.h>
#include <SkMatrix.h>
#include <SkPaint.h>
#include <SkPixmap.h>
#include <SkRect.h>
#include <SkSize.h>
#include <SkStream.h>
#include <SkSurface.h>
#include <codec/SkCodec.h>
#include <core/SkData.h>
#include <gpu/ganesh/SkImageGanesh.h>
#include <modules/svg/include/SkSVGRenderContext.h>  // SkSVGPresentationContext

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <memory>
#include <sstream>
#include <thread>
#include <vector>

#if defined(__linux__)
#include <unistd.h>
#elif defined(__APPLE__)
#include <mach-o/dyld.h>
#include <cstdlib>
#elif defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX  // keep windows.h from defining min/max macros
#endif
#include <windows.h>
#endif

namespace tetris::frontend {
namespace {

// The directory containing the executable, with a trailing path separator
// (empty when it cannot be determined). The res/ files are looked up here
// first, then in the working directory (a source-tree run).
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

/// The res/ lookup paths of one resource file: next to the executable first,
/// then the working directory.
std::vector<std::string> resPaths(const std::string& file) {
    return { exeDir() + "res/" + file, "res/" + file };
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
// parsed once and pre-rendered once at init. Returns nullptr on any
// failure. The container size pins the DOM's viewport to its viewBox (the
// frame SVG carries no width/height attributes; the bricks declare the
// same box in absolute units, where the call is a no-op; the glow SVG
// declares the 300x300 box, passed in by the caller).
sk_sp<SkSVGDOM> parseSvg(const std::string& path, float vw, float vh) {
    std::unique_ptr<SkFILEStream> stream = SkFILEStream::Make(path.c_str());
    if (!stream) return nullptr;
    sk_sp<SkSVGDOM> dom = SkSVGDOM::MakeFromStream(*stream);
    if (!dom) return nullptr;
    dom->setContainerSize(SkSize::Make(vw, vh));
    return dom;
}

/// Parse the first existing candidate path of `file` (see resPaths) into an
/// SVG DOM pinned to the given viewBox; nullptr when none parsed.
sk_sp<SkSVGDOM> parseSvgRes(const std::string& file, float vw, float vh) {
    for (const std::string& path : resPaths(file)) {
        sk_sp<SkSVGDOM> dom = parseSvg(path, vw, vh);
        if (dom) return dom;
    }
    return nullptr;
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

// Upload an image with a mip chain; keep the raster image when the upload
// fails (bilinear still works). The mip-filtered SAMPLING is a per-pass
// decision (the sprites draw bilinearly on the ANGLE/D3D11 path — the chains
// are kept for backends where trilinear is safe).
sk_sp<SkImage> mipped(GrDirectContext* gr, sk_sp<SkImage> img) {
    if (!img) return img;
    if (sk_sp<SkImage> mip = SkImages::TextureFromImage(
            gr, img.get(), skgpu::Mipmapped::kYes))
        return mip;
    return img;
}

// The seven brick SVGs (res/brick-<color>.svg), indexed by piece id (the
// same color mapping as kColor): 0 I, 1 O, 2 T, 3 S, 4 Z, 5 J, 6 L. They are
// parsed once at init and pre-rendered once at init at the fullscreen
// reference size, mipmapped — the SVGs are the source of truth; no PNGs
// are shipped. The golden frame around the fallen bricks / the ghost shadow
// is res/brick-frame.svg.
const char* const kBrickFiles[7] = {
    "brick-teal.svg",     // I
    "brick-yellow.svg",  // O
    "brick-violet.svg", // T
    "brick-green.svg",   // S
    "brick-red.svg",     // Z
    "brick-blue.svg",    // J
    "brick-orange.svg",  // L
};
const char* const kFrameFile = "brick-frame.svg";
// The glow SVG (res/brick-glowing.svg): the glow box ("Firebase 0"), the three
// sparklemask layer pairs and the fire flicker's source. Optional (missing file
// -> no glow, no sparkles).
const char* const kGlowFile = "brick-glowing.svg";

// The sparklemask layer pairs of res/brick-glowing.svg (top-level <g> nodes,
// addressed by id; each pair is rasterized into one cached sparklemask).
const char* const kSparkleFirebase[3] = { "Firebase_1", "Firebase_2", "Firebase_3" };
const char* const kSparkleSparkles[3] = { "Sparkles_1", "Sparkles_2", "Sparkles_3" };

// The golden digit font (res/digits.svg): a font file — every digit is a
// full-artboard top-level layer (id "_0".."_9", data-name "0".."9") holding the
// ENTIRE digit (drop shadow, top shade and the screen-blended golden
// bevel); each layer is rasterized whole (its id is resolved from the file
// text at load).
const char* const kDigitsFile = "digits.svg";
// The pre-rendered digit texture's size (square; the whole artboard maps
// onto it, and the Node's bounds carry the artboard's aspect, so the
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

// The sparkle effect's timeline constants: the scale starts exactly at
// kSparkleScaleMin and asymptotically approaches kSparkleScaleMax with the
// exponential kSparkleScaleMax - B*exp(-A*t) (B = max - min), while the opacity
// decays as exp(-kSparkleFadeA*t) (~5% at the end of life with the defaults).
constexpr float kSparkleScaleMin = 0.5f;   // spawn scale (fraction of natural)
constexpr float kSparkleScaleMax = 1.2f;  // asymptotic scale
constexpr float kSparkleScaleA   = 10.0f; // 1/s — the scale's exp rate
constexpr float kSparkleFadeA   = 7.5f;  // 1/s — the opacity's exp rate

// The glow layer's brightness multiplier on top of the flicker's alpha: the
// single constant layer draws at 1.5x — half of the old three-layer stack's
// summed brightness (three copies of the same flicker, additively blended).
// Node::draw clamps alpha to [0,1], so the flicker's top saturates, exactly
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

}  // namespace

// ----------------------------------------------------------------------------
//  FontAtlasSprite
// ----------------------------------------------------------------------------

bool FontAtlasSprite::load() {
    // Build the 128x72 RGBA8 (white glyphs + white strip) into a CPU
    // buffer, then upload it as a raster SkImage. The glyphs are either
    // fully opaque white or fully transparent, so straight ==
    // premultiplied and the N32Premul upload is lossless.
    std::vector<uint8_t> atlasData((size_t)ATLAS_W * ATLAS_H * 4);
    buildAtlas(atlasData.data(), ATLAS_W, ATLAS_H);
    SkImageInfo ainfo = SkImageInfo::MakeN32Premul(ATLAS_W, ATLAS_H,
                                                   SkColorSpace::MakeSRGB());
    SkPixmap apm(ainfo, atlasData.data(), ATLAS_W * 4);
    m_img = SkImages::RasterFromPixmapCopy(apm);
    return m_img != nullptr;
}

int FontAtlasSprite::glyphVariant(char c) {
    if (c < 32 || c > 127) c = ' ';
    return (int)c - 32;
}

sk_sp<SkImage> FontAtlasSprite::texture(int variant) const {
    (void)variant;
    return m_img;
}

UVRect FontAtlasSprite::sourceRect(int variant) const {
    if (variant == kSolidVariant) {
        // The solid (white) strip: 8x8 px at the strip's row.
        return { 0.0f, STRIP_Y / (float)ATLAS_H,
                 8.0f / (float)ATLAS_W, (STRIP_Y + 8) / (float)ATLAS_H };
    }
    // A character glyph, rendered as a 6x7 cell (v grows downward in the
    // texture). The glyph ink is 5px wide (atlas columns cx+1..cx+5); we sample
    // one extra empty column (cx+6) so adjacent letters get a 1px gap and
    // don't stick together.
    const int c = variant + 32;
    const int cx = (c & 15) * 8;
    const int cy = (c >> 4) * 8;
    return { (cx + 1) / (float)ATLAS_W, (cy + 1) / (float)ATLAS_H,
             (cx + 7) / (float)ATLAS_W, (cy + 8) / (float)ATLAS_H };
}

void FontAtlasSprite::release() {
    m_img = nullptr;
}

// ----------------------------------------------------------------------------
//  BrickSprite
// ----------------------------------------------------------------------------

bool BrickSprite::load() {
    // Parse the seven brick SVGs into SkSVGDOMs (once); the rasterization
    // into textures happens at the fullscreen reference size in
    // rasterize(). A missing file is non-fatal: the pieces then render as
    // solid-color quads from the font atlas.
    m_doms.assign(7, nullptr);
    for (int i = 0; i < 7; i++) {
        m_doms[i] = parseSvgRes(kBrickFiles[i], kSvgW, kSvgH);
        if (!m_doms[i]) {
            fprintf(stderr, "[tetris] brick svg %s not found (looked next to the executable "
                            "and in the working directory); using solid colors for pieces\n",
                    kBrickFiles[i]);
            m_doms.clear();
            return false;
        }
    }
    m_ok = true;  // the rasterization may still fail (rasterize)
    return true;
}

void BrickSprite::rasterize(int texW, int texH, GrDirectContext* gr) {
    m_imgs.assign(7, nullptr);
    for (int i = 0; i < 7; i++) {
        SkImageInfo info = SkImageInfo::MakeN32Premul(texW, texH,
                                                      SkColorSpace::MakeSRGB());
        sk_sp<SkSurface> surf = SkSurfaces::Raster(info);
        if (!surf) {
            fprintf(stderr, "[tetris] brick svg rasterization failed at %dx%d; "
                            "using solid colors for pieces\n", texW, texH);
            m_imgs.clear();
            m_ok = false;
            return;
        }
        SkCanvas* c = surf->getCanvas();
        c->clear(SK_ColorTRANSPARENT);
        // Map the SVG's 220x219 viewBox onto the texture.
        c->scale((float)texW / kSvgW, (float)texH / kSvgH);
        m_doms[i]->render(c);
        m_imgs[i] = mipped(gr, surf->makeImageSnapshot());
        if (!m_imgs[i]) {
            fprintf(stderr, "[tetris] brick svg rasterization failed at %dx%d; "
                            "using solid colors for pieces\n", texW, texH);
            m_imgs.clear();
            m_ok = false;
            return;
        }
    }
    m_ok = true;
}

sk_sp<SkImage> BrickSprite::texture(int variant) const {
    if (variant < 0 || variant >= (int)m_imgs.size()) return nullptr;
    return m_imgs[variant];
}

void BrickSprite::release() {
    m_imgs.clear();
    m_doms.clear();
}

// ----------------------------------------------------------------------------
//  FrameSprite
// ----------------------------------------------------------------------------

bool FrameSprite::load() {
    // Parse the frame SVG (once). A missing file is non-fatal: the bricks
    // then render without frames.
    m_dom = parseSvgRes(kFrameFile, kSvgW, kSvgH);
    if (!m_dom) {
        fprintf(stderr, "[tetris] frame svg %s not found (looked next to the executable "
                        "and in the working directory); the bricks render without frames\n",
                kFrameFile);
        return false;
    }
    m_ok = true;  // the rasterization may still fail (rasterize)
    return true;
}

void FrameSprite::rasterize(int texW, int texH, GrDirectContext* gr) {
    SkImageInfo info = SkImageInfo::MakeN32Premul(texW, texH, SkColorSpace::MakeSRGB());
    sk_sp<SkSurface> surf = SkSurfaces::Raster(info);
    if (surf) {
        SkCanvas* c = surf->getCanvas();
        c->clear(SK_ColorTRANSPARENT);
        // Map the SVG's 220x219 viewBox onto the texture.
        c->scale((float)texW / kSvgW, (float)texH / kSvgH);
        m_dom->render(c);
        m_img = mipped(gr, surf->makeImageSnapshot());
    }
    if (!m_img) {
        fprintf(stderr, "[tetris] frame svg rasterization failed at %dx%d; "
                        "the bricks render without frames\n", texW, texH);
        m_ok = false;
        return;
    }
    m_ok = true;
}

sk_sp<SkImage> FrameSprite::texture(int variant) const {
    (void)variant;
    return m_img;
}

void FrameSprite::release() {
    m_img = nullptr;
    m_dom = nullptr;
}

// ----------------------------------------------------------------------------
//  DigitSprite
// ----------------------------------------------------------------------------

bool DigitSprite::load(GrDirectContext* gr) {
    // Parse res/digits.svg (the golden digit font) and resolve, for every
    // digit, the id of its top-level layer — the whole digit that gets
    // rasterized. The layers are <g id="_N" data-name="N">; the ids are read
    // back from the file text so a re-export without them fails loudly
    // instead of drawing nothing. A missing file or any missing digit layer
    // is non-fatal: the values fall back to the dot-matrix font.
    m_dom = parseSvgRes(kDigitsFile, kArtboardW, kArtboardH);
    if (!m_dom) {
        fprintf(stderr, "[tetris] digits svg %s not found (looked next to the executable "
                        "and in the working directory); the values use the dot-matrix font\n",
                kDigitsFile);
        return false;
    }
    // Read the SVG's text back (the layer ids are resolved from it; the file
    // that parsed is the one that exists — the candidates are tried in order).
    std::string src;
    for (const std::string& path : resPaths(kDigitsFile)) {
        std::ifstream f(path);
        if (!f) continue;
        std::ostringstream ss;
        ss << f.rdbuf();
        src = ss.str();
        break;
    }

    // Each digit is its own top-level layer (id "_0".."_9") holding the whole
    // digit; resolve every layer's id from the file text so a re-export with
    // different ids still fails loudly instead of drawing nothing.
    m_layerIds.assign(10, std::string());
    for (int d = 0; d < 10; d++) {
        const std::string tag = "<g id=\"_" + std::to_string(d) + "\"";
        if (src.find(tag) == std::string::npos) continue;
        m_layerIds[d] = "_" + std::to_string(d);
    }
    bool all = true;
    for (int d = 0; d < 10; d++) all = all && !m_layerIds[d].empty();
    m_ok = all;
    if (!all) {
        fprintf(stderr, "[tetris] digits svg %s: a digit layer (\"_0\"..\"_9\") "
                        "was not found; the values use the dot-matrix font\n",
                kDigitsFile);
        return false;
    }
    // Pre-render the digits ONCE (fixed 256x256 mipmapped textures) — the
    // SVG is never re-rasterized on resize (the old per-resize rasterization
    // made every window resize pay for ten full-artboard SVG renders).
    rasterize(gr);
    return m_ok;
}

// Pre-render the golden digits into fixed kDigitTexSize x kDigitTexSize
// textures (once, at init — NOT on resize; the digit Nodes map the whole
// texture, so nothing about the textures depends on the window size). Each
// digit's top-level layer is rendered with the shared artboard mapped onto
// the square (the Node's bounds carry the artboard's aspect, so the
// non-uniform bake nets out to a uniform on-screen mapping), with the
// per-channel tone curve (kDigitToneR/G/B) baked in pixel-wise so the digits
// sit in the artwork's label gold with white-hot bevel highlights. The
// raster image is then uploaded with a mip chain; on a mipmap upload failure
// the raster image is kept (bilinear still works).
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
void DigitSprite::rasterize(GrDirectContext* gr) {
    const auto tStart = std::chrono::steady_clock::now();
    m_imgs.assign(10, nullptr);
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
        c->scale((float)kDigitTexSize / kArtboardW,
                 (float)kDigitTexSize / kArtboardH);
        SkSVGPresentationContext pctx;
        m_dom->renderNode(c, pctx, m_layerIds[d].c_str());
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
                gr, img.get(), skgpu::Mipmapped::kYes)) {
            img = std::move(mip);
        }
        m_imgs[d] = std::move(img);
    }
    for (int d = 0; d < 10 && m_ok; d++) {
        if (!m_imgs[d]) {
            fprintf(stderr, "[tetris] digit %d rasterization failed at %dx%d; "
                            "the values use the dot-matrix font\n",
                    d, kDigitTexSize, kDigitTexSize);
            m_ok = false;
        }
    }
    fprintf(stderr, "[tetris] digit textures: 10 x %dx%dx4 mipmapped in %.0f ms "
                    "(%zu worker threads)\n",
            kDigitTexSize, kDigitTexSize,
            std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - tStart).count(),
            nthreads);
}

sk_sp<SkImage> DigitSprite::texture(int variant) const {
    if (variant < 0 || variant >= (int)m_imgs.size()) return nullptr;
    return m_imgs[variant];
}

void DigitSprite::release() {
    m_imgs.clear();
    m_dom = nullptr;
}

// ----------------------------------------------------------------------------
//  FieldSprite
// ----------------------------------------------------------------------------

void FieldSprite::load(GrDirectContext* gr) {
    // The res folder is copied next to the executable; look for the image
    // there, then in the working directory (for a source-tree run).
    for (const std::string& path : resPaths("field.png")) {
        m_img = decodePng(path);
        if (m_img) {
            // Upload with a mip chain: the artwork is minified on screen
            // (3300x3000 -> window-sized), so the trilinear sampling needs
            // the levels to avoid shimmer. On failure keep the raster image
            // (it uploads lazily without mips; bilinear still works).
            const char* mips = "raster (mip upload failed)";
            if (sk_sp<SkImage> mip = SkImages::TextureFromImage(
                    gr, m_img.get(), skgpu::Mipmapped::kYes)) {
                m_img = std::move(mip);
                mips = "mipmapped";
            }
            fprintf(stderr, "[tetris] field image %ux%u from %s (%s)\n",
                    (uint32_t)m_img->width(), (uint32_t)m_img->height(),
                    path.c_str(), mips);
            return;
        }
    }
    fprintf(stderr, "[tetris] field image not found (looked next to the executable "
                    "and in the working directory); rendering without it\n");
}

sk_sp<SkImage> FieldSprite::texture(int variant) const {
    (void)variant;
    return m_img;
}

void FieldSprite::release() {
    m_img = nullptr;
}

// ----------------------------------------------------------------------------
//  GlowSprite
// ----------------------------------------------------------------------------

bool GlowSprite::load(const GlowSprite* shared) {
    // Parse res/brick-glowing.svg (once) and own the DOM — or borrow the DOM
    // another instance already parsed (the DOM is read-only for rendering;
    // the sparklemask pairs live in the same file). A missing file is
    // non-fatal: the pieces then render without the glow.
    if (shared) {
        m_dom = shared->m_dom;  // borrow (the owner outlives this load)
    } else {
        m_dom = parseSvgRes(kGlowFile, kGlowView, kGlowView);
    }
    if (!m_dom) {
        fprintf(stderr, "[tetris] glow svg %s not found (looked next to the executable "
                        "and in the working directory); the pieces render without the glow\n",
                kGlowFile);
        return false;
    }
    m_ok = true;  // the box rasterization (rasterizeBox) may still fail
    return true;
}

void GlowSprite::rasterizeBox(int w, int h) {
    // The glow box: the same density as the brick art (the glow SVG's gem
    // matches the 220x219 brick box, centered), over the kGlowSpan-wide box
    // (the viewBox + margin), at the fullscreen reference — at the EXACT
    // (rounded) pixel size, NOT power-of-two: the box is the COMPOSITION
    // source of the glow masks, whose pixel geometry is the box size against
    // the cell pixel size (updateMask) — a po2 round-up (67.5 -> 128)
    // would nearly double the box relative to the cells, overlapping the
    // halos ~2x and distorting the composited fire. The box is never a GPU
    // texture, so po2 buys nothing.
    if (!m_dom) {
        m_ok = false;
        return;
    }
    // Only the "Firebase 0" layer of the file is the glow mask (the rest
    // of the file are the sparkle effect's layers): renderNode draws it
    // as if it were the root's only child — same user space and the same
    // top-level <defs> filters as the full render.
    SkSVGPresentationContext pctx;
    const int gwTex = std::max(1, w);
    const int ghTex = std::max(1, h);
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
        m_dom->renderNode(c, pctx, "Firebase_0");
        // Stays a raster image: it is the COMPOSITION source of the glow
        // masks (updateMask draws it into a raster surface), never
        // drawn on the GPU directly — no mip chain needed.
        m_boxImg = surf->makeImageSnapshot();
    }
    if (!m_boxImg) {
        fprintf(stderr, "[tetris] glow svg rasterization failed at %dx%d; "
                        "the pieces render without the glow\n", gwTex, ghTex);
        m_ok = false;
        return;
    }
    m_ok = true;
}

void GlowSprite::updateMask(const std::vector<std::pair<int, int>>& cells,
                             float cw, float ch, float pxPerUnit) {
    // (Re)build the ADDITIVE (kPlus) composite of the shape's glow boxes:
    // overlapping glows merge into a maximum color (yellow over yellow stays
    // yellow, over white becomes white) with the semi-transparent blur edges
    // accumulating gradually — the mask is white inside the shape, yellow-to-
    // transparent at its edges. Cached per cell-set: the falling piece moves
    // one row per drop step and the ghost with it, so the mask rebuilds only
    // when the shape's cells actually change (rotation / new piece). The
    // pxPerUnit passed in is the fullscreen reference scale, so the mask is
    // size-independent: a resize never rebuilds it.
    if (cells == m_maskCells && m_mask) return;  // unchanged shape: keep the cache
    m_maskCells = cells;
    m_mask = nullptr;
    if (cells.empty() || !m_boxImg) return;

    // The cells' bounding box (grid coords, y down).
    int bx0 = cells[0].first, bx1 = cells[0].first;
    int by0 = cells[0].second, by1 = cells[0].second;
    for (const auto& c : cells) {
        bx0 = std::min(bx0, c.first);
        bx1 = std::max(bx1, c.first);
        by0 = std::min(by0, c.second);
        by1 = std::max(by1, c.second);
    }
    const float boxW = (float)m_boxImg->width();
    const float boxH = (float)m_boxImg->height();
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
        c->drawImageRect(m_boxImg.get(), src, SkRect::MakeXYWH(dx, dy, boxW, boxH),
                         SkSamplingOptions(SkFilterMode::kLinear), &paint,
                         SkCanvas::kStrict_SrcRectConstraint);
    }
    m_mask = surf->makeImageSnapshot();
}

sk_sp<SkImage> GlowSprite::texture(int variant) const {
    (void)variant;
    return m_mask;
}

FrameState GlowSprite::frameAt(float t) const {
    // The fire flicker at the brightness multiplier (see kGlowBrightness —
    // Node::draw clamps the product to [0,1], so the flicker's top saturates).
    return FrameState { .alpha = glowFlicker(t) * kGlowBrightness };
}

void GlowSprite::release() {
    m_mask = nullptr;
    m_boxImg = nullptr;
    m_dom = nullptr;
}

// ----------------------------------------------------------------------------
//  SparkleSprite
// ----------------------------------------------------------------------------

void SparkleSprite::load(const GlowSprite* glow) {
    // The sparklemask layer pairs live in the same file as the glow box —
    // borrow the parsed DOM (the glow sprite owns it).
    if (glow) m_dom = glow->dom();
}

void SparkleSprite::rasterize(int w, int h, GrDirectContext* gr) {
    // Each "Firebase N" + "Sparkles N" pair (N = 1..3) rendered into ONE
    // cached image — two renderNode calls on the same canvas (both layers
    // share the 300x300 user space and the top-level <defs> filters), with
    // the same box mapping as the glow box. The pairs' content fills the box
    // (measured: the alpha bbox spans ~78% of it, centered), so a sparkle drawn
    // centered on a cube's center pops under that cube as-is. The NEXT
    // preview draws these scaled down (the Node maps the texture onto the
    // target rect), so one board-sized set serves both.
    m_imgs.assign(3, nullptr);
    if (!m_dom) return;
    const int gwTex = std::max(1, w);
    const int ghTex = std::max(1, h);
    for (int i = 0; i < 3; i++) {
        SkImageInfo sinfo = SkImageInfo::MakeN32Premul(gwTex, ghTex,
                                                       SkColorSpace::MakeSRGB());
        sk_sp<SkSurface> ssurf = SkSurfaces::Raster(sinfo);
        if (!ssurf) continue;
        SkCanvas* c = ssurf->getCanvas();
        c->clear(SK_ColorTRANSPARENT);
        c->scale((float)gwTex / kGlowSpan, (float)ghTex / kGlowSpan);
        c->translate(kGlowMargin, kGlowMargin);
        SkSVGPresentationContext pctx;
        m_dom->renderNode(c, pctx, kSparkleFirebase[i]);
        m_dom->renderNode(c, pctx, kSparkleSparkles[i]);
        // The sparklemasks ARE drawn on the GPU (additively) — upload
        // with a mip chain like the bricks (bilinear on ANGLE/D3D11).
        m_imgs[i] = mipped(gr, ssurf->makeImageSnapshot());
        if (!m_imgs[i]) {
            fprintf(stderr, "[tetris] sparklemask %d rasterization failed "
                            "at %dx%d; the sparkles will not pop\n",
                    i + 1, gwTex, ghTex);
        }
    }
}

sk_sp<SkImage> SparkleSprite::texture(int variant) const {
    if (variant < 0 || variant >= (int)m_imgs.size()) return nullptr;
    return m_imgs[variant];
}

FrameState SparkleSprite::frameAt(float age) const {
    // The sparkle's life: the scale starts exactly at kSparkleScaleMin and
    // asymptotically approaches kSparkleScaleMax with the exponential
    // kSparkleScaleMax - B*exp(-A*t); the opacity decays as exp(-fadeA*age)
    // (~5% at the end of life with the defaults).
    const float scale = kSparkleScaleMax
        - (kSparkleScaleMax - kSparkleScaleMin) * expf(-kSparkleScaleA * age);
    return FrameState { .alpha = expf(-kSparkleFadeA * age), .scale = scale };
}

void SparkleSprite::release() {
    m_imgs.clear();
    m_dom = nullptr;
}

// ----------------------------------------------------------------------------
//  Node
// ----------------------------------------------------------------------------

Node::Node(const Sprite& sprite, int variant, RectF bounds, RGB color)
    : m_sprite(sprite), m_variant(variant), m_bounds(bounds), m_color(color) {}

// Draw this Node into the canvas (the world CTM is already concatenated).
// The sprite's UV sub-rect (u,v both grow to the right/down of the texture)
// maps the Node's bounds onto the texture rect, and the paint color (opaque,
// rgb = the modulation) multiplies the premultiplied texture — the same
// composition as the old bgfx shader (premultiplied texture * vertex color,
// src-over over the opaque clear). An animated sprite's frameAt(t) modulates
// the alpha (clamped to [0,1]) and scales the bounds about the Node's center.
//
// drawImageRect places the top of src at dst.y0 in canvas space (y-down),
// but the world CTM is y-up — mirror about the Node's center (which maps
// the axis-aligned dst rect onto itself) so the image lands upright.
// (A manual image shader + drawRect with the equivalent localMatrix
// rendered wedged/truncated triangles through the GL backend;
// drawImageRect is the canonical path and renders correctly.)
void Node::draw(SkCanvas* canvas) const {
    sk_sp<SkImage> tex = m_sprite.texture(m_variant);
    if (!tex) return;
    const float cx0 = m_bounds.x0, cy0 = m_bounds.y0;
    const float cx1 = m_bounds.x1, cy1 = m_bounds.y1;
    if (cx1 <= cx0 || cy1 <= cy0) return;

    // The animated sprites modulate the alpha and the scale at their time.
    FrameState fs = m_sprite.animated() ? m_sprite.frameAt(m_time) : FrameState{};
    const float alpha = std::clamp(m_alpha * fs.alpha, 0.0f, 1.0f);

    // The timeline's scale shrinks/grows the bounds about the Node's center.
    const float cx = (cx0 + cx1) * 0.5f;
    const float cy = (cy0 + cy1) * 0.5f;
    const float hx = (cx1 - cx0) * 0.5f * fs.scale;
    const float hy = (cy1 - cy0) * 0.5f * fs.scale;

    // The Node's texel rect (u,v in [0,1], v=0 is the texture's top) becomes
    // drawImageRect's source rect in pixel space.
    const UVRect uv = m_sprite.sourceRect(m_variant);
    const float tw = (float)tex->width();
    const float th = (float)tex->height();
    const SkRect src = SkRect::MakeLTRB(uv.u0 * tw, uv.v0 * th, uv.u1 * tw, uv.v1 * th);
    const SkRect dst = SkRect::MakeLTRB(cx - hx, cy - hy, cx + hx, cy + hy);
    SkPaint paint;
    paint.setBlendMode(m_sprite.blend());
    const int ai = (int)(alpha * 255.0f);
    paint.setColor(SkColorSetARGB(ai,
                                  (int)(m_color.r * 255.0f), (int)(m_color.g * 255.0f),
                                  (int)(m_color.b * 255.0f)));
    canvas->save();
    // The in-place mirrors, about the Node's center axes and BEFORE the y-up
    // correction below: the rect maps onto itself, so the image stays put —
    // a y-mirror cancels the correction (leaving the image vertically flipped),
    // an x-mirror flips it horizontally, both = a 180° turn.
    if (m_flipX) canvas->concat(SkMatrix::MakeAll(-1, 0, 2 * cx, 0, 0, 1, 0, 0, 1));
    if (m_flipY) canvas->concat(SkMatrix::MakeAll(1, 0, 0, 0, -1, 2 * cy, 0, 0, 1));
    canvas->concat(SkMatrix::MakeAll(1, 0, 0, 0, -1, 2 * cy, 0, 0, 1));
    canvas->drawImageRect(tex.get(), src, dst, m_sprite.sampling(), &paint,
                             m_sprite.constraint());
    canvas->restore();
}

}  // namespace tetris::frontend