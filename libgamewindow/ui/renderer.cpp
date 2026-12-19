// ============================================================================
//  Renderer implementation (generic): the screenshot BMP writer, the resize
//  wrapper and the default screenshot capture (Skia readback of the surface)
//  — everything in gamewindow::Renderer that is not platform-specific. The
//  platform modules (platform/<os>/renderer.{h,cpp,mm}) implement the hooks
//  and the createRenderer() factory.
// ============================================================================
#include "ui/renderer.h"

#include <SkImage.h>
#include <SkImageInfo.h>

#include <cstdio>
#include <utility>
#include <vector>

namespace gamewindow {

Renderer::Renderer() {}
Renderer::~Renderer() {}

int Renderer::resize(uint32_t w, uint32_t h) {
    if (w == m_lastW && h == m_lastH) return 0;
    if (!platformResize(w, h)) return -1;
    m_lastW = w;
    m_lastH = h;
    return 1;
}

// Screenshot: 4-byte pixels (RGBA premultiplied; the alpha is 255 everywhere,
// so premultiplied == straight); we write a 24-bit BMP (B G R order).
void writeBmp(const char* path, uint32_t w, uint32_t h, uint32_t pitch,
              const uint8_t* data, bool yflip, bool isBgra) {
    uint32_t rowBytes = w * 3;
    uint32_t pad = (4 - (rowBytes % 4)) % 4;
    uint32_t stride = rowBytes + pad;
    uint32_t dataSize = stride * h;
    FILE* f = fopen(path, "wb");
    if (!f) { fprintf(stderr, "[gamewindow] cannot open %s for writing\n", path); return; }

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
    fprintf(stderr, "[gamewindow] saved screenshot %ux%u -> %s\n", w, h, path);
}

void Renderer::platformRequestScreenShot(const char* path) {
    // Default capture: read the surface back through Skia. Correct for the
    // offscreen-image platforms (headless Vulkan on Linux). The Metal
    // platform OVERRIDES this — reading the drawable render target through
    // Skia's readPixels flushes it through the drawing manager, and any
    // failure there abandons the whole GrDirectContext (black screen after),
    // so Metal reads its drawable texture back with its own blit instead.
    if (!m_surface) { fprintf(stderr, "[gamewindow] screenshot: no surface\n"); return; }
    sk_sp<SkImage> snap = m_surface->makeImageSnapshot();
    if (!snap) { fprintf(stderr, "[gamewindow] screenshot: makeImageSnapshot() null\n"); return; }
    SkImageInfo info = snap->imageInfo();
    std::vector<uint8_t> px((size_t)info.width() * info.height() * 4);
    if (!snap->readPixels(info, px.data(), info.minRowBytes(), 0, 0)) {
        fprintf(stderr, "[gamewindow] screenshot: readPixels failed\n");
        return;
    }
    // The readback arrives with R and B swapped relative to the rendered
    // frame on this platform: swapping them back here is what makes the
    // saved BMP match what the window shows.
    for (size_t i = 0; i + 3 < px.size(); i += 4) std::swap(px[i], px[i + 2]);
    // kBGRA_8888 and kN32 are both B,G,R,A bytes on little-endian.
    const bool bgra = info.colorType() == kBGRA_8888_SkColorType ||
                      info.colorType() == kN32_SkColorType;
    writeBmp(path, (uint32_t)info.width(), (uint32_t)info.height(),
             (uint32_t)info.width() * 4, px.data(), /*yflip=*/false, /*isBgra=*/bgra);
}

}  // namespace gamewindow
