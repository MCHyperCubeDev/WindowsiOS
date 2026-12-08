#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "vulkan/vulkan.h"

typedef PFN_vkVoidFunction (*GetInstanceProcAddrFn)(VkInstance, const char *);

int main(int argc, char **argv) {
    const char *library_name = argc > 1 ? argv[1] : "libvulkan.so";
    void *loader = dlopen(library_name, RTLD_NOW | RTLD_LOCAL);
    if (!loader) {
        fprintf(stderr, "dlopen(%s): %s\n", library_name, dlerror());
        return 1;
    }

    GetInstanceProcAddrFn get_proc =
        (GetInstanceProcAddrFn)dlsym(loader, "vkGetInstanceProcAddr");
    if (!get_proc)
        get_proc = (GetInstanceProcAddrFn)dlsym(loader, "vk_icdGetInstanceProcAddr");
    if (!get_proc) {
        fprintf(stderr, "vkGetInstanceProcAddr is missing\n");
        dlclose(loader);
        return 1;
    }

    PFN_vkCreateInstance create_instance =
        (PFN_vkCreateInstance)get_proc(NULL, "vkCreateInstance");
    if (!create_instance) {
        fprintf(stderr, "vkCreateInstance is missing\n");
        dlclose(loader);
        return 1;
    }

    VkApplicationInfo application = {
        VK_STRUCTURE_TYPE_APPLICATION_INFO, NULL, "WindowsiOS probe", 1,
        "WindowsiOS probe", 1, VK_API_VERSION_1_3
    };
    VkInstanceCreateInfo instance_info = {
        VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, NULL, 0, &application,
        0, NULL, 0, NULL
    };
    VkInstance instance;
    VkResult result = create_instance(&instance_info, NULL, &instance);
    if (result != VK_SUCCESS) {
        fprintf(stderr, "vkCreateInstance failed: %d\n", result);
        dlclose(loader);
        return 1;
    }

    PFN_vkEnumeratePhysicalDevices enumerate_devices =
        (PFN_vkEnumeratePhysicalDevices)get_proc(instance, "vkEnumeratePhysicalDevices");
    PFN_vkGetPhysicalDeviceProperties2 get_properties =
        (PFN_vkGetPhysicalDeviceProperties2)get_proc(instance, "vkGetPhysicalDeviceProperties2");
    PFN_vkDestroyInstance destroy_instance =
        (PFN_vkDestroyInstance)get_proc(instance, "vkDestroyInstance");
    PFN_vkEnumerateDeviceExtensionProperties enumerate_extensions =
        (PFN_vkEnumerateDeviceExtensionProperties)get_proc(instance, "vkEnumerateDeviceExtensionProperties");
    if (!enumerate_devices || !get_properties || !destroy_instance || !enumerate_extensions) {
        fprintf(stderr, "required Vulkan entry point is missing\n");
        if (destroy_instance) destroy_instance(instance, NULL);
        dlclose(loader);
        return 1;
    }

    uint32_t count = 0;
    result = enumerate_devices(instance, &count, NULL);
    if (result != VK_SUCCESS || !count) {
        fprintf(stderr, "no Vulkan physical device: %d count=%u\n", result, count);
        destroy_instance(instance, NULL);
        dlclose(loader);
        return 1;
    }

    VkPhysicalDevice devices[8];
    if (count > 8) count = 8;
    result = enumerate_devices(instance, &count, devices);
    if (result != VK_SUCCESS) {
        fprintf(stderr, "enumerate Vulkan physical devices failed: %d\n", result);
        destroy_instance(instance, NULL);
        dlclose(loader);
        return 1;
    }

    for (uint32_t index = 0; index < count; index++) {
        VkPhysicalDeviceProperties properties = {0};
        VkPhysicalDeviceVulkan13Properties vulkan13 = {
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_PROPERTIES
        };
        VkPhysicalDeviceProperties2 properties2 = {
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, NULL,
            properties
        };
        properties2.pNext = &vulkan13;
        get_properties(devices[index], &properties2);
        properties = properties2.properties;
        printf("device=%u name=%s api=%u.%u.%u vendor=0x%x device=0x%x\n",
            index, properties.deviceName,
            VK_VERSION_MAJOR(properties.apiVersion),
            VK_VERSION_MINOR(properties.apiVersion),
            VK_VERSION_PATCH(properties.apiVersion),
            properties.vendorID, properties.deviceID);
        printf("vulkan13 storage_alignment=%llu storage_single=%u uniform_alignment=%llu uniform_single=%u\n",
            (unsigned long long)vulkan13.storageTexelBufferOffsetAlignmentBytes,
            vulkan13.storageTexelBufferOffsetSingleTexelAlignment,
            (unsigned long long)vulkan13.uniformTexelBufferOffsetAlignmentBytes,
            vulkan13.uniformTexelBufferOffsetSingleTexelAlignment);
        uint32_t extension_count = 0;
        result = enumerate_extensions(devices[index], NULL, &extension_count, NULL);
        VkExtensionProperties *extensions = result == VK_SUCCESS && extension_count ?
            calloc(extension_count, sizeof *extensions) : NULL;
        if (!extensions || enumerate_extensions(devices[index], NULL, &extension_count, extensions) != VK_SUCCESS) {
            free(extensions);
            destroy_instance(instance, NULL);
            dlclose(loader);
            return 1;
        }
        for (uint32_t extension = 0; extension < extension_count; extension++)
            printf("extension=%s version=%u\n", extensions[extension].extensionName,
                extensions[extension].specVersion);
        free(extensions);
    }

    destroy_instance(instance, NULL);
    dlclose(loader);
    return 0;
}
