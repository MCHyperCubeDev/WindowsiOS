/* Portable archive validation tests; actual GPU continuation has a separate
 * Android probe. Run with npt_creation.c and the generated shader fixtures. */
#include "npt_creation.h"
#include "checkpoint_shaders.h"
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <windows.h>
#include <fcntl.h>
#include <io.h>
/* MinGW's tmpfile uses a drive-root filename; honor the caller's TEMP folder. */
static FILE *archive_tmpfile(void)
{
    char directory[MAX_PATH], path[MAX_PATH];
    if (!GetTempPathA(sizeof(directory), directory) ||
        !GetTempFileNameA(directory, "npt", 0, path)) return NULL;
    int fd = _open(path, _O_RDWR | _O_BINARY | _O_TEMPORARY);
    if (fd < 0) { DeleteFileA(path); return NULL; }
    FILE *file = _fdopen(fd, "w+b");
    if (!file) _close(fd);
    return file;
}
#define tmpfile archive_tmpfile
#endif

static void put(uint8_t *bytes, uint64_t value, unsigned size)
{ for (unsigned i = 0; i < size; i++) bytes[i] = value >> (i*8); }
static struct npt_creation_record records[7];
static uint8_t texture[44 + 4*4*4], pipeline[NPT_CREATION_CONTEXT11_STATE_SIZE];

static void initialize(void)
{
    memset(records, 0, sizeof(records));
    memset(texture, 0, sizeof(texture)); memset(pipeline, 0, sizeof(pipeline));
    put(texture, 4, 4); put(texture+4, 4, 4);
    put(texture+8, 1, 4); put(texture+12, 1, 4); put(texture+16, 28, 4);
    put(texture+20, 1, 4); put(texture+32, 32, 4);
    memset(texture+44, 0x73, sizeof(texture)-44);
    records[0] = (struct npt_creation_record) { .id = 11, .object_type = 1,
        .kind = NPT_CREATION_DEVICE11_DEFAULT, .argument = 0xb000 };
    records[1] = (struct npt_creation_record) { .id = 23, .parent_id = 11, .object_type = 2,
        .kind = NPT_CREATION_TEXTURE2D11, .argument = 64,
        .payload_size = sizeof(texture), .payload = texture };
    records[2] = (struct npt_creation_record) { .id = 31, .parent_id = 11, .object_type = 3,
        .kind = NPT_CREATION_VERTEX_SHADER11, .argument = sizeof(checkpoint_vs),
        .payload_size = sizeof(checkpoint_vs), .payload = (uint8_t *)checkpoint_vs };
    records[3] = (struct npt_creation_record) { .id = 32, .parent_id = 11, .object_type = 4,
        .kind = NPT_CREATION_PIXEL_SHADER11, .argument = sizeof(checkpoint_ps),
        .payload_size = sizeof(checkpoint_ps), .payload = (uint8_t *)checkpoint_ps };
    records[4] = (struct npt_creation_record) { .id = 33, .parent_id = 23, .object_type = 5,
        .kind = NPT_CREATION_RENDER_TARGET11 };
    /* A second device catches accidental cross-device binding acceptance. */
    records[5] = records[0]; records[5].id = 99;
    put(pipeline, 1, 4); put(pipeline+4, 4, 4); put(pipeline+8, 1, 4);
    put(pipeline+16, 31, 8); put(pipeline+24, 32, 8); put(pipeline+32, 33, 8);
    put(pipeline+48, 0x40800000u, 4); put(pipeline+52, 0x40800000u, 4);
    put(pipeline+60, 0x3f800000u, 4);
    records[6] = (struct npt_creation_record) { .id = 12, .parent_id = 11, .object_type = 6,
        .kind = NPT_CREATION_CONTEXT11_IMMEDIATE, .payload_size = sizeof(pipeline), .payload = pipeline };
}
static void reject(void)
{
    FILE *file = tmpfile(); assert(file);
    assert(npt_creation_write(file, 123, records, 7));
    assert(!ftell(file)); fclose(file);
}
static unsigned created, destroyed, fail_step;
static uint64_t destruction[7];
static int create(const struct npt_creation_record *record, void *parent, void **out, void *cookie)
{
    (void)cookie;
    if (record->parent_id) assert(parent == (void *)(uintptr_t)record->parent_id);
    else assert(!parent);
    *out = (void *)(uintptr_t)record->id;
    return created++ == fail_step ? EIO : 0;
}
static void destroy(const struct npt_creation_record *record, void *object, void *cookie)
{
    (void)cookie; assert(object == (void *)(uintptr_t)record->id);
    destruction[destroyed++] = record->id;
}
int main(void)
{
    initialize();
    FILE *file = tmpfile(); assert(file);
    assert(!npt_creation_write(file, 123, records, 7));
    long size = ftell(file); assert(size > 500); rewind(file);
    struct npt_creation_record *decoded = NULL; uint32_t count = 0;
    assert(!npt_creation_read(file, 123, &decoded, &count) && count == 7);
    for (uint32_t i = 0; i < count; i++) {
        assert(decoded[i].id == records[i].id && decoded[i].kind == records[i].kind);
        assert(decoded[i].payload_size == records[i].payload_size);
        if (records[i].payload_size)
            assert(!memcmp(decoded[i].payload, records[i].payload, records[i].payload_size));
    }
    npt_creation_free(decoded, count);
    const struct npt_creation_replay_callbacks callbacks = { create, destroy };
    for (fail_step = 0; fail_step < 7; fail_step++) {
        created = destroyed = 0;
        assert(npt_creation_replay(records, 7, &callbacks, NULL) == EIO);
        assert(created == fail_step+1 && destroyed == created);
        for (unsigned j = 0; j < destroyed; j++)
            assert(destruction[j] == records[fail_step-j].id);
    }
    created = destroyed = 0; fail_step = 99;
    assert(!npt_creation_replay(records, 7, &callbacks, NULL) && created == 7 && !destroyed);
    for (unsigned invalid = 0; invalid < 15; invalid++) {
        initialize();
        switch (invalid) {
        case 0: records[4].parent_id = 999; break;
        case 1: records[4].parent_id = 11; break;
        case 2: records[2].parent_id = 99; break; /* Later parent. */
        case 3: records[6].parent_id = 99; break; /* Cross-device shaders. */
        case 4: put(pipeline+16, 999, 8); break;
        case 5: put(pipeline+24, 31, 8); break; /* VS as PS. */
        case 6: put(pipeline+32, 23, 8); break; /* Texture as view. */
        case 7: put(pipeline+8, 17, 4); break;
        case 8: put(pipeline+40, 0x7fc00000u, 4); break; /* NaN. */
        case 9: put(pipeline+52, 0xbf800000u, 4); break; /* Negative height. */
        case 10: pipeline[64] = 1; break; /* Nonzero unused viewport. */
        case 11: records[2].argument++; break;
        case 12: records[6].payload_size--; break;
        case 13: put(texture+32, 8, 4); break; /* Non-renderable parent. */
        case 14: records[3].id = 31; break;
        }
        reject();
        created = destroyed = 0;
        assert(npt_creation_replay(records, 7, &callbacks, NULL) && !created && !destroyed);
    }
    uint8_t *shader = malloc(sizeof(checkpoint_vs)); assert(shader);
    for (unsigned invalid = 0; invalid < 5; invalid++) {
        initialize(); memcpy(shader, checkpoint_vs, sizeof(checkpoint_vs));
        records[2].payload = shader;
        if (invalid == 0) shader[0] ^= 1;
        if (invalid == 1) put(shader+20, 2, 4);
        if (invalid == 2) put(shader+24, sizeof(checkpoint_vs)-1, 4);
        if (invalid == 3) put(shader+28, UINT32_MAX, 4);
        if (invalid == 4) put(shader+32, UINT32_MAX, 4);
        reject();
    }
    free(shader);
    rewind(file);
    uint8_t *bytes = malloc(size); assert(bytes);
    assert(fread(bytes, 1, size, file) == (size_t)size); fclose(file);
    /* Every prefix must fail; corrupt each byte to exercise metadata/payload CRC. */
    for (long i = 0; i < size; i++) {
        FILE *bad = tmpfile(); assert(bad);
        assert(fwrite(bytes, 1, i, bad) == (size_t)i); rewind(bad);
        decoded = NULL; count = 99;
        assert(npt_creation_read(bad, 123, &decoded, &count) && !decoded && !count);
        fclose(bad);
        bytes[i] ^= 0x80;
        bad = tmpfile(); assert(bad);
        assert(fwrite(bytes, 1, size, bad) == (size_t)size); rewind(bad);
        assert(npt_creation_read(bad, 123, &decoded, &count) && !decoded && !count);
        fclose(bad); bytes[i] ^= 0x80;
    }
    free(bytes);
    puts("PASS D3D11 pipeline archive dependencies, bytecode, geometry, rollback, every prefix and byte CRC");
    return 0;
}
