// Linux renderer implementation: headless Skia (Ganesh, Vulkan backend) +
// dma-buf frame export (the platform hooks for gamewindow::Renderer)
// + the gamewindow::createRenderer() definition for this platform.
//
// The frame handover (platformPresentFrame) is the whole present path: the
// draws are flushed by the application (gr()->flushAndSubmit()), the queue is
// waited idle (the dma-buf must contain a finished frame), the scene image's
// memory is exported as a dma-buf (vkGetMemoryFdKHR) and handed to the UI
// layer (uiWindowSetFrameImage), which imports it into the GL area's GLES2
// context and blits it 1:1. The blit IS the present — no sync after it.
#include "renderer.h"

#include "ui/window.h"

#include <gpu/ganesh/GrBackendSurface.h>
#include <gpu/ganesh/SkSurfaceGanesh.h>
#include <gpu/ganesh/vk/GrVkBackendSurface.h>
#include <gpu/ganesh/vk/GrVkDirectContext.h>
#include <gpu/ganesh/vk/GrVkTypes.h>
#include <gpu/vk/VulkanBackendContext.h>

#include <SkColorSpace.h>
#include <SkImageInfo.h>

#include <cstdio>
#include <cstring>
#include <unordered_map>
#include <vector>


namespace gamewindow::platform::gtk {

namespace {

// NVIDIA's private block-linear dma-buf modifier. NVIDIA's GL importer
// refuses pitch-linear dma-buf imports (confirmed by NVIDIA on their
// developer forum), so on NVIDIA the scene image is created with OPTIMAL
// tiling and exported/imported as a tiled buffer. This constant is the
// layout NVIDIA's Vulkan driver exports for optimal device-local images
// (verified on driver 580.x / RTX 2060: importing with any other accepted
// modifier decodes the buffer garbled; EGL accepts most of them silently,
// so the value cannot be discovered at runtime — Vulkan has no API to
// query the modifier of exported memory). Other vendors: LINEAR + modifier
// 0 (DRM_FORMAT_MOD_LINEAR), which their importers accept.
constexpr uint64_t kNvidiaDmaBufModifier = 0x300000000606014ULL;

// The scene image's tiling for the current physical device.
inline VkImageTiling sceneTiling(bool nvidia) {
    return nvidia ? VK_IMAGE_TILING_OPTIMAL : VK_IMAGE_TILING_LINEAR;
}

// One dedicated VkDeviceMemory per allocation — the simplest correct
// allocator for a game this small (no sub-allocation, no pooling). All image
// memory is allocated exportable as a dma-buf: the scene image is exported
// every frame (vkGetMemoryFdKHR), the flag on Skia's internal images is
// harmless. Buffers use coherent host-visible memory when they must be
// mappable, device-local otherwise.
//
// Single-threaded (only the UI thread touches the renderer), so the table
// needs no lock.
class DedicatedAllocator : public skgpu::VulkanMemoryAllocator {
public:
    DedicatedAllocator(VkPhysicalDevice pd, VkDevice device)
        : m_physDev(pd), m_device(device) {
        vkGetPhysicalDeviceMemoryProperties(pd, &m_memProps);
    }

    ~DedicatedAllocator() override {
        for (const auto& kv : m_table) {
            if (kv.second.mapped) vkUnmapMemory(m_device, kv.second.memory);
            vkFreeMemory(m_device, kv.second.memory, nullptr);
        }
    }

    VkResult allocateImageMemory(VkImage image, uint32_t,
                                 skgpu::VulkanBackendMemory* out) override {
        VkMemoryRequirements req;
        vkGetImageMemoryRequirements(m_device, image, &req);
        return this->alloc(req, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
                           /*dmaBuf=*/true, out);
    }

    VkResult allocateBufferMemory(VkBuffer buffer, BufferUsage usage,
                                  uint32_t propFlags,
                                  skgpu::VulkanBackendMemory* out) override {
        VkMemoryRequirements req;
        vkGetBufferMemoryRequirements(m_device, buffer, &req);
        const bool hostMapped =
                (usage == BufferUsage::kTransfersFromCpuToGpu) ||
                (propFlags & kPersistentlyMapped_AllocationPropertyFlag) != 0;
        const VkMemoryPropertyFlags need =
                hostMapped ? VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                             VK_MEMORY_PROPERTY_HOST_COHERENT_BIT
                           : VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
        return this->alloc(req, need, /*dmaBuf=*/false, out);
    }

    void getAllocInfo(const skgpu::VulkanBackendMemory& key,
                      skgpu::VulkanAlloc* alloc) const override {
        const auto it = m_table.find((intptr_t)key);
        if (it == m_table.end()) return;
        const Entry& e = it->second;
        alloc->fMemory = e.memory;
        alloc->fOffset = 0;
        alloc->fSize = e.size;
        // Coherent memory: no kNoncoherent_Flag. Mappable iff host-visible.
        alloc->fFlags = e.mappable ? skgpu::VulkanAlloc::kMappable_Flag : 0;
        alloc->fBackendMemory = (intptr_t)key;
    }

    void* mapMemory(const skgpu::VulkanBackendMemory& key) override {
        auto it = m_table.find((intptr_t)key);
        if (it == m_table.end()) return nullptr;
        Entry& e = it->second;
        if (e.mapped) return e.mapPtr;
        if (vkMapMemory(m_device, e.memory, 0, e.size, 0, &e.mapPtr) != VK_SUCCESS) {
            return nullptr;
        }
        e.mapped = true;
        return e.mapPtr;
    }

    void unmapMemory(const skgpu::VulkanBackendMemory& key) override {
        auto it = m_table.find((intptr_t)key);
        if (it == m_table.end()) return;
        Entry& e = it->second;
        if (e.mapped) {
            vkUnmapMemory(m_device, e.memory);
            e.mapped = false;
            e.mapPtr = nullptr;
        }
    }

    void freeMemory(const skgpu::VulkanBackendMemory& key) override {
        auto it = m_table.find((intptr_t)key);
        if (it == m_table.end()) return;
        Entry& e = it->second;
        if (e.mapped) vkUnmapMemory(m_device, e.memory);
        vkFreeMemory(m_device, e.memory, nullptr);
        m_total -= e.size;
        m_table.erase(it);
    }

    std::pair<uint64_t, uint64_t> totalAllocatedAndUsedMemory() const override {
        return {m_total, m_total};
    }

private:
    struct Entry {
        VkDeviceMemory memory;
        VkDeviceSize size;
        bool mappable = false;
        bool mapped = false;
        void* mapPtr = nullptr;
    };

    // First memory type in req.memoryTypeBits that has all of `need`;
    // fallback: any type in the bit set. UINT32_MAX when nothing works.
    uint32_t pickType(const VkMemoryRequirements& req,
                      VkMemoryPropertyFlags need) const {
        for (uint32_t i = 0; i < m_memProps.memoryTypeCount; i++) {
            if ((req.memoryTypeBits & (1u << i)) &&
                (m_memProps.memoryTypes[i].propertyFlags & need) == need) {
                return i;
            }
        }
        for (uint32_t i = 0; i < m_memProps.memoryTypeCount; i++) {
            if (req.memoryTypeBits & (1u << i)) return i;
        }
        return UINT32_MAX;
    }

    VkResult alloc(const VkMemoryRequirements& req, VkMemoryPropertyFlags need,
                   bool dmaBuf, skgpu::VulkanBackendMemory* out) {
        const uint32_t type = this->pickType(req, need);
        if (type == UINT32_MAX) return VK_ERROR_OUT_OF_HOST_MEMORY;
        VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        ai.allocationSize = req.size;
        ai.memoryTypeIndex = type;
        VkExportMemoryAllocateInfo exp{};  // zero-init: pNext must end the chain
        if (dmaBuf) {
            // The memory is exportable as a dma-buf (the scene image is
            // exported every frame; for Skia's own images the capability is
            // simply unused).
            exp.sType = VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO;
            exp.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
            ai.pNext = &exp;
        }
        VkDeviceMemory mem = VK_NULL_HANDLE;
        const VkResult res = vkAllocateMemory(m_device, &ai, nullptr, &mem);
        if (res != VK_SUCCESS) {
            return VK_ERROR_OUT_OF_HOST_MEMORY;
        }
        Entry e;
        e.memory = mem;
        e.size = req.size;
        e.mappable =
                (m_memProps.memoryTypes[type].propertyFlags &
                 VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) != 0;
        m_total += req.size;
        m_table[(intptr_t)mem] = e;
        *out = (intptr_t)mem;
        return VK_SUCCESS;
    }

    VkPhysicalDevice m_physDev;
    VkDevice m_device;
    VkPhysicalDeviceMemoryProperties m_memProps;
    std::unordered_map<intptr_t, Entry> m_table;
    uint64_t m_total = 0;
};

}  // namespace

bool Renderer::platformInit(const UiWindow* win) {
    (void)win;  // headless: no native window data (offscreen == 1)

    // --- Instance, at the loader's full API version. Skia resolves the
    // physical device's core functions through the instance (its
    // VulkanInterface requires every core function up to the device's API
    // version to be resolvable) and needs the instance's apiVersion >= the
    // device's. The device itself only uses 1.1 core + one extension.
    uint32_t apiVersion = VK_API_VERSION_1_1;
    {
        uint32_t loader = 0;
        if (vkEnumerateInstanceVersion(&loader) == VK_SUCCESS &&
            loader >= VK_API_VERSION_1_1) {
            apiVersion = loader;
        }
    }
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.pApplicationName = "tetris";
    app.applicationVersion = 1;
    app.pEngineName = "tetris-skia";
    app.engineVersion = 1;
    app.apiVersion = apiVersion;
    VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ici.pApplicationInfo = &app;
    // No instance extensions (headless — no surface) and no layers.
    if (vkCreateInstance(&ici, nullptr, &m_instance) != VK_SUCCESS) {
        fprintf(stderr, "[tetris] vkCreateInstance failed\n");
        return false;
    }

    // --- Physical device: the first one with a graphics queue and
    // VK_KHR_external_memory_fd (dma-buf export — the frame handover to the
    // GL area needs it).
    {
        uint32_t count = 0;
        if (vkEnumeratePhysicalDevices(m_instance, &count, nullptr) != VK_SUCCESS ||
            count == 0) {
            fprintf(stderr, "[tetris] no Vulkan devices\n");
            return false;
        }
        std::vector<VkPhysicalDevice> devs(count);
        vkEnumeratePhysicalDevices(m_instance, &count, devs.data());
        for (VkPhysicalDevice pd : devs) {
            VkPhysicalDeviceProperties props;
            vkGetPhysicalDeviceProperties(pd, &props);
            if (props.apiVersion < VK_API_VERSION_1_1) continue;

            uint32_t extCount = 0;
            vkEnumerateDeviceExtensionProperties(pd, nullptr, &extCount,
                                                 nullptr);
            std::vector<VkExtensionProperties> exts(extCount);
            if (extCount > 0) {
                vkEnumerateDeviceExtensionProperties(pd, nullptr, &extCount,
                                                     exts.data());
            }
            bool hasDmaBufExt = false;
            for (const VkExtensionProperties& e : exts) {
                if (strcmp(e.extensionName,
                           VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME) == 0) {
                    hasDmaBufExt = true;
                    break;
                }
            }
            if (!hasDmaBufExt) continue;

            // The extension's presence only guarantees the
            // vkGetMemoryFdKHR entry point; the dma-buf capability itself
            // is queried through the external-buffer properties — core
            // Vulkan 1.1 (the apiVersion check above already requires it),
            // so this works with any header/driver version.
            VkPhysicalDeviceExternalBufferInfo ebi{};
            ebi.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_BUFFER_INFO;
            ebi.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                        VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                        VK_IMAGE_USAGE_TRANSFER_DST_BIT;
            ebi.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
            VkExternalBufferProperties ebProps{};
            ebProps.sType = VK_STRUCTURE_TYPE_EXTERNAL_BUFFER_PROPERTIES;
            vkGetPhysicalDeviceExternalBufferProperties(pd, &ebi, &ebProps);
            const VkExternalMemoryProperties& em =
                    ebProps.externalMemoryProperties;
            const bool canExportDmaBuf =
                    (em.externalMemoryFeatures &
                     VK_EXTERNAL_MEMORY_FEATURE_EXPORTABLE_BIT) &&
                    (em.compatibleHandleTypes &
                     VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT);
            if (!canExportDmaBuf) continue;

            uint32_t famCount = 0;
            vkGetPhysicalDeviceQueueFamilyProperties(pd, &famCount, nullptr);
            std::vector<VkQueueFamilyProperties> fams(famCount);
            vkGetPhysicalDeviceQueueFamilyProperties(pd, &famCount, fams.data());
            for (uint32_t i = 0; i < famCount; i++) {
                if (fams[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) {
                    m_physDev = pd;
                    m_queueIndex = i;
                    break;
                }
            }
            if (m_physDev != VK_NULL_HANDLE) break;
        }
        if (m_physDev == VK_NULL_HANDLE) {
            fprintf(stderr, "[tetris] no Vulkan device with a graphics queue and "
                            "VK_KHR_external_memory_fd (dma-buf export)\n");
            return false;
        }
        {
            VkPhysicalDeviceProperties sp;
            vkGetPhysicalDeviceProperties(m_physDev, &sp);
            // The scene image's tiling and export modifier depend on the
            // vendor (see kNvidiaDmaBufModifier).
            m_nvidia = (sp.vendorID == 0x10DE);
        }
    }

    // --- Device: 1.1 core + VK_KHR_external_memory_fd (vkGetMemoryFdKHR).
    // No device features enabled (the dma-buf capability was already checked
    // through the external-buffer properties).
    {
        const float priority = 1.0f;
        VkDeviceQueueCreateInfo qci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
        qci.queueFamilyIndex = m_queueIndex;
        qci.queueCount = 1;
        qci.pQueuePriorities = &priority;
        const char* devExts[] = {VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME};
        VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
        dci.queueCreateInfoCount = 1;
        dci.pQueueCreateInfos = &qci;
        dci.enabledExtensionCount = 1;
        dci.ppEnabledExtensionNames = devExts;
        if (vkCreateDevice(m_physDev, &dci, nullptr, &m_device) != VK_SUCCESS) {
            fprintf(stderr, "[tetris] vkCreateDevice failed\n");
            return false;
        }
        vkGetDeviceQueue(m_device, m_queueIndex, 0, &m_queue);
        // The loader does not export extension entry points; resolve the
        // one we need from the device.
        m_getMemoryFd =
                (PFN_vkGetMemoryFdKHR)vkGetDeviceProcAddr(m_device,
                                                          "vkGetMemoryFdKHR");
        if (m_getMemoryFd == nullptr) {
            fprintf(stderr, "[tetris] vkGetMemoryFdKHR not available\n");
            return false;
        }
    }

    // --- The Skia context. All device memory (Skia's internal images and
    // buffers, and the scene image) goes through the dedicated allocator.
    m_alloc = sk_make_sp<DedicatedAllocator>(m_physDev, m_device);
    skgpu::VulkanBackendContext bctx;
    bctx.fInstance = m_instance;
    bctx.fPhysicalDevice = m_physDev;
    bctx.fDevice = m_device;
    bctx.fQueue = m_queue;
    bctx.fGraphicsQueueIndex = m_queueIndex;
    bctx.fMaxAPIVersion = apiVersion;
    bctx.fMemoryAllocator = m_alloc;
    bctx.fGetProc = [](const char* name, VkInstance inst, VkDevice dev)
                    -> PFN_vkVoidFunction {
        return dev ? vkGetDeviceProcAddr(dev, name)
                   : vkGetInstanceProcAddr(inst, name);
    };
    m_gr = GrDirectContexts::MakeVulkan(bctx);
    if (!m_gr) {
        fprintf(stderr, "[tetris] GrDirectContexts::MakeVulkan failed\n");
        return false;
    }
    return true;
}

void Renderer::platformShutdown() {
    // The base already released all of its GPU images (they held references
    // to this device's GrDirectContext), m_surface (it only borrowed the
    // scene image) and m_gr (whose destructor finished the outstanding GPU
    // work on this device and dropped its reference to the allocator). What
    // remains: the scene image + memory, the allocator's remaining
    // allocations, and the Vulkan stack itself.
    this->destroySceneImage();
    m_alloc.reset();
    if (m_device != VK_NULL_HANDLE) {
        vkDeviceWaitIdle(m_device);
        vkDestroyDevice(m_device, nullptr);
        m_device = VK_NULL_HANDLE;
        m_queue = VK_NULL_HANDLE;
    }
    if (m_instance != VK_NULL_HANDLE) {
        vkDestroyInstance(m_instance, nullptr);
        m_instance = VK_NULL_HANDLE;
    }
    m_physDev = VK_NULL_HANDLE;
}

bool Renderer::makeSceneImage(uint32_t w, uint32_t h) {
    this->destroySceneImage();

    VkImageCreateInfo ii{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ii.imageType = VK_IMAGE_TYPE_2D;
    // R8G8B8A8 (memory bytes R,G,B,A). The exported dma-buf carries the
    // matching DRM_FORMAT_ABGR8888 fourcc ([31:0] A:B:G:R little-endian =
    // bytes R,G,B,A), which is exactly what the GL area's import expects —
    // the same contract the old bgfx RGBA8 texture had.
    ii.format = VK_FORMAT_R8G8B8A8_UNORM;
    ii.extent = {w, h, 1};
    ii.mipLevels = 1;
    ii.arrayLayers = 1;
    ii.samples = VK_SAMPLE_COUNT_1_BIT;
    // LINEAR (most vendors) or OPTIMAL (NVIDIA): the dma-buf import in the
    // GL area must describe the same layout (modifier 0 + row pitch, or
    // NVIDIA's block-linear modifier + synthetic pitch) — see
    // kNvidiaDmaBufModifier and the window's importDmaBuf.
    ii.tiling = sceneTiling(m_nvidia);
    // What the wrap path validates (GrVkGpu::check_image_info /
    // check_rt_image_info): color attachment + the transfer bits.
    ii.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
               VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
               VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    ii.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ii.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    // No creation flags: the image needs none to be backed by dma-buf
    // exportable memory — the allocator marks the memory exportable
    // (VkExportMemoryAllocateInfo, see DedicatedAllocator::alloc), and that
    // is all vkGetMemoryFdKHR requires (any Vulkan version).
    if (vkCreateImage(m_device, &ii, nullptr, &m_sceneImage) != VK_SUCCESS) {
        fprintf(stderr, "[tetris] vkCreateImage (%ux%u) failed\n", w, h);
        return false;
    }

    if (m_alloc->allocateImageMemory(
                m_sceneImage,
                skgpu::VulkanMemoryAllocator::kNone_AllocationPropertyFlag,
                &m_sceneMem) != VK_SUCCESS) {
        fprintf(stderr, "[tetris] scene image memory allocation failed (%ux%u)\n", w, h);
        vkDestroyImage(m_device, m_sceneImage, nullptr);
        m_sceneImage = VK_NULL_HANDLE;
        return false;
    }
    skgpu::VulkanAlloc alloc;
    m_alloc->getAllocInfo(m_sceneMem, &alloc);
    m_sceneVkMem = alloc.fMemory;
    if (vkBindImageMemory(m_device, m_sceneImage, alloc.fMemory,
                          alloc.fOffset) != VK_SUCCESS) {
        fprintf(stderr, "[tetris] vkBindImageMemory failed\n");
        m_alloc->freeMemory(m_sceneMem);
        m_sceneMem = 0;
        vkDestroyImage(m_device, m_sceneImage, nullptr);
        m_sceneImage = VK_NULL_HANDLE;
        return false;
    }

    // The row pitch the GL area's dma-buf import expects (plane 0). For the
    // optimal (NVIDIA) path the driver reports no row pitch and its EGL
    // importer still wants a plausible non-zero plane-0 pitch attribute:
    // width * 4 bytes (R8G8B8A8) is the natural value.
    VkImageSubresource sub{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0};
    VkSubresourceLayout layout{};
    vkGetImageSubresourceLayout(m_device, m_sceneImage, &sub, &layout);
    m_scenePitch = m_nvidia ? w * 4 : (uint32_t)layout.rowPitch;
    return true;
}

void Renderer::destroySceneImage() {
    // Drop the borrowed surface first (it holds views into the image).
    m_surface.reset();
    if (m_sceneImage != VK_NULL_HANDLE) {
        vkDestroyImage(m_device, m_sceneImage, nullptr);
        m_sceneImage = VK_NULL_HANDLE;
    }
    if (m_sceneMem != 0) {
        m_alloc->freeMemory(m_sceneMem);
        m_sceneMem = 0;
        m_sceneVkMem = VK_NULL_HANDLE;
    }
    m_scenePitch = 0;
}

bool Renderer::platformResize(uint32_t w, uint32_t h) {
    if (!m_gr) return false;
    if (!this->makeSceneImage(w, h)) return false;

    GrVkImageInfo info;
    info.fImage = m_sceneImage;
    m_alloc->getAllocInfo(m_sceneMem, &info.fAlloc);
    info.fImageTiling = sceneTiling(m_nvidia);
    info.fImageLayout = VK_IMAGE_LAYOUT_GENERAL;
    info.fFormat = VK_FORMAT_R8G8B8A8_UNORM;
    info.fImageUsageFlags = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                            VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                            VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    info.fSampleCount = 1;
    info.fLevelCount = 1;
    // fCurrentQueueFamily stays VK_QUEUE_FAMILY_IGNORED (exclusive sharing;
    // only our queue ever submits to it).
    const GrBackendRenderTarget rt =
            GrBackendRenderTargets::MakeVk((int)w, (int)h, info);
    // kRGBA_8888 (memory bytes R,G,B,A), NOT kN32 (kBGRA_8888, bytes
    // B,G,R,A): the surface's color type must describe the backend image's
    // actual byte order (R8G8B8A8), or CPU reads (the screenshot) come out
    // with R and B swapped. This is Skia's own mapping (GrVkCaps:
    // kRGBA_8888 <-> VK_FORMAT_R8G8B8A8_UNORM on little-endian).
    m_surface = SkSurfaces::WrapBackendRenderTarget(
            m_gr.get(), rt, kTopLeft_GrSurfaceOrigin,
            kRGBA_8888_SkColorType, SkColorSpace::MakeSRGB(), nullptr);
    if (!m_surface) {
        fprintf(stderr, "[tetris] wrapping the scene image as a SkSurface failed\n");
        this->destroySceneImage();
        return false;
    }
    return true;
}

void Renderer::platformPresentFrame() {
    if (m_sceneImage == VK_NULL_HANDLE || m_sceneVkMem == VK_NULL_HANDLE) {
        return;
    }
    // The dma-buf must contain a finished frame: wait for the GPU to be idle
    // (the base endFrame() flushed the draws; this also paces the frame).
    vkQueueWaitIdle(m_queue);

    VkMemoryGetFdInfoKHR fi{};
    fi.sType = VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR;
    fi.memory = m_sceneVkMem;
    fi.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
    int fd = -1;
    const VkResult expRes = m_getMemoryFd(m_device, &fi, &fd);
    if (expRes == VK_SUCCESS && fd >= 0) {
        // Hand the frame to the UI layer: it imports the dma-buf into the GL
        // area's context (modifier 0 = linear + row pitch on most vendors;
        // NVIDIA's block-linear modifier + synthetic pitch — see
        // kNvidiaDmaBufModifier), blits it 1:1, and owns/closes the fd from
        // here on (after the import, or defensively if the frame is replaced
        // before it is consumed). Do NOT close it here — that would be a
        // double close.
        uiWindowSetFrameImage(fd,
                              m_nvidia ? kNvidiaDmaBufModifier : 0,
                              m_scenePitch);
    } else {
        fprintf(stderr, "[tetris] vkGetMemoryFdKHR failed (0x%08X)\n",
                (unsigned)expRes);
    }
}

}  // namespace gamewindow::platform::gtk

namespace gamewindow {

std::unique_ptr<Renderer> createRenderer() {
    return std::make_unique<platform::gtk::Renderer>();
}

}  // namespace gamewindow
