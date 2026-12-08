#define _GNU_SOURCE
#include <dlfcn.h>
#include <limits.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include <vulkan/vulkan.h>
#include <adrenotools/driver.h>

typedef void *(*OpenAdrenoFn)(int, int, const char *, const char *,
    const char *, const char *, const char *, void **);

static pthread_once_t loader_once = PTHREAD_ONCE_INIT;
static PFN_vkGetInstanceProcAddr get_instance_proc;

static void load_vulkan(void) {
    void *loader = NULL;
    if (access("/dev/kgsl-3d0", R_OK | W_OK) == 0) {
        Dl_info location;
        char directory[PATH_MAX], library[PATH_MAX];
        if (!dladdr((void *)load_vulkan, &location) || !location.dli_fname ||
            strlen(location.dli_fname) >= sizeof directory)
            return;
        strcpy(directory, location.dli_fname);
        char *separator = strrchr(directory, '/');
        if (!separator) return;
        separator[1] = '\0';
        int length = snprintf(library, sizeof library, "%slibadrenotools.so", directory);
        if (length < 0 || (size_t)length >= sizeof library) return;
        void *adreno = dlopen(library, RTLD_NOW | RTLD_LOCAL);
        OpenAdrenoFn open_adreno = adreno ?
            (OpenAdrenoFn)dlsym(adreno, "adrenotools_open_libvulkan") : NULL;
        if (open_adreno)
            loader = open_adreno(RTLD_NOW | RTLD_LOCAL, ADRENOTOOLS_DRIVER_CUSTOM, NULL, directory,
                directory, "libvulkan_turnip.so", NULL, NULL);
        if (!loader) {
            fprintf(stderr, "WindowsiOS: failed to load Turnip through AdrenoTools\n");
            return;
        }
    } else {
        loader = dlopen("libvulkan.so", RTLD_NOW | RTLD_LOCAL);
    }
    if (loader)
        get_instance_proc = (PFN_vkGetInstanceProcAddr)dlsym(loader, "vkGetInstanceProcAddr");
    if (!get_instance_proc)
        fprintf(stderr, "WindowsiOS: Vulkan loader has no vkGetInstanceProcAddr\n");
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vkGetInstanceProcAddr(
    VkInstance instance, const char *name) {
    pthread_once(&loader_once, load_vulkan);
    return get_instance_proc ? get_instance_proc(instance, name) : NULL;
}
