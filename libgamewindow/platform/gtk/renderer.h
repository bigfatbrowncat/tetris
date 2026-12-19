// ============================================================================
//  Linux renderer — the platform part of gamewindow::Renderer.
//  ---------------------------------------------------------------------------
//  Offscreen path: Skia (Ganesh, Vulkan backend) runs headless — no window
//  surface. The scene renders into an app-created VkImage (TILING_LINEAR,
//  R8G8B8A8_UNORM, device-local memory) that is exactly the window's
//  device-pixel size (recreated on resize). Each frame the image's memory is
//  exported as a dma-buf (vkGetMemoryFdKHR) and handed to the UI layer
//  (uiWindowSetFrameImage), which imports it into the GTK GL area's native
//  GLES2 context and blits it 1:1 — GPU to GPU, only the image memory
//  crosses the Vulkan/GL boundary.
//
//  The VkInstance is created at the loader's full API version (Skia resolves
//  the physical device's core functions through it and requires the instance
//  version >= the device version); the device itself only uses 1.1 core +
//  VK_KHR_external_memory_fd (vkGetMemoryFdKHR + dma-buf export). All
//  VkDeviceMemory (Skia's internal images/buffers and the scene image) goes
//  through the dedicated one-allocation-per-resource allocator below, and
//  every image allocation is exportable as a dma-buf (only the scene image
//  is ever exported; the flag on the rest is harmless).
//
//  Threading: created and driven from the UI thread only (the GL area's
//  "render" callback). Direct-context drawing is inline, so the frame submit
//  (GrDirectContext::flush) happens on the caller. The UI layer's blit is
//  the present, so there is no extra present sync (platformSyncPresent stays
//  the base default: a no-op).
//
//  The scene construction and the draw flow are the application's (the base
//  class, ui/renderer.h, only owns the GPU context / render surface
//  lifecycle); this file implements only the platform hooks and the
//  gamewindow::createRenderer() factory for this platform.
// ============================================================================
#pragma once

#include <vulkan.h>

#include <gpu/vk/VulkanMemoryAllocator.h>

#include "ui/renderer.h"

namespace gamewindow::platform::gtk {

class Renderer : public gamewindow::Renderer {
private:
    bool platformInit(const UiWindow*) override;
    void platformShutdown() override;
    bool platformResize(uint32_t, uint32_t) override;
    void platformPresentFrame() override;

    // Create the (w, h) scene VkImage + its exportable memory; wrap it as
    // the current render surface (m_surface). Replaces any existing image.
    bool makeSceneImage(uint32_t w, uint32_t h);
    void destroySceneImage();

    // The headless Vulkan stack (created in platformInit, destroyed in
    // platformShutdown). The scene image and its memory are owned here:
    // Skia only borrows them (the wrapped render target is kBorrowed).
    VkInstance       m_instance = VK_NULL_HANDLE;
    VkPhysicalDevice m_physDev  = VK_NULL_HANDLE;
    // True when the Vulkan device is an NVIDIA GPU: its GL importer rejects
    // pitch-linear dma-bufs, so the scene image uses OPTIMAL tiling and the
    // frame import carries NVIDIA's block-linear modifier (see
    // kNvidiaDmaBufModifier in renderer.cpp).
    bool           m_nvidia     = false;
    VkDevice         m_device   = VK_NULL_HANDLE;
    VkQueue          m_queue    = VK_NULL_HANDLE;
    uint32_t         m_queueIndex = 0;
    sk_sp<skgpu::VulkanMemoryAllocator> m_alloc;
    // Resolved from the device (the loader does not export the extension's
    // entry point as a linkable symbol).
    PFN_vkGetMemoryFdKHR m_getMemoryFd = nullptr;
    VkImage        m_sceneImage  = VK_NULL_HANDLE;
    skgpu::VulkanBackendMemory m_sceneMem = 0;
    VkDeviceMemory m_sceneVkMem  = VK_NULL_HANDLE;  // the scene memory's handle (fd export)
    uint32_t       m_scenePitch = 0;   // row pitch of the scene image (dma-buf plane 0)
};

}  // namespace gamewindow::platform::gtk
