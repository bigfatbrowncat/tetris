// ============================================================================
//  Windows renderer — the platform part of gamewindow::Renderer.
//  ---------------------------------------------------------------------------
//  GL (GLES) on ANGLE over the UI layer's D3D11 device: the UI layer
//  (platform/win32/window.cpp) owns the D3D11 device, the composition swap
//  chain and a full-window scene texture (created in uiCreateWindow,
//  R8G8B8A8_UNORM, render target + shader resource). This renderer creates
//  the ANGLE EGL device on top of the same D3D11 device
//  (eglCreateDeviceANGLE), an EGL display + ES 3.0 context, and a pbuffer
//  over the scene texture (eglCreatePbufferFromClientBuffer,
//  EGL_D3D_TEXTURE_ANGLE — ANGLE reads the texture's own size and format);
//  the Skia surface wraps that pbuffer as the default framebuffer (FBO 0).
//  The UI layer then blits the scene texture to the swap chain's back buffer
//  and presents it through DirectComposition — the same D3D11 immediate
//  context as Skia's, on the same thread, so D3D11's command ordering is
//  the sync and the swap chain's Present is the present.
//
//  Threading: the UI (Win32) thread owns Skia — single-threaded (direct-
//  context Ganesh: draws submit inline on the caller), driven from the
//  message pump once per displayed frame, exactly like the Linux path.
//
//  The scene construction and the draw flow are the application's (the base
//  class, ui/renderer.h, only owns the GPU context / render surface
//  lifecycle); this file implements only the platform hooks and the
//  gamewindow::createRenderer() factory for this platform.
// ============================================================================
#pragma once

#include "ui/renderer.h"

// Declare the EGL/ANGLE extension entry points (eglCreateDeviceANGLE,
// eglReleaseDeviceANGLE, ...) as real prototypes: eglext_angle.h emits them
// only under this macro (otherwise just the function-pointer typedefs).
#ifndef EGL_EGLEXT_PROTOTYPES
#define EGL_EGLEXT_PROTOTYPES
#endif
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <EGL/eglext_angle.h>

#include <d3d11.h>

namespace gamewindow::platform::win32 {

class Renderer : public gamewindow::Renderer {
private:
    bool platformInit(const UiWindow* win) override;
    void platformShutdown() override;
    void platformPreContextDestroy() override;
    bool platformResize(uint32_t w, uint32_t h) override;
    void platformPrepareView() override;
    void platformRequestScreenShot(const char* path) override;

    // (Re)create the EGL pbuffer over the UI layer's (re)created scene
    // texture and bind the EGL context to it. The context must not be
    // current on the old pbuffer while it is destroyed; it is re-bound to
    // the new one on return. False on failure (the caller retries the
    // resize on the next frame — the UI layer keeps its old texture then).
    bool makeScenePbuffer(ID3D11RenderTargetView* rtv);

    // Wrap the bound pbuffer (the default framebuffer, FBO 0) as the Skia
    // surface. Split from makeSceneSurface because it needs m_gr (the
    // GrDirectContext), which platformInit creates only after the first
    // pbuffer is bound.
    bool wrapSceneSurface(uint32_t w, uint32_t h);

    // makeScenePbuffer + wrapSceneSurface — the resize path, where m_gr
    // already exists.
    bool makeSceneSurface(uint32_t w, uint32_t h, ID3D11RenderTargetView* rtv);

    // The UI layer's ID3D11Device* (the ANGLE EGL device is created on top
    // of it; we hold no reference of our own).
    ID3D11Device* m_d3dDevice = nullptr;

    // The ANGLE EGL stack over m_d3dDevice.
    EGLDeviceEXT m_eglDevice  = EGL_NO_DEVICE_EXT;
    EGLDisplay   m_display    = EGL_NO_DISPLAY;
    EGLConfig    m_config     = nullptr;
    EGLContext   m_context    = EGL_NO_CONTEXT;
    EGLSurface   m_eglSurface = EGL_NO_SURFACE;

    // Our reference to the scene texture (AddRef'd from the UI layer's RTV;
    // the UI layer owns its own reference and re-creates the texture on
    // resize).
    ID3D11Texture2D* m_sceneTex = nullptr;
};

}  // namespace gamewindow::platform::win32
