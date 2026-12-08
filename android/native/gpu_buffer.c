#include "gpu_buffer.h"
#include "framebuffer.h"
#include "platform.h"

#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#define VK_USE_PLATFORM_ANDROID_KHR
#include <vulkan/vulkan.h>

#define BRIDGE_VK_FUNCTIONS(X) \
    X(DestroyInstance) X(EnumeratePhysicalDevices) \
    X(GetPhysicalDeviceQueueFamilyProperties) X(CreateDevice) X(GetDeviceProcAddr) \
    X(DestroyDevice) X(GetDeviceQueue) X(DeviceWaitIdle) \
    X(CreateCommandPool) X(DestroyCommandPool) X(AllocateCommandBuffers) X(ResetCommandPool) \
    X(BeginCommandBuffer) X(EndCommandBuffer) X(CmdPipelineBarrier) X(CmdCopyBufferToImage) \
    X(CreateBuffer) X(DestroyBuffer) X(GetBufferMemoryRequirements) X(BindBufferMemory) \
    X(CreateImage) X(DestroyImage) X(BindImageMemory) \
    X(AllocateMemory) X(FreeMemory) X(CreateFence) X(DestroyFence) X(ResetFences) \
    X(GetFenceStatus) \
    X(QueueSubmit) X(WaitForFences)

#define DECLARE(name) PFN_vk##name name;
static struct {
    BRIDGE_VK_FUNCTIONS(DECLARE)
} vk;
#undef DECLARE

typedef struct {
    VkCommandPool pool;
    VkCommandBuffer cmd;
    VkFence fence;
    VkBuffer source;
    VkDeviceMemory source_memory;
    struct stat source_stat;
    uint64_t source_size;
    AHardwareBuffer *buffer;
    VkImage image;
    VkDeviceMemory image_memory;
    uint32_t width, height, format;
    int submitted;
} HvGpuBufferSlot;

static struct {
    VkInstance instance;
    VkDevice device;
    VkQueue queue;
    uint32_t family;
    PFN_vkGetMemoryFdPropertiesKHR fd_properties;
    PFN_vkGetAndroidHardwareBufferPropertiesANDROID ahb_properties;
    HvGpuBufferSlot slots[HV_GPU_BUFFER_COUNT];
    int failed;
} bridge;

static void release_source(HvGpuBufferSlot *slot) {
    vk.DestroyBuffer(bridge.device, slot->source, NULL);
    vk.FreeMemory(bridge.device, slot->source_memory, NULL);
    slot->source = VK_NULL_HANDLE;
    slot->source_memory = VK_NULL_HANDLE;
    slot->source_size = 0;
}

static void release_image(HvGpuBufferSlot *slot) {
    vk.DestroyImage(bridge.device, slot->image, NULL);
    vk.FreeMemory(bridge.device, slot->image_memory, NULL);
    if (slot->buffer) AHardwareBuffer_release(slot->buffer);
    slot->image = VK_NULL_HANDLE;
    slot->image_memory = VK_NULL_HANDLE;
    slot->buffer = NULL;
}

void hv_gpu_buffer_reset(void) {
    if (bridge.device) {
        vk.DeviceWaitIdle(bridge.device);
        for (unsigned index = 0; index < HV_GPU_BUFFER_COUNT; index++) {
            HvGpuBufferSlot *slot = &bridge.slots[index];
            release_source(slot);
            release_image(slot);
            vk.DestroyFence(bridge.device, slot->fence, NULL);
            vk.DestroyCommandPool(bridge.device, slot->pool, NULL);
        }
        vk.DestroyDevice(bridge.device, NULL);
    }
    if (bridge.instance) vk.DestroyInstance(bridge.instance, NULL);
    memset(&bridge, 0, sizeof bridge);
}

static int start(void) {
    const VkApplicationInfo app = {
        .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_1
    };
    const VkInstanceCreateInfo info = {
        .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app
    };
    PFN_vkCreateInstance create = (PFN_vkCreateInstance)vkGetInstanceProcAddr(NULL, "vkCreateInstance");
    if (!create || create(&info, NULL, &bridge.instance)) return -1;
#define LOAD(name) vk.name = (PFN_vk##name)vkGetInstanceProcAddr(bridge.instance, "vk" #name);
    BRIDGE_VK_FUNCTIONS(LOAD)
#undef LOAD
    VkPhysicalDevice physical;
    uint32_t count = 1;
    VkResult result = vk.EnumeratePhysicalDevices(bridge.instance, &count, &physical);
    if ((result != VK_SUCCESS && result != VK_INCOMPLETE) || !count) return -1;
    VkQueueFamilyProperties families[16];
    count = 16;
    vk.GetPhysicalDeviceQueueFamilyProperties(physical, &count, families);
    for (bridge.family = 0; bridge.family < count; bridge.family++)
        if (families[bridge.family].queueFlags & VK_QUEUE_GRAPHICS_BIT) break;
    if (bridge.family == count) return -1;
    /* The DMA-BUF producer may be a guest CPU mapping and does not consume
     * exported Vulkan read fences. Keep the source copy synchronous; the
     * three destination slots still overlap GLES presentation work. */
    const char *extensions[] = {
        VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME, VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME,
        VK_EXT_QUEUE_FAMILY_FOREIGN_EXTENSION_NAME,
        VK_ANDROID_EXTERNAL_MEMORY_ANDROID_HARDWARE_BUFFER_EXTENSION_NAME
    };
    const float priority = 1;
    const VkDeviceQueueCreateInfo queue_info = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueFamilyIndex = bridge.family,
        .queueCount = 1, .pQueuePriorities = &priority
    };
    const VkDeviceCreateInfo device_info = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .queueCreateInfoCount = 1,
        .pQueueCreateInfos = &queue_info,
        .enabledExtensionCount = (uint32_t)(sizeof extensions / sizeof *extensions),
        .ppEnabledExtensionNames = extensions
    };
    if (vk.CreateDevice(physical, &device_info, NULL, &bridge.device)) return -1;
    vk.GetDeviceQueue(bridge.device, bridge.family, 0, &bridge.queue);
    bridge.fd_properties = (PFN_vkGetMemoryFdPropertiesKHR)
        vk.GetDeviceProcAddr(bridge.device, "vkGetMemoryFdPropertiesKHR");
    bridge.ahb_properties = (PFN_vkGetAndroidHardwareBufferPropertiesANDROID)
        vk.GetDeviceProcAddr(bridge.device, "vkGetAndroidHardwareBufferPropertiesANDROID");
    if (!bridge.fd_properties || !bridge.ahb_properties) return -1;
    return 0;
}

static int prepare_slot(HvGpuBufferSlot *slot) {
    const VkCommandPoolCreateInfo pool = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .queueFamilyIndex = bridge.family
    };
    if (vk.CreateCommandPool(bridge.device, &pool, NULL, &slot->pool)) return -1;
    const VkCommandBufferAllocateInfo command = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = slot->pool,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1
    };
    const VkFenceCreateInfo fence = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    if (vk.AllocateCommandBuffers(bridge.device, &command, &slot->cmd) ||
        vk.CreateFence(bridge.device, &fence, NULL, &slot->fence)) return -1;
    return 0;
}

static int import_source(HvGpuBufferSlot *slot, int fd, uint64_t size) {
    const VkExternalMemoryBufferCreateInfo external = {
        .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO,
        .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT
    };
    const VkBufferCreateInfo info = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .pNext = &external,
        .size = size, .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT
    };
    VkMemoryFdPropertiesKHR properties = {.sType = VK_STRUCTURE_TYPE_MEMORY_FD_PROPERTIES_KHR};
    if (bridge.fd_properties(bridge.device, VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT,
                             fd, &properties) ||
        vk.CreateBuffer(bridge.device, &info, NULL, &slot->source)) return -1;
    VkMemoryRequirements requirements;
    vk.GetBufferMemoryRequirements(bridge.device, slot->source, &requirements);
    uint32_t types = requirements.memoryTypeBits & properties.memoryTypeBits;
    if (!types || requirements.size > size) return -1;
    int copy = fcntl(fd, F_DUPFD_CLOEXEC, 0);
    if (copy < 0) return -1;
    const VkImportMemoryFdInfoKHR import = {
        .sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR, .fd = copy,
        .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT
    };
    const VkMemoryAllocateInfo allocation = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = &import,
        .allocationSize = size, .memoryTypeIndex = (uint32_t)__builtin_ctz(types)
    };
    if (vk.AllocateMemory(bridge.device, &allocation, NULL, &slot->source_memory)) {
        close(copy);
        return -1;
    }
    return vk.BindBufferMemory(bridge.device, slot->source, slot->source_memory, 0) ? -1 : 0;
}

static int create_image(HvGpuBufferSlot *slot, uint32_t width, uint32_t height, uint32_t format) {
    const AHardwareBuffer_Desc desc = {
        .width = width, .height = height, .layers = 1, .format = format,
        .usage = AHARDWAREBUFFER_USAGE_GPU_COLOR_OUTPUT | AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE
    };
    if (AHardwareBuffer_allocate(&desc, &slot->buffer)) return -1;
    const VkExternalMemoryImageCreateInfo external = {
        .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO,
        .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_ANDROID_HARDWARE_BUFFER_BIT_ANDROID
    };
    VkAndroidHardwareBufferFormatPropertiesANDROID properties_format = {
        .sType = VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_FORMAT_PROPERTIES_ANDROID
    };
    VkAndroidHardwareBufferPropertiesANDROID properties = {
        .sType = VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_PROPERTIES_ANDROID, .pNext = &properties_format
    };
    if (bridge.ahb_properties(bridge.device, slot->buffer, &properties) ||
        !properties.memoryTypeBits || !properties_format.format) return -1;
    const VkImageCreateInfo info = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .pNext = &external,
        .imageType = VK_IMAGE_TYPE_2D, .format = properties_format.format,
        .extent = {width, height, 1}, .mipLevels = 1, .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT
    };
    if (vk.CreateImage(bridge.device, &info, NULL, &slot->image)) return -1;
    const VkMemoryDedicatedAllocateInfo dedicated = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO, .image = slot->image
    };
    const VkImportAndroidHardwareBufferInfoANDROID import = {
        .sType = VK_STRUCTURE_TYPE_IMPORT_ANDROID_HARDWARE_BUFFER_INFO_ANDROID,
        .pNext = &dedicated, .buffer = slot->buffer
    };
    const VkMemoryAllocateInfo allocation = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = &import,
        .allocationSize = properties.allocationSize,
        .memoryTypeIndex = (uint32_t)__builtin_ctz(properties.memoryTypeBits)
    };
    if (vk.AllocateMemory(bridge.device, &allocation, NULL, &slot->image_memory) ||
        vk.BindImageMemory(bridge.device, slot->image, slot->image_memory, 0)) return -1;
    slot->width = width;
    slot->height = height;
    slot->format = format;
    return 0;
}

int hv_gpu_buffer_copy(const HvFbDisplay *fb, unsigned index, HvGpuBufferFrame *frame) {
    *frame = (HvGpuBufferFrame){0};
    if (index >= HV_GPU_BUFFER_COUNT || bridge.failed || fb->dma_fd < 0 ||
        (fb->dma_offset & 3) || (fb->stride & 3)) return -1;
    struct stat identity;
    if (fstat(fb->dma_fd, &identity)) return -1;
    struct pollfd producer = {.fd = fb->dma_fd, .events = POLLIN};
    int ready = poll(&producer, 1, 0);
    if (!ready) return 0;
    if (ready < 0 || !(producer.revents & POLLIN) ||
        (producer.revents & (POLLERR | POLLHUP | POLLNVAL))) return -1;
    if (!bridge.device && start()) goto failed;
    HvGpuBufferSlot *slot = &bridge.slots[index];
    if (slot->submitted) {
        VkResult status = vk.GetFenceStatus(bridge.device, slot->fence);
        if (status == VK_NOT_READY) return 0;
        if (status != VK_SUCCESS) goto failed;
        slot->submitted = 0;
    }
    if (!slot->pool && prepare_slot(slot)) goto failed;
    int fresh_source = !slot->source || identity.st_dev != slot->source_stat.st_dev ||
                       identity.st_ino != slot->source_stat.st_ino;
    uint64_t size = slot->source_size;
    if (fresh_source) {
        off_t allocation_size = lseek(fb->dma_fd, 0, SEEK_END);
        if (allocation_size < 0) return -1;
        size = (uint64_t)allocation_size;
    }
    if (!hv_frame_fits_buffer(fb->width, fb->height, fb->stride, fb->dma_offset, size)) return -1;
    if (fresh_source) {
        release_source(slot);
        if (import_source(slot, fb->dma_fd, size)) {
            release_source(slot);
            return -1;
        }
        slot->source_stat = identity;
        slot->source_size = size;
    }
    uint32_t format = fb->fourcc == HV_FB_AB30 ? AHARDWAREBUFFER_FORMAT_R10G10B10A2_UNORM :
                                              AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM;
    int fresh_image = !slot->buffer || slot->width != fb->width ||
                      slot->height != fb->height || slot->format != format;
    if (fresh_image) {
        release_image(slot);
        if (create_image(slot, fb->width, fb->height, format)) {
            release_image(slot);
            return -1;
        }
    }
    const VkCommandBufferBeginInfo begin = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT
    };
    if (vk.ResetCommandPool(bridge.device, slot->pool, 0) ||
        vk.BeginCommandBuffer(slot->cmd, &begin)) goto failed;
    VkImageMemoryBarrier barrier = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .oldLayout = fresh_image ? VK_IMAGE_LAYOUT_UNDEFINED : VK_IMAGE_LAYOUT_GENERAL,
        .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_FOREIGN_EXT,
        .dstQueueFamilyIndex = bridge.family,
        .image = slot->image, .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}
    };
    VkBufferMemoryBarrier source_barrier = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
        .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_EXTERNAL,
        .dstQueueFamilyIndex = bridge.family,
        .buffer = slot->source, .offset = 0, .size = VK_WHOLE_SIZE
    };
    vk.CmdPipelineBarrier(slot->cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         0, 0, NULL, 1, &source_barrier, 1, &barrier);
    const VkBufferImageCopy copy = {
        .bufferOffset = fb->dma_offset, .bufferRowLength = fb->stride / 4,
        .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
        .imageExtent = {fb->width, fb->height, 1}
    };
    vk.CmdCopyBufferToImage(slot->cmd, slot->source, slot->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
    barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    barrier.dstAccessMask = 0;
    barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    barrier.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    barrier.srcQueueFamilyIndex = bridge.family;
    barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_FOREIGN_EXT;
    source_barrier.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    source_barrier.dstAccessMask = 0;
    source_barrier.srcQueueFamilyIndex = bridge.family;
    source_barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_EXTERNAL;
    vk.CmdPipelineBarrier(slot->cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                         0, 0, NULL, 1, &source_barrier, 1, &barrier);
    const VkSubmitInfo submit = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &slot->cmd
    };
    uint64_t copy_start = hv_host_counter();
    if (vk.EndCommandBuffer(slot->cmd) || vk.ResetFences(bridge.device, 1, &slot->fence) ||
        vk.QueueSubmit(bridge.queue, 1, &submit, slot->fence)) goto failed;
    slot->submitted = 1;
    uint64_t wait_start = hv_host_counter();
    VkResult completed = vk.WaitForFences(bridge.device, 1, &slot->fence, VK_TRUE, UINT64_MAX);
    uint64_t wait_end = hv_host_counter();
    frame->copy_ticks = wait_end - copy_start;
    frame->wait_ticks = wait_end - wait_start;
    if (completed) goto failed;
    frame->buffer = slot->buffer;
    return 1;
failed:
    hv_gpu_buffer_reset();
    bridge.failed = 1;
    return -1;
}
