#include <windows.h>
#include <stdio.h>
#include <string.h>
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    if (argc != 2)
        return 2;
    HMODULE loader = LoadLibraryExA(argv[1], NULL, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!loader) {
        printf("LoadLibrary: %lu\n", GetLastError());
        return 3;
    }
    PFN_vkGetInstanceProcAddr get_proc =
        (PFN_vkGetInstanceProcAddr)GetProcAddress(loader, "vkGetInstanceProcAddr");
    if (!get_proc)
        return 4;
    PFN_vkCreateInstance create_instance =
        (PFN_vkCreateInstance)get_proc(NULL, "vkCreateInstance");
    if (!create_instance)
        return 5;
    VkApplicationInfo application = {
        .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
        .pApplicationName = "Venus extension diagnosis",
        .apiVersion = VK_API_VERSION_1_3,
    };
    VkInstanceCreateInfo info = {
        .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
        .pApplicationInfo = &application,
    };
    VkInstance instance;
    VkResult result = create_instance(&info, NULL, &instance);
    printf("vkCreateInstance: %d\n", result);
    if (result != VK_SUCCESS)
        return 6;
    PFN_vkEnumeratePhysicalDevices enumerate_devices =
        (PFN_vkEnumeratePhysicalDevices)get_proc(instance, "vkEnumeratePhysicalDevices");
    PFN_vkGetPhysicalDeviceProperties get_properties =
        (PFN_vkGetPhysicalDeviceProperties)get_proc(instance, "vkGetPhysicalDeviceProperties");
    PFN_vkEnumerateDeviceExtensionProperties enumerate_extensions =
        (PFN_vkEnumerateDeviceExtensionProperties)get_proc(instance, "vkEnumerateDeviceExtensionProperties");
    PFN_vkDestroyInstance destroy_instance =
        (PFN_vkDestroyInstance)get_proc(instance, "vkDestroyInstance");
    if (!enumerate_devices || !get_properties || !enumerate_extensions || !destroy_instance)
        return 7;
    VkPhysicalDevice devices[8];
    uint32_t device_count = 8;
    result = enumerate_devices(instance, &device_count, devices);
    printf("vkEnumeratePhysicalDevices: %d, count=%u\n", result, device_count);
    int exit_code = result == VK_SUCCESS && device_count ? 0 : 8;
    for (uint32_t index = 0; index < device_count && result == VK_SUCCESS; index++) {
        VkPhysicalDeviceProperties properties;
        get_properties(devices[index], &properties);
        printf("Device: %s VID=%04x DID=%04x\n",
               properties.deviceName, properties.vendorID, properties.deviceID);
        VkExtensionProperties extensions[512];
        uint32_t extension_count = 512;
        result = enumerate_extensions(devices[index], NULL, &extension_count, extensions);
        if (result != VK_SUCCESS) {
            printf("vkEnumerateDeviceExtensionProperties: %d\n", result);
            exit_code = 9;
            break;
        }
        const char *names[] = {
            "VK_EXT_image_drm_format_modifier",
            "VK_KHR_external_memory_win32",
            "VK_KHR_external_semaphore_win32",
            "VK_KHR_swapchain",
        };
        for (unsigned name = 0; name < sizeof names / sizeof *names; name++) {
            int present = 0;
            for (uint32_t extension = 0; extension < extension_count; extension++)
                present |= !strcmp(names[name], extensions[extension].extensionName);
            printf("%s=%s\n", names[name], present ? "PRESENT" : "ABSENT");
        }
    }
    destroy_instance(instance, NULL);
    FreeLibrary(loader);
    return exit_code;
}
