// ============================================================================
//  Sprite / Node — the rendering primitives of the Skia scene.
//  ---------------------------------------------------------------------------
//  A Sprite is the prepared graphical cache for one kind of on-screen
//  object (a brick gem, a golden digit, the field artwork, the fire glow,
//  a sparkle...): its textures, how they sample, and — for the animated
//  effects — a timeline that turns an elapsed time into per-frame
//  modulation. The Sprite itself is abstract; every cache and every
//  timeline lives in its concrete instance.
//
//  A Node is one specific instance of an object on the screen: a Sprite
//  reference + the variant to sample, its world-space position (bounds),
//  and every modifier to apply when drawing (color, alpha, mirrors,
//  the timeline's time). Node::draw() applies the Sprite's cache and
//  timeline to the canvas — the whole scene is a flat list of Nodes drawn
//  in pass order.
//
//  All drawing is immediate-mode on the frame's SkCanvas (the world CTM
//  is already concatenated by the caller): one textured drawImageRect
//  per Node — the Sprite's UV sub-rect maps the Node's bounds onto the
//  texture, the paint color modulates the premultiplied texture.
// ============================================================================
#pragma once

#include <cstdint>
#include <vector>
#include <utility>

#include <SkCanvas.h>
#include <SkImage.h>
#include <SkSamplingOptions.h>
#include <modules/svg/include/SkSVGDOM.h>  // the SVG-backed sprites' parsed documents

class GrDirectContext;  // the GPU context the textures upload through

namespace tetris::frontend {

// A linear color (the scene palette and the text colors).
struct RGB { float r, g, b; };

// A rectangle in world coordinates (y up).
struct RectF { float x0, y0, x1, y1; };

// A texture sub-rect in UV space (v grows down, v0 = top). The full texture
// is {0, 0, 1, 1}.
struct UVRect { float u0, v0, u1, v1; };

/// The full-texture UV rect (every sprite but the font atlas samples whole
/// textures).
inline constexpr UVRect kFullUV { 0.0f, 0.0f, 1.0f, 1.0f };

// The shared SVG viewBox of the brick and frame art (user units). The
// rasterized textures map this box onto the board cell's pixel size.
constexpr float kSvgW = 220.0f, kSvgH = 219.0f;

// The glow SVG's viewBox is 300x300 (its gem matches the 220x219 brick art,
// centered, with the blurred halo extending past it). The glow box texture
// covers the viewBox expanded by kGlowMargin units on every side (kGlowSpan
// = 300 + 2*kGlowMargin), so the blur tails are not clipped.
constexpr float kGlowView = 300.0f;
constexpr float kGlowMargin = 15.0f;
constexpr float kGlowSpan = kGlowView + 2.0f * kGlowMargin;

/// One frame of an animated Sprite's timeline: how the animation modulates a
/// Node at a given elapsed time. `alpha` scales the Node's color alpha (clamped
/// to [0,1] at draw time); `scale` uniformly scales the Node's bounds about its
/// center (1 = untouched).
struct FrameState {
    float alpha = 1.0f;
    float scale = 1.0f;
};

/// An abstract, prepared graphical cache: the textures of one kind of
/// on-screen object, how they sample, and an optional animation timeline.
/// Instances own their caches (loaded once at init, released on shutdown)
/// and are immutable for the frame — a Node only references one.
class Sprite {
public:
    Sprite() = default;
    virtual ~Sprite() = default;
    Sprite(const Sprite&) = delete;
    Sprite& operator=(const Sprite&) = delete;

    /// The number of texture variants this cache holds (the brick piece
    /// colors, the digit ids, the sparklemasks...). A Node picks one by index.
    virtual int variantCount() const = 0;

    /// The texture of one variant (nullptr when the variant could not be
    /// loaded — the Node then draws nothing).
    virtual sk_sp<SkImage> texture(int variant) const = 0;

    /// The UV sub-rect of one variant (the full texture by default; the font
    /// atlas maps each glyph to its cell).
    virtual UVRect sourceRect(int variant) const { return kFullUV; }

    /// How the texture samples (bilinear by default; the font atlas draws
    /// nearest, the field artwork trilinearly).
    virtual SkSamplingOptions sampling() const {
        return SkSamplingOptions(SkFilterMode::kLinear);
    }

    /// The src-rect constraint of the draws (strict by default — it never
    /// samples outside the source rect, what the glyph atlas needs; the
    /// mipmapped full-rect passes use kFast).
    virtual SkCanvas::SrcRectConstraint constraint() const {
        return SkCanvas::kStrict_SrcRectConstraint;
    }

    /// The blend mode of the draws (src-over by default; the glow and the
    /// sparkles draw additively).
    virtual SkBlendMode blend() const { return SkBlendMode::kSrcOver; }

    /// Whether this Sprite animates (frameAt is consulted at draw time).
    virtual bool animated() const { return false; }

    /// The animation state at `t` seconds since the animation's start (the
    /// identity by default — the static caches never change).
    virtual FrameState frameAt(float t) const { return {}; }

    /// Release every GPU-backed image (called on shutdown, before the
    /// GrDirectContext drops — each image holds a reference to it).
    virtual void release() {}
};

/// The embedded 5x7 dot-matrix font: one atlas texture (white glyphs + the
/// solid white strip), sampled nearest. Variant 0..95 = the glyph cells of
/// ASCII 32..127; the last variant = the solid white strip (the solid-color
/// quads of the no-SVG fallbacks).
class FontAtlasSprite : public Sprite {
public:
    /// The solid white strip's variant index.
    static constexpr int kSolidVariant = 96;

    /// Build the 128x72 RGBA8 atlas (the white glyphs + the white strip)
    /// and upload it. False when the image could not be created (fatal).
    bool load();

    /// The glyph variant of a character (out-of-range characters fall back
    /// to the space cell, like the old glyphUV).
    static int glyphVariant(char c);

    int variantCount() const override { return 97; }
    sk_sp<SkImage> texture(int variant) const override;
    UVRect sourceRect(int variant) const override;
    SkSamplingOptions sampling() const override {
        return SkSamplingOptions(SkFilterMode::kNearest);
    }
    void release() override;

private:
    sk_sp<SkImage> m_img;
};

/// The seven brick gem textures (res/brick-<color>.svg, indexed by piece id:
/// 0 I, 1 O, 2 T, 3 S, 4 Z, 5 J, 6 L) and their golden frame (res/brick-frame.svg)
/// live in separate sprites; both rasterize ONCE at init at the fullscreen
/// reference size (power-of-two, mipmapped) — no window resize ever re-renders
/// an SVG. A missing/unrasterizable SVG leaves the sprite not-ok: the pieces
/// then render as solid-color quads from the font atlas.
class BrickSprite : public Sprite {
public:
    /// Parse the seven brick SVGs (once). False when any file is missing
    /// (the pieces fall back to the solid-color quads).
    bool load();

    /// Rasterize the parsed DOMs into textures of the given (power-of-two,
    /// mipmapped) size. A rasterization failure clears the cache and flips
    /// ok() to false (the solid-color fallback takes over).
    void rasterize(int texW, int texH, GrDirectContext* gr);

    /// True when all seven gems rasterized.
    bool ok() const { return m_ok; }

    int variantCount() const override { return 7; }
    sk_sp<SkImage> texture(int variant) const override;
    void release() override;

private:
    std::vector<sk_sp<SkSVGDOM>> m_doms;
    std::vector<sk_sp<SkImage>> m_imgs;
    bool m_ok = false;
};

/// The golden frame (res/brick-frame.svg) drawn around the locked cells and
/// the ghost shadow — a single untinted texture. Optional: a missing file
/// only drops the frames (the ghost falls back to the dimmed gem).
class FrameSprite : public Sprite {
public:
    /// Parse the frame SVG (once). False when the file is missing.
    bool load();

    /// Rasterize the parsed DOM into a (power-of-two, mipmapped) texture. A
    /// failure flips ok() to false (the frames drop).
    void rasterize(int texW, int texH, GrDirectContext* gr);

    /// True when the frame rasterized.
    bool ok() const { return m_ok; }

    int variantCount() const override { return 1; }
    sk_sp<SkImage> texture(int variant) const override;
    void release() override;

private:
    sk_sp<SkSVGDOM> m_dom;
    sk_sp<SkImage> m_img;
    bool m_ok = false;
};

/// The golden digit font (res/digits.svg): every digit is a full-artboard
/// top-level layer (id "_0".."_9") holding the entire digit, pre-rendered ONCE
/// at init into fixed 256x256 mipmapped textures with a per-channel tone
/// curve baked in pixel-wise (the ten digits rasterize concurrently on worker
/// threads — the SVG's blur filters cost ~150 ms per digit at this size).
/// The textures are size-independent: a window resize never re-renders them.
/// Non-fatal: a missing file or a missing digit layer leaves ok() false —
/// the HUD values fall back to the dot-matrix font.
class DigitSprite : public Sprite {
public:
    /// The shared digit artboard (user units) — the on-screen aspect comes from
    /// here (the pre-rendered texture maps the whole artboard onto its square).
    static constexpr float kArtboardW = 360.149f, kArtboardH = 530.688f;

    /// Parse res/digits.svg, resolve the ten digit layer ids, and pre-render
    /// the digits (rasterize, below). False when the file or a digit layer is
    /// missing (the values fall back to the dot-matrix font).
    bool load(GrDirectContext* gr);

    /// True when all ten digit textures rasterized.
    bool ok() const { return m_ok; }

    int variantCount() const override { return 10; }
    sk_sp<SkImage> texture(int variant) const override;
    void release() override;

private:
    /// Pre-render the parsed digit layers into the fixed textures (the tone
    /// curve baked in pixel-wise, uploaded with a mip chain; the ten digits
    /// rasterize concurrently on worker threads). Called from load().
    void rasterize(GrDirectContext* gr);

    sk_sp<SkSVGDOM> m_dom;
    std::vector<std::string> m_layerIds;  // per digit 0..9
    std::vector<sk_sp<SkImage>> m_imgs;
    bool m_ok = false;
};

/// The field background artwork (res/field.png): drawn under the scene,
/// contain-fit to the window. Uploaded with a mip chain and sampled
/// trilinearly (the artwork is minified on screen). Optional: a missing image
/// only drops the background (the layout falls back to the fixed rects).
class FieldSprite : public Sprite {
public:
    /// Load res/field.png (next to the executable, then the working directory)
    /// into a mipmapped texture. A failure is non-fatal (loaded() stays
    /// false; the game renders without the background).
    void load(GrDirectContext* gr);

    /// True when the artwork loaded.
    bool loaded() const { return m_img != nullptr; }

    int variantCount() const override { return 1; }
    sk_sp<SkImage> texture(int variant) const override;
    SkSamplingOptions sampling() const override {
        return SkSamplingOptions(SkFilterMode::kLinear, SkMipmapMode::kLinear);
    }
    SkCanvas::SrcRectConstraint constraint() const override {
        return SkCanvas::kFast_SrcRectConstraint;
    }
    void release() override;

private:
    sk_sp<SkImage> m_img;
};

/// One glowing shape's fire halo (the falling piece / the NEXT preview):
/// the additive composite of the shape's per-cell glow boxes (res/brick-
/// glowing.svg's "Firebase 0" layer) into a mask texture — white inside the
/// shape, yellow-to-transparent at its edges — drawn additively under the
/// shape's gems with a fire-like flicker (the timeline: a sum of incommensurate
/// sine waves, so the brightness wanders smoothly and never repeats).
///
/// One instance per glowing shape: each owns its composited mask (rebuild
/// key: the cells — unchanged cells keep the cached mask) and its glow-box
/// composition source (the board-sized box for the piece, the smaller preview-
/// sized box for NEXT — the halo scales with the cells it glows). The parsed
/// glow SVG is owned by the first instance; the others borrow it.
///
/// Optional: a missing glow SVG leaves ok() false — the pieces render
/// without the glow.
class GlowSprite : public Sprite {
public:
    /// Parse res/brick-glowing.svg and own the DOM — or borrow `shared`'s DOM
    /// when another instance already parsed it (the DOM is read-only for
    /// rendering; the box stays a raster image — the masks' composition
    /// source — so no GPU context is involved). False when the file is missing.
    bool load(const GlowSprite* shared = nullptr);

    /// Rasterize this instance's glow-box composition source at the EXACT
    /// pixel size (never power-of-two: the mask geometry is the box-to-cell
    /// ratio, and the box is never a GPU texture — it is only drawn into the
    /// mask surface). A failure flips ok() to false.
    void rasterizeBox(int w, int h);

    /// (Re)build the composited halo mask from the glow boxes at the given
    /// cells (grid coords, y down — the rebuild key: when the cells are
    /// unchanged the cached mask is kept). The boxes composite additively
    /// (kPlus) at pxPerUnit world-to-pixel scale (the fullscreen reference —
    /// the mask is size-independent).
    void updateMask(const std::vector<std::pair<int, int>>& cells,
                     float cw, float ch, float pxPerUnit);

    /// The composited halo mask (nullptr when nothing was composited).
    sk_sp<SkImage> mask() const { return m_mask; }

    /// The parsed glow SVG DOM (owned or borrowed — the other instances'
    /// rasterize calls go through it).
    const SkSVGDOM* dom() const { return m_dom.get(); }

    /// True when the SVG parsed and the box rasterized.
    bool ok() const { return m_ok; }

    int variantCount() const override { return 1; }
    sk_sp<SkImage> texture(int variant) const override;
    bool animated() const override { return true; }
    /// The fire flicker: the alpha of the additive mask layer (the brightness
    /// multiplier is baked in — see kGlowBrightness in the implementation).
    FrameState frameAt(float t) const override;
    void release() override;

private:
    sk_sp<SkSVGDOM> m_dom;        // owned (first instance) or borrowed (others)
    sk_sp<SkImage> m_boxImg;    // the glow-box composition source (never drawn)
    sk_sp<SkImage> m_mask;      // the per-shape composited halo
    std::vector<std::pair<int, int>> m_maskCells;  // the mask's rebuild key
    bool m_ok = false;
};

/// The popping sparkles (the flame effect's upgrade): the "Firebase N" +
/// "Sparkles N" layer pairs (N = 1..3) of res/brick-glowing.svg pre-rendered
/// into three cached sparklemask textures (additively drawn, mipmapped).
/// The timeline: a sparkle scales up exponentially (kSparkleScaleMax -
/// B*exp(-A*t), starting exactly at kSparkleScaleMin) while its opacity decays
/// exponentially (exp(-kSparkleFadeA*t)), for kSparkleLife seconds. The DOM is
/// borrowed from the glow sprite (the same file); the masks rasterize at the
/// board box's size (the NEXT preview draws them scaled down — one set serves
/// both).
class SparkleSprite : public Sprite {
public:
    /// Borrow the parsed glow SVG DOM (the sparklemasks live in the same file
    /// as the glow box).
    void load(const GlowSprite* glow);

    /// Rasterize the three sparklemask pairs into mipmapped textures of the
    /// given size. A per-mask failure only drops that mask (the wave still pops
    /// with the others); ok() reflects the load.
    void rasterize(int w, int h, GrDirectContext* gr);

    /// True when the DOM was borrowed (the effect is available).
    bool loaded() const { return m_dom != nullptr; }

    int variantCount() const override { return 3; }
    sk_sp<SkImage> texture(int variant) const override;
    SkBlendMode blend() const override { return SkBlendMode::kPlus; }
    bool animated() const override { return true; }
    /// The sparkle's life at `age` seconds since it spawned: the exponential
    /// scale-up and the exponential opacity decay.
    FrameState frameAt(float age) const override;
    void release() override;

private:
    const SkSVGDOM* m_dom = nullptr;  // borrowed from the glow sprite — never owned
    std::vector<sk_sp<SkImage>> m_imgs;
};

/// One drawable instance on the screen: a Sprite variant placed in the world
/// (y-up bounds) with every modifier to apply when drawing — the color
/// modulation, the alpha, the in-place mirrors, and the timeline's time (an
/// animated Sprite's frameAt(t) modulates the alpha and the scale about the
/// Node's center).
///
/// A lightweight per-frame value: copyable and movable (the pass vectors hold
/// them), never assigned — the Sprite reference binds at construction and
/// lives as long as the Renderer (the sprites outlive every frame's Nodes).
class Node {
public:
    /// Bind the sprite + variant at world bounds (y up) tinted by `color`.
    Node(const Sprite& sprite, int variant, RectF bounds, RGB color = {1.0f, 1.0f, 1.0f});

    /// The world rect this Node maps onto (read by the sparkle "ride the cube"
    /// center refresh).
    const RectF& bounds() const { return m_bounds; }

    /// Set the world rect (the scene construction lays the Nodes out).
    void setBounds(RectF bounds) { m_bounds = bounds; }
    /// Modulate the draw color (multiplies the premultiplied texture).
    void setColor(RGB color) { m_color = color; }
    /// Scale the color alpha (the timeline's alpha multiplies on top; the
    /// product is clamped to [0,1] at draw time).
    void setAlpha(float alpha) { m_alpha = alpha; }
    /// The in-place mirrors of the sampled texture (about the Node's center
    /// axes; the rect maps onto itself, so the image stays put).
    void setFlip(bool flipX, bool flipY) { m_flipX = flipX; m_flipY = flipY; }
    /// The timeline's input: seconds since the animation's start (an animated
    /// Sprite's frameAt is consulted at draw time).
    void setTime(float t) { m_time = t; }

    /// Draw into the canvas (the world CTM is already concatenated): the
    /// sprite's UV sub-rect maps the (possibly timeline-scaled) bounds onto
    /// the texture, the paint color modulates the premultiplied texture, and
    /// the mirrors flip the image in place. Draws nothing when the sprite or
    /// its variant texture is missing, or the bounds are degenerate.
    void draw(SkCanvas* canvas) const;

private:
    const Sprite& m_sprite;
    int m_variant;
    RectF m_bounds;
    RGB m_color;
    float m_alpha = 1.0f;
    float m_time = 0.0f;
    bool m_flipX = false, m_flipY = false;
};

}  // namespace tetris::frontend