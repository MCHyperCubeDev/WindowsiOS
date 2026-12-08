#include <windows.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

#define DEVICE_PROCS(X) \
    X(DestroyDevice) \
    X(CreateSemaphore) \
    X(DestroySemaphore) \
    X(GetSemaphoreCounterValue) \
    X(SignalSemaphore) \
    X(WaitSemaphores) \
    X(CreateBuffer) \
    X(DestroyBuffer) \
    X(GetBufferMemoryRequirements) \
    X(AllocateMemory) \
    X(FreeMemory) \
    X(BindBufferMemory) \
    X(MapMemory) \
    X(UnmapMemory) \
    X(GetMemoryWin32HandleKHR)

typedef struct {
    VkDevice device;
    VkBuffer buffer;
    VkDeviceMemory memory;
    void *mapped;
#define DECLARE_PROC(name) PFN_vk##name name;
    DEVICE_PROCS(DECLARE_PROC)
#undef DECLARE_PROC
} TestDevice;

static void cleanup_device(TestDevice *test)
{
    if (!test->device)
        return;
    if (test->mapped)
        test->UnmapMemory(test->device, test->memory);
    if (test->buffer)
        test->DestroyBuffer(test->device, test->buffer, NULL);
    if (test->memory)
        test->FreeMemory(test->device, test->memory, NULL);
    test->DestroyDevice(test->device, NULL);
}

static int check_result(const char *operation, VkResult result)
{
    printf("%s: %d\n", operation, result);
    return result == VK_SUCCESS;
}

static int create_test_device(
    VkPhysicalDevice physical, uint32_t family,
    PFN_vkCreateDevice create_device, PFN_vkGetDeviceProcAddr get_proc,
    TestDevice *test)
{
    const float priority = 1.0f;
    const VkDeviceQueueCreateInfo queue = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueFamilyIndex = family,
        .queueCount = 1,
        .pQueuePriorities = &priority,
    };
    const VkPhysicalDeviceTimelineSemaphoreFeatures timeline = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES,
        .timelineSemaphore = VK_TRUE,
    };
    const char *extensions[] = { VK_KHR_EXTERNAL_MEMORY_WIN32_EXTENSION_NAME };
    const VkDeviceCreateInfo info = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .pNext = &timeline,
        .queueCreateInfoCount = 1,
        .pQueueCreateInfos = &queue,
        .enabledExtensionCount = 1,
        .ppEnabledExtensionNames = extensions,
    };
    if (!check_result("CreateDevice", create_device(physical, &info, NULL,
                                                   &test->device)))
        return 0;
#define LOAD_PROC(name) \
    test->name = (PFN_vk##name)get_proc(test->device, "vk" #name); \
    if (!test->name) { printf("Missing vk%s\n", #name); return 0; }
    DEVICE_PROCS(LOAD_PROC)
#undef LOAD_PROC
    return 1;
}

static int create_shared_buffer(TestDevice *test,
                                const VkPhysicalDeviceMemoryProperties *props,
                                HANDLE import_handle, uint32_t *memory_type)
{
    const VkExternalMemoryBufferCreateInfo external = {
        .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO,
        .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_KMT_BIT,
    };
    const VkBufferCreateInfo buffer_info = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .pNext = &external,
        .size = 4096,
        .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT |
                 VK_BUFFER_USAGE_TRANSFER_DST_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
    };
    if (!check_result("CreateBuffer", test->CreateBuffer(
            test->device, &buffer_info, NULL, &test->buffer)))
        return 0;
    VkMemoryRequirements requirements;
    test->GetBufferMemoryRequirements(test->device, test->buffer, &requirements);
    if (!import_handle) {
        *memory_type = UINT32_MAX;
        const VkMemoryPropertyFlags required =
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
            VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
        for (uint32_t index = 0; index < props->memoryTypeCount; index++) {
            if ((requirements.memoryTypeBits & (1u << index)) &&
                (props->memoryTypes[index].propertyFlags & required) == required) {
                *memory_type = index;
                break;
            }
        }
    }
    if (*memory_type == UINT32_MAX ||
        !(requirements.memoryTypeBits & (1u << *memory_type))) {
        puts("No compatible coherent memory type");
        return 0;
    }
    const VkExportMemoryAllocateInfo export_info = {
        .sType = VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO,
        .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_KMT_BIT,
    };
    const VkImportMemoryWin32HandleInfoKHR import_info = {
        .sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_WIN32_HANDLE_INFO_KHR,
        .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_KMT_BIT,
        .handle = import_handle,
    };
    const VkMemoryAllocateInfo allocate = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .pNext = import_handle ? (const void *)&import_info : &export_info,
        .allocationSize = requirements.size,
        .memoryTypeIndex = *memory_type,
    };
    if (!check_result("AllocateMemory", test->AllocateMemory(
            test->device, &allocate, NULL, &test->memory)) ||
        !check_result("BindBufferMemory", test->BindBufferMemory(
            test->device, test->buffer, test->memory, 0)) ||
        !check_result("MapMemory", test->MapMemory(
            test->device, test->memory, 0, VK_WHOLE_SIZE, 0, &test->mapped)))
        return 0;
    return 1;
}

int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    if (argc != 2)
        return 2;
    HMODULE loader = LoadLibraryExA(argv[1], NULL, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!loader)
        return 3;
    PFN_vkGetInstanceProcAddr get_proc =
        (PFN_vkGetInstanceProcAddr)GetProcAddress(loader, "vkGetInstanceProcAddr");
    if (!get_proc)
        return 4;
    PFN_vkCreateInstance create_instance =
        (PFN_vkCreateInstance)get_proc(NULL, "vkCreateInstance");
    const VkApplicationInfo application = {
        .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
        .pApplicationName = "Venus WDDM memory verification",
        .apiVersion = VK_API_VERSION_1_3,
    };
    const VkInstanceCreateInfo info = {
        .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
        .pApplicationInfo = &application,
    };
    VkInstance instance;
    if (!create_instance || !check_result("CreateInstance",
            create_instance(&info, NULL, &instance)))
        return 5;
#define INSTANCE_PROC(name) \
    PFN_vk##name name = (PFN_vk##name)get_proc(instance, "vk" #name); \
    if (!name) return 6;
    INSTANCE_PROC(DestroyInstance)
    INSTANCE_PROC(EnumeratePhysicalDevices)
    INSTANCE_PROC(GetPhysicalDeviceMemoryProperties)
    INSTANCE_PROC(GetPhysicalDeviceQueueFamilyProperties)
    INSTANCE_PROC(CreateDevice)
    INSTANCE_PROC(GetDeviceProcAddr)
#undef INSTANCE_PROC
    uint32_t count = 1;
    VkPhysicalDevice physical;
    if (!check_result("EnumeratePhysicalDevices",
            EnumeratePhysicalDevices(instance, &count, &physical)) || !count)
        return 7;
    VkQueueFamilyProperties queues[32];
    count = 32;
    GetPhysicalDeviceQueueFamilyProperties(physical, &count, queues);
    uint32_t family = UINT32_MAX;
    for (uint32_t index = 0; index < count; index++) {
        if (queues[index].queueCount &&
            (queues[index].queueFlags & VK_QUEUE_GRAPHICS_BIT)) {
            family = index;
            break;
        }
    }
    if (family == UINT32_MAX)
        return 8;
    VkPhysicalDeviceMemoryProperties properties;
    GetPhysicalDeviceMemoryProperties(physical, &properties);
    TestDevice owner = {0}, importer = {0};
    VkSemaphore semaphore = VK_NULL_HANDLE;
    int passed = 0;
    if (!create_test_device(physical, family, CreateDevice, GetDeviceProcAddr,
                            &owner))
        goto cleanup;
    const VkSemaphoreTypeCreateInfo type = {
        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO,
        .semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE,
    };
    const VkSemaphoreCreateInfo semaphore_info = {
        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO,
        .pNext = &type,
    };
    if (!check_result("CreateTimelineSemaphore", owner.CreateSemaphore(
            owner.device, &semaphore_info, NULL, &semaphore)))
        goto cleanup;
    const VkSemaphoreSignalInfo signal = {
        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO,
        .semaphore = semaphore,
        .value = 1,
    };
    const uint64_t value = 1;
    const VkSemaphoreWaitInfo wait = {
        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO,
        .semaphoreCount = 1,
        .pSemaphores = &semaphore,
        .pValues = &value,
    };
    if (!check_result("SignalSemaphore",
            owner.SignalSemaphore(owner.device, &signal)) ||
        !check_result("WaitSemaphores",
            owner.WaitSemaphores(owner.device, &wait, 5000000000ull)))
        goto cleanup;
    puts("TIMELINE PASS");
    uint32_t memory_type;
    if (!create_shared_buffer(&owner, &properties, NULL, &memory_type))
        goto cleanup;
    memset(owner.mapped, 0x5a, 4096);
    const VkMemoryGetWin32HandleInfoKHR export_info = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_GET_WIN32_HANDLE_INFO_KHR,
        .memory = owner.memory,
        .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_KMT_BIT,
    };
    HANDLE handle = NULL;
    if (!check_result("ExportWin32KMT", owner.GetMemoryWin32HandleKHR(
            owner.device, &export_info, &handle)) || !handle ||
        !create_test_device(physical, family, CreateDevice, GetDeviceProcAddr,
                            &importer) ||
        !create_shared_buffer(&importer, &properties, handle, &memory_type))
        goto cleanup;
    for (uint32_t index = 0; index < 4096; index++) {
        if (((uint8_t *)importer.mapped)[index] != 0x5a) {
            printf("Imported memory mismatch at %u\n", index);
            goto cleanup;
        }
    }
    memset(importer.mapped, 0xa5, 4096);
    for (uint32_t index = 0; index < 4096; index++) {
        if (((uint8_t *)owner.mapped)[index] != 0xa5) {
            printf("Owner memory mismatch at %u\n", index);
            goto cleanup;
        }
    }
    puts("CROSS-DEVICE MEMORY PASS");
    passed = 1;
cleanup:
    cleanup_device(&importer);
    if (semaphore)
        owner.DestroySemaphore(owner.device, semaphore, NULL);
    cleanup_device(&owner);
    DestroyInstance(instance, NULL);
    FreeLibrary(loader);
    return passed ? 0 : 10;
}
