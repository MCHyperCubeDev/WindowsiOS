/* Independent ARM64 Android probe; no VM, render resources, queues, or mocks.
 * Uses the public same-process proxy because direct npt_renderer_* entry points
 * are hidden in the installed shared library. The fence channel is never attached.
 * Wire layout follows generated npt_protocol_host_toplevel.h (CreateDevice),
 * npt_protocol_host_id3d12device.h (CreateFence), and id3d12fence.h (Signal):
 * 24-byte header, uint64 pointer-present count, and 16-byte native GUID.
 * submit success is transport-only; the record/value assertions establish that
 * actual backend COM objects were created and replayed successfully.
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

typedef int (*init_fn)(void *, int, void *);
typedef void (*cleanup_fn)(void *);
typedef int (*ctx_create_fn)(uint32_t, uint32_t, uint32_t, const char *);
typedef void (*ctx_destroy_fn)(uint32_t);
typedef int (*submit_fn)(void *, int, int);
typedef int (*archive_fn)(uint32_t, int, uint64_t, int);
typedef uint64_t (*tag_fn)(void);

typedef struct { int version; void *slots[16]; } callbacks;

static int check(int ok, const char *what) {
    printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
    return ok ? 0 : 1;
}
static void put32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static void put64(uint8_t *p, uint64_t v) { memcpy(p, &v, 8); }
static uint64_t get64(const uint8_t *p) { uint64_t value; memcpy(&value, p, 8); return value; }
static uint32_t get32(const uint8_t *p) { uint32_t value; memcpy(&value, p, 4); return value; }
static int verify_archive(int fd, uint64_t tag) {
    uint8_t bytes[136];
    if (lseek(fd, 0, SEEK_END) != sizeof bytes || lseek(fd, 0, SEEK_SET) < 0 ||
        read(fd, bytes, sizeof bytes) != sizeof bytes)
        return check(0, "read exact device+fence archive");
    int failed = check(!memcmp(bytes, "NPTCREAT", 8) && get32(bytes + 8) == 1 &&
        get32(bytes + 12) == 2 && get64(bytes + 16) == tag,
        "archive v1 contains exactly two matching-contract records");
    failed += check(get64(bytes + 24) == 1 && get32(bytes + 40) == 2 &&
        get32(bytes + 44) == 139 && get64(bytes + 80) == 2 &&
        get64(bytes + 88) == 1 && get32(bytes + 96) == 3 && get32(bytes + 100) == 128,
        "archive contains actual device 1 and private fence 2 parented to device 1");
    printf("actual_COM_GetCompletedValue=%llu\n", (unsigned long long)get64(bytes + 120));
    failed += check(get64(bytes + 120) == 7, "actual COM GetCompletedValue captured signaled value 7");
    return failed;
}
enum { BUFFER_BYTES = 65536 + 257, BUFFER_ARCHIVE_BYTES = 24 + 3 * 64 + 2 * BUFFER_BYTES };
static const uint8_t buffer_device_iid[16] = {
    0xf1,0x19,0x98,0x18, 0xb6,0x1d, 0x57,0x4b,
    0xbe,0x54,0x18,0x21,0x33,0x9b,0x85,0xf7 };
static const uint8_t resource_iid[16] = {
    0xbe,0x42,0x64,0x69, 0x2e,0xa7, 0x59,0x40,
    0xbc,0x79,0x5b,0x5c,0x98,0x04,0x0f,0xad };
static uint32_t crc_bytes(uint32_t crc, const uint8_t *bytes, size_t size) {
    for (size_t index = 0; index < size; index++) {
        crc ^= bytes[index];
        for (unsigned bit = 0; bit < 8; bit++)
            crc = (crc >> 1) ^ (0xedb88320u & (0u - (crc & 1u)));
    }
    return crc;
}
static uint8_t expected_byte(size_t index, uint32_t heap) {
    return (uint8_t)((index * 73u + (index / 256u) * 19u + heap * 41u) & 255u);
}
static void buffer_record(uint8_t *record, uint64_t id, uint32_t heap) {
    put64(record, id);
    put64(record + 8, heap ? 1 : 0);
    put32(record + 16, heap ? 4 : 2);
    put32(record + 20, heap ? 126 : 139);
    memcpy(record + 24, heap ? resource_iid : buffer_device_iid, 16);
    put64(record + 40, heap ? BUFFER_BYTES : 0xb000);
    put32(record + 48, heap);
    put32(record + 52, heap ? BUFFER_BYTES : 0);
    if (heap)
        for (size_t index = 0; index < BUFFER_BYTES; index++)
            record[64 + index] = expected_byte(index, heap);
    uint32_t crc = crc_bytes(UINT32_MAX, record, 56);
    crc = crc_bytes(crc, record + 64, heap ? BUFFER_BYTES : 0);
    put32(record + 56, ~crc);
}
static int seed_buffer_archive(int fd, uint64_t tag) {
    uint8_t *bytes = calloc(1, BUFFER_ARCHIVE_BYTES);
    if (!bytes) return check(0, "allocate v2 buffer archive");
    memcpy(bytes, "NPTCREAT", 8);
    put32(bytes + 8, 2); put32(bytes + 12, 3); put64(bytes + 16, tag);
    buffer_record(bytes + 24, 1, 0);
    buffer_record(bytes + 88, 2, 2);
    buffer_record(bytes + 152 + BUFFER_BYTES, 3, 3);
    int failed = check(write(fd, bytes, BUFFER_ARCHIVE_BYTES) == BUFFER_ARCHIVE_BYTES,
                       "write canonical v2 device+UPLOAD+READBACK seed with payload CRC");
    free(bytes);
    return failed;
}
static int verify_buffer_archive(int fd, uint64_t tag) {
    uint8_t *bytes = malloc(BUFFER_ARCHIVE_BYTES);
    if (!bytes) return check(0, "allocate buffer verification archive");
    int failed = 0;
    if (lseek(fd, 0, SEEK_END) != BUFFER_ARCHIVE_BYTES || lseek(fd, 0, SEEK_SET) < 0 ||
        read(fd, bytes, BUFFER_ARCHIVE_BYTES) != BUFFER_ARCHIVE_BYTES) {
        free(bytes);
        return check(0, "read exact v2 device+two-buffer archive");
    }
    failed += check(!memcmp(bytes, "NPTCREAT", 8) && get32(bytes + 8) == 2 &&
        get32(bytes + 12) == 3 && get64(bytes + 16) == tag,
        "v2 header has exact record count and public ABI contract tag");
    size_t offset = 24;
    unsigned seen = 0;
    for (unsigned ordinal = 0; ordinal < 3; ordinal++) {
        if (offset + 64 > BUFFER_ARCHIVE_BYTES) { failed++; break; }
        const uint8_t *record = bytes + offset;
        uint64_t id = get64(record);
        uint32_t heap = id == 2 ? 2 : id == 3 ? 3 : 0;
        size_t payload_size = heap ? BUFFER_BYTES : 0;
        if (id < 1 || id > 3 || (seen & (1u << id)) ||
            get32(record + 52) != payload_size || offset + 64 + payload_size > BUFFER_ARCHIVE_BYTES) {
            failed += check(0, "canonical unique buffer record id and bounded payload size");
            break;
        }
        seen |= 1u << id;
        uint8_t expected[64] = {0};
        put64(expected, id); put64(expected + 8, heap ? 1 : 0);
        put32(expected + 16, heap ? 4 : 2); put32(expected + 20, heap ? 126 : 139);
        memcpy(expected + 24, heap ? resource_iid : buffer_device_iid, 16);
        put64(expected + 40, heap ? BUFFER_BYTES : 0xb000);
        put32(expected + 48, heap); put32(expected + 52, payload_size);
        uint32_t crc = crc_bytes(UINT32_MAX, record, 56);
        crc = crc_bytes(crc, record + 64, payload_size);
        failed += check(!memcmp(record, expected, 56) && get32(record + 56) == ~crc &&
            !get32(record + 60), "record IID/type/parent/size/heap and payload CRC match ABI");
        if (heap) {
            size_t mismatch = 0;
            for (; mismatch < payload_size; mismatch++)
                if (record[64 + mismatch] != expected_byte(mismatch, heap)) break;
            printf("actual_COM_Map heap=%s bytes=%zu matched=%zu payload_crc32=0x%08x\n",
                heap == 2 ? "UPLOAD" : "READBACK", payload_size, mismatch,
                ~crc_bytes(UINT32_MAX, record + 64, payload_size));
            failed += check(mismatch == payload_size,
                heap == 2 ? "UPLOAD actual COM Map bytes exactly equal nonzero full-byte pattern" :
                            "READBACK actual COM Map bytes exactly equal nonzero full-byte pattern");
        }
        offset += 64 + payload_size;
    }
    failed += check(seen == 14 && offset == BUFFER_ARCHIVE_BYTES,
                    "exact device+UPLOAD+READBACK record set without trailing data");
    free(bytes);
    return failed;
}
static int buffer_roundtrip(archive_fn archive, uint64_t tag, int fresh) {
    const char *path = "/data/local/tmp/windowsios-neptune-real-20261127/buffer-archive.bin";
    printf("buffer_%s_process_pid=%d\n", fresh ? "fresh_import" : "seed_export", getpid());
    int fd = open(path, fresh ? O_RDONLY : O_CREAT | O_TRUNC | O_RDWR, 0600);
    int failed = check(fd >= 0, "open buffer archive");
    if (fd < 0) return failed;
    if (!fresh) failed += seed_buffer_archive(fd, tag);
    if (!failed && fresh) failed += verify_buffer_archive(fd, tag);
    if (!failed) {
        lseek(fd, 0, SEEK_SET);
        int rc = archive(1, 1, tag, fd);
        printf("buffer_import_rc=%d\n", rc);
        failed += check(rc == 0, "public control imports real committed buffers into empty Neptune context");
    }
    close(fd);
    if (!failed) {
        fd = open(fresh ? "/data/local/tmp/windowsios-neptune-real-20261127/buffer-fresh.bin" :
                         path, O_CREAT | O_TRUNC | O_RDWR, 0600);
        failed += check(fd >= 0, "open actual COM buffer capture output");
        if (fd >= 0) {
            int rc = archive(1, 0, tag, fd);
            printf("buffer_export_rc=%d\n", rc);
            failed += check(rc == 0, "public control exports fresh actual COM Map payloads");
            if (!rc) failed += verify_buffer_archive(fd, tag);
            close(fd);
        }
    }
    return failed;
}
static void header(uint8_t *p, uint32_t type, uint64_t object, uint32_t size) {
    put32(p, type); put32(p + 4, 0); put64(p + 8, object); put32(p + 16, size); put32(p + 20, 0);
}

int main(int argc, char **argv) {
    int failed = 0;
    void *renderer = dlopen("libvirglrenderer.so", RTLD_NOW | RTLD_LOCAL);
    failed += check(renderer != NULL, "load renderer");
    if (!renderer) { fprintf(stderr, "%s\n", dlerror()); return 1; }
    init_fn init = (init_fn)dlsym(renderer, "virgl_renderer_init");
    cleanup_fn cleanup = (cleanup_fn)dlsym(renderer, "virgl_renderer_cleanup");
    ctx_create_fn create = (ctx_create_fn)dlsym(renderer, "virgl_renderer_context_create_with_flags");
    ctx_destroy_fn destroy = (ctx_destroy_fn)dlsym(renderer, "virgl_renderer_context_destroy");
    submit_fn submit = (submit_fn)dlsym(renderer, "virgl_renderer_submit_cmd");
    archive_fn archive = (archive_fn)dlsym(renderer, "virgl_renderer_neptune_creation_control");
    tag_fn get_tag = (tag_fn)dlsym(renderer, "virgl_renderer_neptune_creation_contract_tag");
    failed += check(init && cleanup && create && destroy && submit && archive && get_tag,
                    "renderer exports same-process proxy Neptune and archive ABI");
    if (failed) return 1;
    uint64_t tag = get_tag();
    printf("contract_tag=0x%016llx\n", (unsigned long long)tag);
    failed += check(tag != 0, "archive contract tag is nonzero");
    if (!tag) return 1;
    callbacks cbs = {.version = 1};
    enum { NEPTUNE = 1 << 15, NO_VIRGL = 1 << 7, RENDER_SERVER = 1 << 9, USE_GUEST_VRAM = 1 << 14 };
    int cookie = 0;
    int rc = init(&cookie, NEPTUNE | RENDER_SERVER | NO_VIRGL | USE_GUEST_VRAM, &cbs);
    failed += check(rc == 0, "same-process proxy Neptune renderer initializes");
    if (rc) return 1;
    rc = create(1, 7, 16, "neptune-real.exe");
    failed += check(rc == 0, "same-process proxy Neptune context creates");
    if (rc) { cleanup(&cookie); return 1; }
    if (argc == 2 && (!strcmp(argv[1], "buffer") || !strcmp(argv[1], "buffer-import"))) {
        int fresh = !strcmp(argv[1], "buffer-import");
        failed += buffer_roundtrip(archive, tag, fresh);
        destroy(1);
        cleanup(&cookie);
        dlclose(renderer);
        return failed ? 1 : 0;
    }
    if (argc == 2 && !strcmp(argv[1], "import")) {
        printf("fresh_import_process_pid=%d\n", getpid());
        int input = open("/data/local/tmp/windowsios-neptune-real-20261127/archive.bin", O_RDONLY);
        failed += check(input >= 0, "fresh process opens previous archive");
        if (input >= 0) {
            failed += verify_archive(input, tag);
            lseek(input, 0, SEEK_SET);
            rc = archive(1, 1, tag, input);
            failed += check(rc == 0, "fresh process imports actual COM device+fence");
            close(input);
            if (rc == 0) {
                int output = open("/data/local/tmp/windowsios-neptune-real-20261127/fresh-process.bin",
                                  O_CREAT | O_TRUNC | O_RDWR, 0600);
                failed += check(output >= 0, "fresh process opens replay verification file");
                if (output >= 0) {
                    rc = archive(1, 0, tag, output);
                    failed += check(rc == 0, "fresh process re-exports actual COM fence value");
                    if (rc == 0) failed += verify_archive(output, tag);
                    close(output);
                }
            }
        }
        destroy(1);
        cleanup(&cookie);
        dlclose(renderer);
        return failed ? 1 : 0;
    }
    printf("export_process_pid=%d\n", getpid());
    static const uint8_t device_iid[16] = {
        0xf1,0x19,0x98,0x18, 0xb6,0x1d, 0x57,0x4b,
        0xbe,0x54,0x18,0x21,0x33,0x9b,0x85,0xf7 };
    uint8_t cmd[80] = {0};
    header(cmd, 0x03000000u, 0, 68);
    put64(cmd + 24, 0); put32(cmd + 32, 0xb000); put64(cmd + 36, 1);
    memcpy(cmd + 44, device_iid, 16); put64(cmd + 60, 1);
    rc = submit(cmd, 1, 68 / 4);
    failed += check(rc == 0, "real D3D12CreateDevice command submitted");
    if (rc) goto out;
    static const uint8_t fence_iid[16] = {
        0xcf,0x3d,0x75,0x0a, 0xd8,0xc4, 0x91,0x4b,
        0xad,0xf6,0xbe,0x5a,0x60,0xd9,0x5a,0x76 };
    memset(cmd, 0, sizeof cmd);
    header(cmd, 0xff008b1du, 1, 68);
    put64(cmd + 24, 0); put32(cmd + 32, 0); put64(cmd + 36, 1);
    memcpy(cmd + 44, fence_iid, 16); put64(cmd + 60, 2);
    rc = submit(cmd, 1, 68 / 4);
    failed += check(rc == 0, "real ID3D12Device::CreateFence command submitted");
    if (rc) goto out;
    memset(cmd, 0, sizeof cmd);
    header(cmd, 0xff008002u, 2, 32);
    put64(cmd + 24, 7);
    rc = submit(cmd, 1, 32 / 4);
    failed += check(rc == 0, "real ID3D12Fence::Signal command submitted");
    if (rc) goto out;

    int fd = open("/data/local/tmp/windowsios-neptune-real-20261127/archive.bin",
                  O_CREAT | O_TRUNC | O_RDWR, 0600);
    failed += check(fd >= 0, "open isolated archive file");
    if (fd < 0) goto out;
    rc = archive(1, 0, tag, fd);
    printf("export_rc=%d (%s)\n", rc, rc > 0 ? strerror(rc) : "ok");
    failed += check(rc == 0, "export real device+fence archive");
    if (rc == 0) {
        off_t bytes = lseek(fd, 0, SEEK_END);
        failed += check(bytes > 32, "archive contains serialized records");
        printf("archive_bytes=%lld\n", (long long)bytes);
        failed += verify_archive(fd, tag);
        lseek(fd, 0, SEEK_SET);
    }
    if (rc == 0) {
        destroy(1);
        rc = create(2, 7, 16, "neptune-real-import.exe");
        failed += check(rc == 0, "new Neptune context creates for archive import");
        if (rc == 0) {
            lseek(fd, 0, SEEK_SET);
            rc = archive(2, 1, tag, fd);
            failed += check(rc == 0, "import real device+fence archive");
            if (rc == 0) {
                int restored = open("/data/local/tmp/windowsios-neptune-real-20261127/restored.bin",
                                    O_CREAT | O_TRUNC | O_RDWR, 0600);
                failed += check(restored >= 0, "open replay verification archive");
                if (restored >= 0) {
                    rc = archive(2, 0, tag, restored);
                    failed += check(rc == 0, "re-export restored real COM objects");
                    if (rc == 0) failed += verify_archive(restored, tag);
                    close(restored);
                }
            }
            destroy(2);
        }
    }
    close(fd);
out:
    destroy(1);
    cleanup(&cookie);
    dlclose(renderer);
    return failed ? 1 : 0;
}
