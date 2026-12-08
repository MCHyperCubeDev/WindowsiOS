/* Actual Android D3D11 COM + production Neptune archive implementation.
 * No VM or running app is touched. Run export, then import in a new process.
 * Resources plus a restricted draw pipeline; rings/full sessions remain separate.
 */
#include "npt_context.h"
#include "npt_library.h"
#include "npt_com.h"
#include "neptune-protocol/npt_protocol_host_toplevel.h"
#include <assert.h>
#ifndef _WIN32
#include <dlfcn.h>
#endif
#include <stdarg.h>
#include <unistd.h>

static struct npt_d3d_library library;
struct npt_d3d_library *npt_renderer_get_library(void) { return &library; }
void npt_log(const char *format, ...)
{
    va_list args; va_start(args, format); vfprintf(stderr, format, args); va_end(args);
    fputc('\n', stderr);
}
void os_log_message(const char *message) { fputs(message, stderr); }

/* Same production dispatch override, including its creation tracking. */
#include "npt_overrides_toplevel.c"
#include "npt_context.c"
#include "npt_overrides_shared_handle.c"
#include "checkpoint_shaders.h"

#ifdef _WIN32
static FILE *checkpoint_tmpfile(void)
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
#define tmpfile checkpoint_tmpfile
#endif
static uint32_t hash_id(const void *id) { return (uint32_t)*(const uint64_t *)id; }
static bool equal_id(const void *a, const void *b)
{ return *(const uint64_t *)a == *(const uint64_t *)b; }
static void initialize(struct npt_context *ctx)
{
    memset(ctx, 0, sizeof(*ctx));
    assert(mtx_init(&ctx->object_mutex, mtx_plain) == thrd_success);
    list_inithead(&ctx->rings); list_inithead(&ctx->deferred_releases);
    list_inithead(&ctx->async_create.queue);
    list_inithead(&ctx->event_pending_arms); list_inithead(&ctx->event_pending_fences);
    for (unsigned i = 0; i < ARRAY_SIZE(ctx->gate_ring); i++) ctx->gate_ring[i].fd = -1;
    ctx->object_table = _mesa_hash_table_create(NULL, hash_id, equal_id);
    ctx->identity_table = _mesa_pointer_hash_table_create(NULL);
    assert(ctx->object_table && ctx->identity_table);
}
static void drop(struct npt_context *ctx, uint64_t id, npt_object_type type)
{
    struct hash_entry *entry = _mesa_hash_table_search(ctx->object_table, &id);
    assert(entry);
    struct npt_object *registered = entry->data;
    assert(registered->type == type);
    void *object = registered->host_ptr;
    assert(object); npt_context_unregister_object(ctx, id); npt_com_release(object);
}
static uint8_t pattern(unsigned i, unsigned usage)
{ return (uint8_t)(i * 73u + (i / 251u) * 17u + usage * 29u); }

static void verify(FILE *file, unsigned usage)
{
    rewind(file);
    struct npt_creation_record *records = NULL; uint32_t count = 0;
    assert(!npt_creation_read(file, 123, &records, &count));
    assert(count == (usage == 0 ? 7 : 4));
    unsigned seen = 0;
    for (unsigned i = 0; i < count; i++) {
        const struct npt_creation_record *r = &records[i];
        if (r->id == 11) {
            assert(r->kind == NPT_CREATION_DEVICE11_DEFAULT && !r->parent_id);
            seen |= 1;
        } else if (r->id == 12) {
            assert(r->kind == NPT_CREATION_CONTEXT11_IMMEDIATE && r->parent_id == 11);
            assert(!npt_creation_validate_context11(r));
            assert(r->payload_size == NPT_CREATION_CONTEXT11_STATE_SIZE);
            if (!usage) {
                assert(npt_pipeline11_get(r->payload + 16, 8) == 31);
                assert(npt_pipeline11_get(r->payload + 24, 8) == 32);
                assert(npt_pipeline11_get(r->payload + 32, 8) == 33);
                assert(npt_pipeline11_get(r->payload + 4, 4) == 4);
            }
            seen |= 2;
        } else if (r->id == 22) {
            assert(r->id == 22 && r->parent_id == 11 && r->kind == NPT_CREATION_BUFFER11);
            assert(!npt_creation_validate_buffer11(r));
            assert(r->payload_size == 65536 + 24);
            assert(r->payload[4] == usage);
            for (unsigned j = 0; j < 65536; j++) assert(r->payload[24+j] == pattern(j, usage));
            seen |= 4;
        } else if (r->id == 23) {
            assert(r->id == 23 && r->parent_id == 11 && r->kind == NPT_CREATION_TEXTURE2D11);
            assert(!npt_creation_validate_texture2d11(r));
            assert(r->payload_size == 63*37*4 + 44);
            for (unsigned j = 0; j < 63*37*4; j++) {
                uint8_t expected = usage == 0 ? ((j % 4) & 1 ? 255 : 0) : pattern(j, usage);
                assert(r->payload[44+j] == expected);
            }
            seen |= 8;
        } else if (r->id == 31 || r->id == 32) {
            const uint8_t *expected = r->id == 31 ? checkpoint_vs : checkpoint_ps;
            size_t size = r->id == 31 ? sizeof(checkpoint_vs) : sizeof(checkpoint_ps);
            assert(r->parent_id == 11 && r->payload_size == size);
            assert(!npt_creation_validate_shader11(r) && !memcmp(r->payload, expected, size));
            seen |= r->id == 31 ? 16 : 32;
        } else {
            assert(r->id == 33 && r->parent_id == 23 && r->kind == NPT_CREATION_RENDER_TARGET11);
            seen |= 64;
        }
    }
    assert(seen == (usage == 0 ? 127 : 15));
    npt_creation_free(records, count);
}
static void malformed(FILE *file)
{
    long size = ftell(file); assert(size > 0);
    uint8_t *bytes = malloc(size); assert(bytes);
    rewind(file); assert(fread(bytes, 1, size, file) == (size_t)size);
    /* Header, record metadata, descriptor, payload and trailing bytes. */
    size_t offsets[] = { 0, 8, 16, 24, 88, 152, (size_t)size - 1 };
    for (unsigned i = 0; i < ARRAY_SIZE(offsets); i++) {
        bytes[offsets[i]] ^= 0x80;
        FILE *bad = tmpfile(); assert(bad);
        assert(fwrite(bytes, 1, size, bad) == (size_t)size); rewind(bad);
        struct npt_creation_record *records = NULL; uint32_t count = 99;
        assert(npt_creation_read(bad, 123, &records, &count));
        assert(!records && !count);
        fclose(bad); bytes[offsets[i]] ^= 0x80;
    }
    size_t prefixes[] = { 0, 23, 24, 87, 151, (size_t)size - 1 };
    for (unsigned i = 0; i < ARRAY_SIZE(prefixes); i++) {
        FILE *bad = tmpfile(); assert(bad);
        assert(fwrite(bytes, 1, prefixes[i], bad) == prefixes[i]); rewind(bad);
        struct npt_creation_record *records = NULL; uint32_t count = 99;
        assert(npt_creation_read(bad, 123, &records, &count) && !records && !count);
        fclose(bad);
    }
    free(bytes);
}
static unsigned replay_step, replay_fail_at;
static int replay_fail(const struct npt_creation_record *r, void *parent,
                       void **object, void *cookie)
{
    int result = npt_context_replay_create(r, parent, object, cookie);
    if (!result && replay_step++ == replay_fail_at) return EIO;
    return result;
}
static void rollback_actual_com(struct npt_context *ctx, FILE *file)
{
    rewind(file);
    struct npt_creation_record *records = NULL; uint32_t count = 0;
    assert(!npt_creation_read(file, 123, &records, &count) && count >= 4);
    const struct npt_creation_replay_callbacks callbacks = {
        .create = replay_fail, .destroy = npt_context_replay_destroy };
    for (replay_fail_at = 0; replay_fail_at < count; replay_fail_at++) {
        replay_step = 0;
        assert(npt_creation_replay(records, count, &callbacks, ctx) == EIO);
        assert(replay_step == replay_fail_at + 1);
        assert(!ctx->object_table->entries && !ctx->identity_table->entries);
    }
    records[count-1].iid[0] ^= 0x80;
    FILE *bad = tmpfile(); assert(bad);
    assert(!npt_creation_write(bad, 123, records, count)); rewind(bad);
    assert(npt_context_import_creations(ctx, bad, 123) == ENOTSUP);
    assert(!ctx->object_table->entries && !ctx->identity_table->entries);
    fclose(bad);
    npt_creation_free(records, count);
    rewind(file);
    puts("PASS every creation failure rolls back actual COM and original ID tables");
}
static void *tracked(struct npt_context *ctx, uint64_t id)
{
    struct hash_entry *entry = _mesa_hash_table_search(ctx->object_table, &id);
    assert(entry);
    return ((struct npt_object *)entry->data)->host_ptr;
}
static void continued_draw(struct npt_context *ctx)
{
    void *immediate = tracked(ctx, 12), *texture = tracked(ctx, 23);
    PFN_ID3D11DeviceContext_Draw draw = NPT_COM_VTBL_FUNC(
        PFN_ID3D11DeviceContext_Draw, npt_com_vtable(immediate), NPT_VTBL_ID3D11DeviceContext_Draw);
    draw(immediate, 3, 0);
    uint8_t pixels[63*37*4];
    struct npt_object *e = _mesa_hash_table_search(ctx->object_table, &(uint64_t){23})->data;
    assert(!npt_texture2d11_capture(texture, pixels, &e->texture2d11_desc));
    for (unsigned i = 0; i < sizeof(pixels); i++)
        assert(pixels[i] == (i % 4 == 0 || i % 4 == 3 ? 255 : 0));
    puts("PASS next Draw uses restored shaders/target/viewport/topology without guest reinitialization");
}
static void missing_bound_id(struct npt_context *ctx)
{
    void *shader = tracked(ctx, 31);
    npt_context_unregister_object(ctx, 31);
    FILE *file = tmpfile(); assert(file);
    assert(npt_context_export_creations(ctx, file, 123) == ENOTSUP && !ftell(file));
    fclose(file);
    npt_context_record_shader11(ctx, 31, shader, tracked(ctx, 11), true,
        checkpoint_vs, sizeof(checkpoint_vs));
    puts("PASS bound shader with missing guest ID rejects capture without replacing its identity");
}
int main(int argc, char **argv)
{
    assert(argc == 3 && (!strcmp(argv[1], "export") || !strcmp(argv[1], "import")));
    setvbuf(stdout, NULL, _IONBF, 0);
    printf("D3D11 checkpoint mode=%s pid=%d\n", argv[1], getpid());
#ifdef _WIN32
    HMODULE module = LoadLibraryExW(L"d3d11.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    assert(module);
    library.pfn_D3D11CreateDevice = ((union { FARPROC raw; PFN_D3D11CreateDevice fn; }){
        .raw = GetProcAddress(module, "D3D11CreateDevice") }).fn;
#else
    void *loader = dlopen("libwindowsvulkan.so", RTLD_NOW | RTLD_GLOBAL);
    assert(loader);
    void *module = dlopen("libd3d11.so", RTLD_NOW | RTLD_LOCAL);
    if (!module) fprintf(stderr, "dlopen: %s\n", dlerror());
    assert(module);
    library.pfn_D3D11CreateDevice = (PFN_D3D11CreateDevice)dlsym(module, "D3D11CreateDevice");
#endif
    assert(library.pfn_D3D11CreateDevice);
    for (unsigned usage = 0; usage <= 3; usage++) {
        struct npt_context ctx; initialize(&ctx);
        char path[512]; snprintf(path, sizeof(path), "%s-%u.bin", argv[2], usage);
        FILE *file = fopen(path, !strcmp(argv[1], "export") ? "w+b" : "rb");
        assert(file);
        if (!strcmp(argv[1], "export")) {
            ID3D11Device *device = NULL; ID3D11DeviceContext *immediate = NULL;
            D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_0, chosen = 0;
            struct npt_dispatch_context dispatch = { .data = &ctx };
            struct npt_command_D3D11CreateDevice args = {
                .DriverType = D3D_DRIVER_TYPE_HARDWARE, .SDKVersion = 7,
                .pFeatureLevels = &level, .FeatureLevels = 1, .ppDevice = &device,
                .pFeatureLevel = &chosen, .ppImmediateContext = &immediate,
                ._guest_id_ppDevice = 11, ._guest_id_ppImmediateContext = 12,
            };
            HRESULT hr = npt_override_D3D11CreateDevice(&dispatch, &args);
            printf("CreateDevice hr=0x%08x chosen=0x%x\n", (unsigned)hr, chosen);
            assert(NPT_SUCCEEDED(hr) && device && immediate && chosen == level);
            uint8_t bytes[65536];
            for (unsigned i = 0; i < sizeof(bytes); i++) bytes[i] = pattern(i, usage);
            D3D11_BUFFER_DESC desc = { .ByteWidth = sizeof(bytes), .Usage = usage,
                .BindFlags = usage == 3 ? 0 : D3D11_BIND_VERTEX_BUFFER,
                .CPUAccessFlags = usage == 2 ? D3D11_CPU_ACCESS_WRITE :
                    usage == 3 ? D3D11_CPU_ACCESS_READ | D3D11_CPU_ACCESS_WRITE : 0 };
            D3D11_SUBRESOURCE_DATA initial = { .pSysMem = bytes };
            ID3D11Buffer *buffer = NULL;
            PFN_ID3D11Device_CreateBuffer create = NPT_COM_VTBL_FUNC(
                PFN_ID3D11Device_CreateBuffer, npt_com_vtable(device), NPT_VTBL_ID3D11Device_CreateBuffer);
            assert(NPT_SUCCEEDED(create(device, &desc, &initial, &buffer)) && buffer);
            npt_context_record_buffer11(&ctx, 22, buffer, device, &desc);
            uint8_t texture_bytes[37][272];
            for (unsigned y = 0; y < 37; y++)
                for (unsigned x = 0; x < 272; x++)
                    texture_bytes[y][x] = x < 63*4 ? pattern(y*63*4 + x, usage) : 0xcd;
            D3D11_TEXTURE2D_DESC texture_desc = { .Width = 63, .Height = 37,
                .MipLevels = 1, .ArraySize = 1, .Format = usage & 1 ?
                    DXGI_FORMAT_B8G8R8A8_UNORM : DXGI_FORMAT_R8G8B8A8_UNORM,
                .SampleDesc = { .Count = 1 }, .Usage = usage,
                .BindFlags = usage == 0 ? D3D11_BIND_RENDER_TARGET : usage == 3 ? 0 : D3D11_BIND_SHADER_RESOURCE,
                .CPUAccessFlags = desc.CPUAccessFlags };
            D3D11_SUBRESOURCE_DATA texture_data = { .pSysMem = texture_bytes, .SysMemPitch = 272 };
            PFN_ID3D11Device_CreateTexture2D create_texture = NPT_COM_VTBL_FUNC(
                PFN_ID3D11Device_CreateTexture2D, npt_com_vtable(device), NPT_VTBL_ID3D11Device_CreateTexture2D);
            ID3D11Texture2D *texture = NULL;
            assert(NPT_SUCCEEDED(create_texture(device, &texture_desc, &texture_data, &texture)) && texture);
            npt_context_record_texture2d11(&ctx, 23, texture, device, &texture_desc);
            if (!usage) {
                PFN_ID3D11Device_CreateRenderTargetView create_view = NPT_COM_VTBL_FUNC(
                    PFN_ID3D11Device_CreateRenderTargetView, npt_com_vtable(device),
                    NPT_VTBL_ID3D11Device_CreateRenderTargetView);
                PFN_ID3D11DeviceContext_ClearRenderTargetView clear = NPT_COM_VTBL_FUNC(
                    PFN_ID3D11DeviceContext_ClearRenderTargetView, npt_com_vtable(immediate),
                    NPT_VTBL_ID3D11DeviceContext_ClearRenderTargetView);
                ID3D11RenderTargetView *view = NULL;
                assert(NPT_SUCCEEDED(create_view(device, (ID3D11Resource *)texture, NULL, &view)) && view);
                npt_context_record_target11(&ctx, 33, view, texture);
                PFN_ID3D11Device_CreateVertexShader create_vs = NPT_COM_VTBL_FUNC(
                    PFN_ID3D11Device_CreateVertexShader, npt_com_vtable(device),
                    NPT_VTBL_ID3D11Device_CreateVertexShader);
                PFN_ID3D11Device_CreatePixelShader create_ps = NPT_COM_VTBL_FUNC(
                    PFN_ID3D11Device_CreatePixelShader, npt_com_vtable(device),
                    NPT_VTBL_ID3D11Device_CreatePixelShader);
                ID3D11VertexShader *vs = NULL; ID3D11PixelShader *ps = NULL;
                struct npt_command_ID3D11Device_CreateVertexShader vs_args = {
                    ._self = device, .pShaderBytecode = checkpoint_vs,
                    .BytecodeLength = sizeof(checkpoint_vs), .ppVertexShader = &vs,
                    ._guest_id_ppVertexShader = 31 };
                struct npt_command_ID3D11Device_CreatePixelShader ps_args = {
                    ._self = device, .pShaderBytecode = checkpoint_ps,
                    .BytecodeLength = sizeof(checkpoint_ps), .ppPixelShader = &ps,
                    ._guest_id_ppPixelShader = 32 };
                assert(NPT_SUCCEEDED(checkpoint_ID3D11Device_CreateVertexShader(&dispatch, &vs_args, create_vs)));
                assert(NPT_SUCCEEDED(checkpoint_ID3D11Device_CreatePixelShader(&dispatch, &ps_args, create_ps)));
                PFN_ID3D11DeviceContext_VSSetShader set_vs = NPT_COM_VTBL_FUNC(
                    PFN_ID3D11DeviceContext_VSSetShader, npt_com_vtable(immediate),
                    NPT_VTBL_ID3D11DeviceContext_VSSetShader);
                PFN_ID3D11DeviceContext_PSSetShader set_ps = NPT_COM_VTBL_FUNC(
                    PFN_ID3D11DeviceContext_PSSetShader, npt_com_vtable(immediate),
                    NPT_VTBL_ID3D11DeviceContext_PSSetShader);
                PFN_ID3D11DeviceContext_OMSetRenderTargets set_target = NPT_COM_VTBL_FUNC(
                    PFN_ID3D11DeviceContext_OMSetRenderTargets, npt_com_vtable(immediate),
                    NPT_VTBL_ID3D11DeviceContext_OMSetRenderTargets);
                PFN_ID3D11DeviceContext_RSSetViewports set_viewport = NPT_COM_VTBL_FUNC(
                    PFN_ID3D11DeviceContext_RSSetViewports, npt_com_vtable(immediate),
                    NPT_VTBL_ID3D11DeviceContext_RSSetViewports);
                PFN_ID3D11DeviceContext_IASetPrimitiveTopology set_topology = NPT_COM_VTBL_FUNC(
                    PFN_ID3D11DeviceContext_IASetPrimitiveTopology, npt_com_vtable(immediate),
                    NPT_VTBL_ID3D11DeviceContext_IASetPrimitiveTopology);
                D3D11_VIEWPORT viewport = { .Width = 63, .Height = 37, .MaxDepth = 1 };
                set_vs(immediate, vs, NULL, 0); set_ps(immediate, ps, NULL, 0);
                set_target(immediate, 1, &view, NULL);
                set_viewport(immediate, 1, &viewport);
                set_topology(immediate, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
                const float green[4] = { 0, 1, 0, 1 };
                clear(immediate, view, green);
                missing_bound_id(&ctx);
            }
            if (!usage) {
                void *view = tracked(&ctx, 33);
                continued_draw(&ctx);
                PFN_ID3D11DeviceContext_ClearRenderTargetView clear = NPT_COM_VTBL_FUNC(
                    PFN_ID3D11DeviceContext_ClearRenderTargetView, npt_com_vtable(immediate),
                    NPT_VTBL_ID3D11DeviceContext_ClearRenderTargetView);
                const float green[4] = {0,1,0,1};
                clear(immediate, view, green);
            }
            int result = npt_context_export_creations(&ctx, file, 123);
            printf("usage=%u export=%d\n", usage, result); assert(!result);
            malformed(file); verify(file, usage);
            /* A live ring or unsupported object must leave output empty. */
            struct list_head ring; list_addtail(&ring, &ctx.rings);
            FILE *busy = tmpfile(); assert(busy);
            assert(npt_context_export_creations(&ctx, busy, 123) == EBUSY && !ftell(busy));
            list_del(&ring); fclose(busy);
        } else {
            rollback_actual_com(&ctx, file);
            int result = npt_context_import_creations(&ctx, file, 123);
            printf("usage=%u import=%d\n", usage, result); assert(!result);
            FILE *check = tmpfile(); assert(check);
            assert(!npt_context_export_creations(&ctx, check, 123));
            verify(check, usage); fclose(check);
            /* Nonempty import fails without replacing existing objects. */
            rewind(file); assert(npt_context_import_creations(&ctx, file, 123) == EBUSY);
            if (!usage) continued_draw(&ctx);
        }
        fclose(file);
        if (!usage) {
            void *context = tracked(&ctx, 12);
            PFN_ID3D11DeviceContext_ClearState clear = NPT_COM_VTBL_FUNC(
                PFN_ID3D11DeviceContext_ClearState, npt_com_vtable(context),
                NPT_VTBL_ID3D11DeviceContext_ClearState);
            clear(context);
            drop(&ctx, 33, NPT_OBJECT_TYPE_ID3D11RENDERTARGETVIEW);
            drop(&ctx, 32, NPT_OBJECT_TYPE_ID3D11PIXELSHADER);
            drop(&ctx, 31, NPT_OBJECT_TYPE_ID3D11VERTEXSHADER);
        }
        drop(&ctx, 23, NPT_OBJECT_TYPE_ID3D11TEXTURE2D);
        drop(&ctx, 22, NPT_OBJECT_TYPE_ID3D11BUFFER);
        drop(&ctx, 12, NPT_OBJECT_TYPE_ID3D11DEVICECONTEXT);
        drop(&ctx, 11, NPT_OBJECT_TYPE_ID3D11DEVICE);
        assert(!ctx.object_table->entries && !ctx.identity_table->entries);
        _mesa_hash_table_destroy(ctx.object_table, NULL);
        _mesa_hash_table_destroy(ctx.identity_table, NULL);
        mtx_destroy(&ctx.object_mutex);
        printf("PASS usage=%u full buffer bytes and original IDs\n", usage);
    }
    puts("PASS restricted actual D3D11 buffer checkpoint");
    return 0;
}
