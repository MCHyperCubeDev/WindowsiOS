#include "npt_desktop.h"
#include "npt_context.h"
#include "npt_renderer.h"
#include "neptune_hw.h"

struct npt_context *npt_renderer_lookup_context(uint32_t context);
static struct npt_renderer_callbacks desktop_callbacks;
static bool desktop_initialized;

uint32_t npt_desktop_abi(void) { return NPT_DESKTOP_ABI; }

int npt_desktop_init(NptDesktopRetire retire)
{
    if (!retire || desktop_initialized) return 0;
    desktop_callbacks.retire_fence = retire;
    desktop_initialized = npt_renderer_init(0, &desktop_callbacks);
    return desktop_initialized;
}
void npt_desktop_cleanup(void)
{
    if (!desktop_initialized) return;
    npt_renderer_fini();
    desktop_initialized = false;
    memset(&desktop_callbacks, 0, sizeof(desktop_callbacks));
}

uint32_t npt_desktop_capset(void *data, uint32_t capacity)
{
    size_t size = npt_get_capset(NULL, 0);
    if (data && capacity >= size) npt_get_capset(data, 0);
    return (uint32_t)size;
}
int npt_desktop_context_create(uint32_t context, uint32_t flags, const char *name, uint32_t length)
{
    if (!desktop_initialized || !context || flags != VIRTGPU_DRM_CAPSET_NEPTUNE ||
        length > 64 || (length && !name)) return 0;
    return npt_renderer_create_context(context, flags, length, name);
}
void npt_desktop_context_destroy(uint32_t context)
{
    if (desktop_initialized) npt_renderer_destroy_context(context);
}
int npt_desktop_submit(uint32_t context, void *commands, uint32_t length)
{
    if (!desktop_initialized || !commands || !length || length > 16u * 1024 * 1024) return 0;
    return npt_renderer_submit_cmd(context, commands, length);
}
int npt_desktop_fence(uint32_t context, uint32_t ring, uint64_t fence)
{
    return desktop_initialized && npt_renderer_submit_fence(context, 0, ring, fence);
}
int npt_desktop_blob_create(uint32_t context, uint32_t resource, uint64_t blob,
    uint64_t size, uint32_t flags, NptDesktopResource *output)
{
    if (!desktop_initialized || !output || !resource || size > SIZE_MAX) return 0;
    memset(output, 0, sizeof(*output));
    output->descriptor = -1;
    enum virgl_resource_fd_type type;
    int fd;
    if (!npt_renderer_create_resource(context, resource, blob, size, flags,
        &type, &fd, &output->map_info, &output->format)) return 0;
    struct npt_context *ctx = npt_renderer_lookup_context(context);
    struct npt_resource *res = ctx ? npt_context_get_resource(ctx, resource) : NULL;
    if (!res) {
        npt_win32_fd_close(fd);
        npt_renderer_destroy_resource(context, resource);
        return 0;
    }
    output->size = res->size;
    output->descriptor = fd;
    if (type == VIRGL_RESOURCE_FD_SHM) {
        output->kind = 1;
        output->mapping = npt_win32_mmap(NULL, (size_t)output->size,
            PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (output->mapping == MAP_FAILED) {
            output->mapping = NULL;
            npt_desktop_resource_release(output);
            npt_renderer_destroy_resource(context, resource);
            return 0;
        }
    } else if (type == VIRGL_RESOURCE_FD_OPAQUE) {
        bool nt = false;
        output->kind = 2;
        output->texture_handle = npt_win32_shared_handle(fd, &nt);
        output->nt_handle = nt;
        if (!output->texture_handle) {
            npt_desktop_resource_release(output);
            npt_renderer_destroy_resource(context, resource);
            return 0;
        }
    } else {
        npt_desktop_resource_release(output);
        npt_renderer_destroy_resource(context, resource);
        return 0;
    }
    return 1;
}
int npt_desktop_resource_attach(uint32_t context, uint32_t resource, const NptDesktopResource *source)
{
    if (!desktop_initialized || !resource || !source ||
        source->descriptor < 0 || source->kind < 1 || source->kind > 2) return 0;
    int copy = npt_win32_fd_dup(source->descriptor);
    if (copy < 0) return 0;
    if (!npt_renderer_import_resource(context, resource,
        source->kind == 1 ? VIRGL_RESOURCE_FD_SHM : VIRGL_RESOURCE_FD_OPAQUE, copy, source->size)) {
        npt_win32_fd_close(copy);
        return 0;
    }
    return 1;
}
void npt_desktop_resource_detach(uint32_t context, uint32_t resource)
{
    if (desktop_initialized) npt_renderer_destroy_resource(context, resource);
}
int npt_desktop_resource_ref(const NptDesktopResource *source, NptDesktopResource *output)
{
    if (!source || !output || source == output || source->kind < 1 || source->kind > 2)
        return 0;
    *output = *source;
    output->mapping = NULL;
    output->texture_handle = NULL;
    output->descriptor = npt_win32_fd_dup(source->descriptor);
    if (output->descriptor < 0) {
        memset(output, 0, sizeof(*output));
        output->descriptor = -1;
        return 0;
    }
    if (source->kind == 1) {
        output->mapping = npt_win32_mmap(NULL, (size_t)output->size,
            PROT_READ | PROT_WRITE, MAP_SHARED, output->descriptor, 0);
        if (output->mapping != MAP_FAILED) return 1;
        output->mapping = NULL;
    } else {
        bool nt = false;
        output->texture_handle = npt_win32_shared_handle(output->descriptor, &nt);
        output->nt_handle = nt;
        if (output->texture_handle) return 1;
    }
    npt_desktop_resource_release(output);
    return 0;
}
void npt_desktop_resource_release(NptDesktopResource *resource)
{
    if (!resource) return;
    if (resource->kind == 1 && resource->mapping)
        munmap(resource->mapping, (size_t)resource->size);
    if (resource->kind == 1 || resource->kind == 2)
        npt_win32_fd_close(resource->descriptor);
    memset(resource, 0, sizeof(*resource));
    resource->descriptor = -1;
}
