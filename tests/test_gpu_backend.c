#define _POSIX_C_SOURCE 200809L
#include "virtio_gpu_backend.h"
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(HV_TEST_EGL)
unsigned eglReleaseThread(void) { return 1; }
#elif defined(HV_TEST_RENDERER)
static int flags, cleaned;
int test_flags(void) { return flags; }
int test_cleaned(void) { return cleaned; }
int virgl_renderer_init(void *cookie, int value, HvGpuCallbacks *callbacks) {
    (void)cookie;
    flags = value;
    return callbacks->version != 4 || !callbacks->write_context_fence ||
        ((value & 1) && getenv("HV_TEST_FAIL_EGL"));
}
void virgl_renderer_cleanup(void *cookie) { (void)cookie; cleaned++; }
void virgl_renderer_get_cap_set(uint32_t id, uint32_t *version, uint32_t *size) {
    *version = id == 2 ? 2 : 0;
    *size = getenv("HV_TEST_NO_CAPS") ? 0 : id == 4 ? 160 : id == 7 || id == 2 ? 8 : 0;
}
void virgl_renderer_fill_caps(uint32_t id, uint32_t version, void *data) {
    (void)version;
    uint32_t *caps = data;
    caps[0] = 1;
    caps[1] = id == 7 ? 1 : 0x00404357;
    if (id == 4) caps[4] = 1;
}
/* These exports are bound but not called by the initialization tests. */
#define EXPORT(name) void virgl_renderer_##name(void) {}
EXPORT(resource_create) EXPORT(resource_unref) EXPORT(resource_create_blob)
EXPORT(resource_map) EXPORT(resource_unmap) EXPORT(resource_get_map_info)
EXPORT(resource_attach_iov) EXPORT(resource_detach_iov) EXPORT(context_create)
EXPORT(context_destroy) EXPORT(submit_cmd) EXPORT(transfer_read_iov)
EXPORT(transfer_write_iov) EXPORT(ctx_attach_resource) EXPORT(ctx_detach_resource)
EXPORT(create_fence) EXPORT(context_create_fence) EXPORT(poll) EXPORT(reset)
EXPORT(context_create_with_flags)
EXPORT(force_ctx_0)
#ifdef HV_TEST_CREATION_TAG
uint64_t virgl_renderer_neptune_creation_contract_tag(void) { return 0x1122334455667788ull; }
#endif
#ifdef HV_TEST_CREATION_CONTROL
int virgl_renderer_neptune_creation_control(uint32_t ctx, int import, uint64_t tag, int fd) {
    return ctx == 17 && import == 0 && tag == 0x1122334455667788ull && fd == 99 ? 0 : 22;
}
#endif
#else
static void fence(void *cookie, uint32_t id) { (void)cookie; (void)id; }
static void context_fence(void *cookie, uint32_t ctx, uint32_t ring, uint64_t id) {
    (void)cookie; (void)ctx; (void)ring; (void)id;
}
#define CHECK(condition) do { if (!(condition)) { \
    fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #condition); return 1; } } while (0)
int main(int argc, char **argv) {
    CHECK(argc == 2);
    setenv("HV_VIRGL_LIBRARY", argv[1], 1);
    void *lib = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
    CHECK(lib);
    int (*flags)(void) = dlsym(lib, "test_flags");
    int (*cleaned)(void) = dlsym(lib, "test_cleaned");
    CHECK(flags && cleaned);
    HvVirtioGpuBackend backend;
    unsetenv("HV_GPU_PROTOCOL");
    CHECK(!hv_virtio_gpu_backend_open(&backend, NULL, fence, context_fence));
    CHECK(backend.capset_id == 7 && backend.capset_size == 8);
    CHECK(backend.global_fence_synchronous && (flags() & (1 << 15)));
    CHECK(!(flags() & (1 << 6)));
    int expected_creation = dlsym(lib, "virgl_renderer_neptune_creation_control") &&
        dlsym(lib, "virgl_renderer_neptune_creation_contract_tag");
    CHECK(!!backend.neptune_creation_control == expected_creation &&
        !!backend.neptune_creation_contract_tag == expected_creation);
    if (expected_creation) {
        CHECK(backend.neptune_creation_contract_tag() == 0x1122334455667788ull);
        CHECK(!backend.neptune_creation_control(17, 0, backend.neptune_creation_contract_tag(), 99));
    }
    hv_virtio_gpu_backend_close(&backend);
    CHECK(!backend.available && !backend.handle && cleaned() == 1);
    setenv("HV_GPU_PROTOCOL", "venus", 1);
    CHECK(!hv_virtio_gpu_backend_open(&backend, NULL, fence, context_fence));
    CHECK(backend.capset_id == 4 && backend.capset_size == 160);
    CHECK(!backend.neptune_creation_control && !backend.neptune_creation_contract_tag);
    CHECK(backend.virgl2_version == 2 && backend.virgl2_size == 8);
    CHECK((flags() & ((1 << 0) | (1 << 3) | (1 << 4))) == ((1 << 0) | (1 << 3) | (1 << 4)));
    CHECK(!(flags() & (1 << 7)));
    CHECK(backend.init_status == HV_GPU_INIT_READY);
    CHECK(!backend.global_fence_synchronous);
    CHECK((flags() & ((1 << 1) | (1 << 6) | (1 << 8))) == ((1 << 1) | (1 << 6) | (1 << 8)));
    CHECK(!(flags() & ((1 << 14) | (1 << 15))));
    hv_virtio_gpu_backend_close(&backend);
    setenv("HV_TEST_FAIL_EGL", "1", 1);
    CHECK(!hv_virtio_gpu_backend_open(&backend, NULL, fence, context_fence));
    CHECK(backend.capset_id == 4 && !backend.virgl2_size && (flags() & (1 << 7)));
    hv_virtio_gpu_backend_close(&backend);
    unsetenv("HV_TEST_FAIL_EGL");
    int count = cleaned();
    setenv("HV_TEST_NO_CAPS", "1", 1);
    CHECK(hv_virtio_gpu_backend_open(&backend, NULL, fence, context_fence) < 0);
    CHECK(!backend.available && !backend.handle && cleaned() == count + 2);
    CHECK(backend.init_status == HV_GPU_INIT_CAPSET);
    unsetenv("HV_TEST_NO_CAPS");
    setenv("HV_GPU_PROTOCOL", "bad-mode", 1);
    CHECK(hv_virtio_gpu_backend_open(&backend, NULL, fence, context_fence) < 0);
    CHECK(!backend.available && !backend.handle && cleaned() == count + 2);
    CHECK(backend.init_status == HV_GPU_INIT_PROTOCOL);
    dlclose(lib);
    puts("PASS: protocol flags, caps validation, cleanup and invalid mode rejection");
    return 0;
}
#endif
