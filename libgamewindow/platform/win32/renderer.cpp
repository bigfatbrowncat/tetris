// Windows renderer implementation (the platform hooks for the GL-on-ANGLE
// composition path) + the gamewindow::createRenderer() definition.
//
// The frame handover (platformPresentFrame) is a no-op: Skia renders into
// the UI layer's scene texture (the ANGLE pbuffer wraps it), the application
// flushes the draws (gr()->flushAndSubmit()), and the UI layer then blits the
// scene texture to the swap chain's back buffer on the same D3D11 immediate
// context (same thread) and presents it — D3D11's command ordering is the
// sync, the swap chain's Present is the present.
#include "renderer.h"

#include "ui/window.h"

#include <gpu/ganesh/GrBackendSurface.h>
#include <gpu/ganesh/SkSurfaceGanesh.h>
#include <gpu/ganesh/gl/GrGLBackendSurface.h>
#include <gpu/ganesh/gl/GrGLDirectContext.h>
#include <gpu/ganesh/gl/GrGLInterface.h>
#include <gpu/ganesh/gl/egl/GrGLMakeEGLInterface.h>
// GR_GL_RGBA8 for the GrGLFramebufferInfo format below: a Skia-internal
// header, but pure #defines, and the skia root is on the include path (the
// same include Skia's own tools use for this constant).
#include "src/gpu/ganesh/gl/GrGLDefines.h"

#include <SkColorSpace.h>
#include <SkImageInfo.h>

#include <cstdint>
#include <cstdio>
#include <memory>
#include <vector>

namespace gamewindow::platform::win32 {

bool Renderer::platformInit(const UiWindow* win) {
    // Windows composition path: the UI layer owns the D3D11 device, the
    // composition swap chain and the full-window scene texture (created in
    // uiCreateWindow). Skia renders into the scene texture through the
    // ANGLE pbuffer; the UI layer blits it to the swap chain's back buffer
    // and presents it through DirectComposition.
    if (win->offscreen == 0 || win->context == nullptr || win->backBuffer == nullptr) {
        fprintf(stderr, "[tetris] Windows windowed (non-composition) mode is not supported\n");
        return false;
    }
    m_d3dDevice = reinterpret_cast<ID3D11Device*>(win->context);

    // --- The ANGLE EGL stack over the UI layer's D3D11 device. The ANGLE
    // device AddRefs m_d3dDevice (released by eglReleaseDeviceANGLE at
    // shutdown); textures created on m_d3dDevice are visible to ANGLE
    // without any sharing.
    m_eglDevice = eglCreateDeviceANGLE(EGL_D3D11_DEVICE_ANGLE,
                                       reinterpret_cast<void*>(m_d3dDevice), nullptr);
    if (m_eglDevice == EGL_NO_DEVICE_EXT) {
        fprintf(stderr, "[tetris] eglCreateDeviceANGLE (D3D11) failed\n");
        return false;
    }
    m_display = eglGetPlatformDisplay(EGL_PLATFORM_DEVICE_EXT,
                                      reinterpret_cast<void*>(m_eglDevice), nullptr);
    if (m_display == EGL_NO_DISPLAY) {
        fprintf(stderr, "[tetris] eglGetPlatformDisplay (ANGLE) failed\n");
        this->platformShutdown();
        return false;
    }
    EGLint major = 0, minor = 0;
    if (!eglInitialize(m_display, &major, &minor) ||
        eglBindAPI(EGL_OPENGL_ES_API) == EGL_FALSE) {
        fprintf(stderr, "[tetris] EGL initialize/bind failed (display %p)\n",
                (void*)m_display);
        this->platformShutdown();
        return false;
    }
    const EGLint cfgAttribs[] = {
            EGL_SURFACE_TYPE,    EGL_PBUFFER_BIT,
            EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT | EGL_OPENGL_ES3_BIT,
            EGL_RED_SIZE, 8,
            EGL_GREEN_SIZE, 8,
            EGL_BLUE_SIZE, 8,
            EGL_ALPHA_SIZE, 8,
            EGL_NONE
    };
    EGLint numConfigs = 0;
    if (!eglChooseConfig(m_display, cfgAttribs, &m_config, 1, &numConfigs) ||
        numConfigs < 1) {
        fprintf(stderr, "[tetris] eglChooseConfig (RGBA8888 pbuffer) failed\n");
        this->platformShutdown();
        return false;
    }
    const EGLint ctxAttribs[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
    m_context = eglCreateContext(m_display, m_config, EGL_NO_CONTEXT, ctxAttribs);
    if (m_context == EGL_NO_CONTEXT) {
        fprintf(stderr, "[tetris] eglCreateContext (ES 3.0) failed\n");
        this->platformShutdown();
        return false;
    }

    uint32_t w = 0, h = 0;
    uiWindowSize(&w, &h);
    if (w == 0 || h == 0) {
        w = 640;
        h = 640;
    }
    // Bind the pbuffer over the scene texture first: the GrDirectContext
    // queries GL as it is created, so the context must already be current
    // on the pbuffer when m_gr is made.
    if (!this->makeScenePbuffer(
            reinterpret_cast<ID3D11RenderTargetView*>(win->backBuffer))) {
        fprintf(stderr, "[tetris] scene pbuffer creation failed (%ux%u)\n", w, h);
        this->platformShutdown();
        return false;
    }

    // The context is current on the pbuffer (makeScenePbuffer); the
    // GrDirectContext queries GL as it is created, so it must stay current
    // from here on.
    // The GL interface assembles its function pointers through the global
    // eglGetProcAddress — ANGLE's, from the import library. Never
    // GrGLMakeNativeInterface() on Windows: that is the WGL/opengl32 path
    // and fails on ANGLE.
    sk_sp<const GrGLInterface> iface = GrGLInterfaces::MakeEGL();
    if (!iface) {
        fprintf(stderr, "[tetris] GrGLInterfaces::MakeEGL failed\n");
        this->platformShutdown();
        return false;
    }
    m_gr = GrDirectContexts::MakeGL(iface);
    if (!m_gr) {
        fprintf(stderr, "[tetris] GrDirectContexts::MakeGL failed\n");
        this->platformShutdown();
        return false;
    }

    // m_gr now exists — wrap the pbuffer (the default framebuffer, FBO 0)
    // as the Skia surface.
    if (!this->wrapSceneSurface(w, h)) {
        this->platformShutdown();
        return false;
    }
    return true;
}

void Renderer::platformShutdown() {
    // m_surface and m_gr are already released (the base did it, with the
    // context current — platformPreContextDestroy). What remains: the EGL
    // stack and our reference to the scene texture.
    if (m_display != EGL_NO_DISPLAY) {
        eglMakeCurrent(m_display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        if (m_eglSurface != EGL_NO_SURFACE) {
            eglDestroySurface(m_display, m_eglSurface);
            m_eglSurface = EGL_NO_SURFACE;
        }
        if (m_context != EGL_NO_CONTEXT) {
            eglDestroyContext(m_display, m_context);
            m_context = EGL_NO_CONTEXT;
        }
        eglTerminate(m_display);
        m_display = EGL_NO_DISPLAY;
        m_config = nullptr;
    }
    if (m_eglDevice != EGL_NO_DEVICE_EXT) {
        eglReleaseDeviceANGLE(m_eglDevice);
        m_eglDevice = EGL_NO_DEVICE_EXT;
    }
    if (m_sceneTex != nullptr) {
        m_sceneTex->Release();
        m_sceneTex = nullptr;
    }
    m_d3dDevice = nullptr;
}

void Renderer::platformPreContextDestroy() {
    // The SkSurface and the GrDirectContext issue GL calls as they are
    // destroyed; keep the ANGLE context current on the pbuffer while they
    // run.
    if (m_display != EGL_NO_DISPLAY && m_context != EGL_NO_CONTEXT &&
        m_eglSurface != EGL_NO_SURFACE) {
        eglMakeCurrent(m_display, m_eglSurface, m_eglSurface, m_context);
    }
}

bool Renderer::platformResize(uint32_t w, uint32_t h) {
    // The UI layer resizes the composition swap chain and (re)creates the
    // scene texture; it returns the (new) scene RTV, or NULL on failure
    // (the old texture stays — the next frame retries the resize).
    void* rtv = uiWindowResize(w, h);
    if (rtv == nullptr) return false;
    return this->makeSceneSurface(w, h, reinterpret_cast<ID3D11RenderTargetView*>(rtv));
}

void Renderer::platformPrepareView() {
    // Bind the ANGLE context to the pbuffer (idempotent: it is already
    // current from the previous frame or the resize).
    if (m_display != EGL_NO_DISPLAY && m_context != EGL_NO_CONTEXT &&
        m_eglSurface != EGL_NO_SURFACE) {
        eglMakeCurrent(m_display, m_eglSurface, m_eglSurface, m_context);
    }
}

void Renderer::platformRequestScreenShot(const char* path) {
    // Skia rendered into the UI layer's scene texture (the pbuffer wraps
    // it); read it back through the UI layer — the frame just rendered
    // (the blit copies it 1:1 to the back buffer, so it is exactly the
    // frame about to be presented). The texture is R8G8B8A8 — RGBA bytes,
    // not BGRA.
    if (m_lastW > 0 && m_lastH > 0) {
        std::vector<uint8_t> px((size_t)m_lastW * m_lastH * 4);
        const int n = uiWindowReadBackbuffer(m_lastW, m_lastH, px.data(), (uint32_t)px.size());
        if (n > 0)
            writeBmp(path, m_lastW, m_lastH, (uint32_t)(m_lastW * 4), px.data(),
                     /*yflip=*/false, /*isBgra=*/false);
    }
}

bool Renderer::makeScenePbuffer(ID3D11RenderTargetView* rtv) {
    // The EGL context must not be current on the old pbuffer while it is
    // destroyed; it is re-bound to the new pbuffer on return.
    m_surface.reset();
    if (m_display != EGL_NO_DISPLAY && m_context != EGL_NO_CONTEXT) {
        eglMakeCurrent(m_display, EGL_NO_SURFACE, EGL_NO_SURFACE, m_context);
    }
    if (m_eglSurface != EGL_NO_SURFACE) {
        eglDestroySurface(m_display, m_eglSurface);
        m_eglSurface = EGL_NO_SURFACE;
    }
    if (m_sceneTex != nullptr) {
        m_sceneTex->Release();
        m_sceneTex = nullptr;
    }

    rtv->GetResource(reinterpret_cast<ID3D11Resource**>(&m_sceneTex));
    if (m_sceneTex == nullptr) return false;
    // No AddRef here: GetResource has already added the reference that we own,
    // and it is released exactly once (on the next resize or at shutdown). A
    // second reference would keep every old window-sized texture alive, so GPU
    // memory would grow with each step of a drag.

    // The pbuffer wraps the scene texture: ANGLE reads the texture's own
    // size and format (R8G8B8A8_UNORM is accepted) and requires it to live
    // on the ANGLE device — it does, since the ANGLE device was created
    // over the same D3D11 device. No attribute list needed.
    m_eglSurface = eglCreatePbufferFromClientBuffer(
            m_display, EGL_D3D_TEXTURE_ANGLE,
            reinterpret_cast<EGLClientBuffer>(m_sceneTex), m_config, nullptr);
    if (m_eglSurface == EGL_NO_SURFACE) {
        fprintf(stderr, "[tetris] eglCreatePbufferFromClientBuffer (D3D texture) failed\n");
        m_sceneTex->Release();
        m_sceneTex = nullptr;
        return false;
    }
    if (!eglMakeCurrent(m_display, m_eglSurface, m_eglSurface, m_context)) {
        fprintf(stderr, "[tetris] eglMakeCurrent (scene pbuffer) failed\n");
        return false;
    }
    return true;
}

bool Renderer::wrapSceneSurface(uint32_t w, uint32_t h) {
    // The pbuffer is the default framebuffer (FBO 0). Needs m_gr — which
    // platformInit creates after the first pbuffer is bound, and which
    // already exists on the resize path (makeSceneSurface).
    //
    // The members are {fFBOID, fFormat, fProtected}: fFormat is the sized
    // internal format of the framebuffer, not a sample count. It must name
    // a real, renderable format — WrapBackendRenderTarget rejects the wrap
    // otherwise (rt.isValid() and the renderability check). GR_GL_RGBA8
    // matches the pbuffer config's RGBA8888, and the surface colorType must
    // agree with it (validated against the backend format): kRGBA_8888 is
    // also the scene texture's R8G8B8A8 byte order.
    GrGLFramebufferInfo fbInfo;
    fbInfo.fFBOID     = 0;
    fbInfo.fFormat    = GR_GL_RGBA8;
    fbInfo.fProtected = skgpu::Protected::kNo;
    const GrBackendRenderTarget rt = GrBackendRenderTargets::MakeGL(
            (int)w, (int)h, /*sampleCnt=*/0, /*stencilBits=*/0, fbInfo);
    m_surface = SkSurfaces::WrapBackendRenderTarget(
            m_gr.get(), rt, kTopLeft_GrSurfaceOrigin,
            kRGBA_8888_SkColorType, SkColorSpace::MakeSRGB(), nullptr);
    if (!m_surface) {
        fprintf(stderr, "[tetris] wrapping the scene pbuffer as a SkSurface failed\n");
        return false;
    }
    return true;
}

bool Renderer::makeSceneSurface(uint32_t w, uint32_t h, ID3D11RenderTargetView* rtv) {
    return this->makeScenePbuffer(rtv) && this->wrapSceneSurface(w, h);
}

}  // namespace gamewindow::platform::win32

namespace gamewindow {
// The platform module's factory: constructs this platform's renderer.
std::unique_ptr<Renderer> createRenderer() {
    return std::make_unique<platform::win32::Renderer>();
}
}  // namespace gamewindow
