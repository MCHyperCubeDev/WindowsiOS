#ifndef WINDOWSIOS_NEPTUNE_DESKTOP_H
#define WINDOWSIOS_NEPTUNE_DESKTOP_H
#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define NPT_DESKTOP_ABI 1u
/* Serialize calls on the device thread; retire callbacks run on worker threads. */
typedef void (*NptDesktopRetire)(uint32_t context, uint32_t ring, uint64_t fence);
typedef struct NptDesktopResource {
    uint64_t size;
    void *mapping;
    void *texture_handle;
    int32_t descriptor;
    uint32_t kind; /* 1=shared memory, 2=opaque GPU texture */
    uint32_t map_info;
    uint32_t format;
    uint32_t nt_handle;
} NptDesktopResource;

uint32_t npt_desktop_abi(void);
int npt_desktop_init(NptDesktopRetire retire);
void npt_desktop_cleanup(void);
uint32_t npt_desktop_capset(void *data, uint32_t capacity);
int npt_desktop_context_create(uint32_t context, uint32_t flags, const char *name, uint32_t length);
void npt_desktop_context_destroy(uint32_t context);
int npt_desktop_submit(uint32_t context, void *commands, uint32_t length);
int npt_desktop_fence(uint32_t context, uint32_t ring, uint64_t fence);
/* output must be empty or released before reuse; release accepts a zeroed value. */
int npt_desktop_blob_create(uint32_t context, uint32_t resource, uint64_t blob,
    uint64_t size, uint32_t flags, NptDesktopResource *output);
int npt_desktop_resource_attach(uint32_t context, uint32_t resource, const NptDesktopResource *source);
/* Owns independent handles/views, including after renderer/context teardown. */
int npt_desktop_resource_ref(const NptDesktopResource *source, NptDesktopResource *output);
void npt_desktop_resource_detach(uint32_t context, uint32_t resource);
void npt_desktop_resource_release(NptDesktopResource *resource);

#ifdef __cplusplus
}
#endif
#endif
