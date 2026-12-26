#include "npt_context.h"
#include "npt_library.h"
#include "npt_renderer.h"
#include "npt_shared.h"
#include "npt_desktop.h"
#include "neptune-protocol/npt_protocol_defs.h"
#include "neptune-protocol/npt_protocol_transport.h"
#include <stdio.h>
#include <math.h>

static unsigned char command[65536];
static size_t used;
static atomic_uint_fast64_t retired;
static bool use_desktop_bridge;
struct npt_context *npt_renderer_lookup_context(uint32_t context);

static void write_bytes(const void *value, size_t size)
{
    assert(used + size <= sizeof(command));
    memcpy(command + used, value, size);
    used += size;
}
static void u32(uint32_t value) { write_bytes(&value, sizeof(value)); }
static void u64(uint64_t value) { write_bytes(&value, sizeof(value)); }
static void begin(uint32_t type, uint64_t object)
{
    used = sizeof(struct npt_command_header);
    memset(command, 0, sizeof(command));
    struct npt_command_header header = { .cmd_type = type, .object_id = object };
    memcpy(command, &header, sizeof(header));
}
static void submit(struct npt_context *ctx)
{
    ((struct npt_command_header *)command)->cmd_size = used;
    assert(use_desktop_bridge ? npt_desktop_submit(ctx->ctx_id, command, used) :
        npt_context_submit_cmd(ctx, command, used));
    assert(!ctx->cs_fatal_error);
}
static void retire(uint32_t context, uint32_t ring, uint64_t fence)
{
    assert(context == 1 && ring == NPT_EVENT_RING_BASE);
    atomic_store(&retired, fence);
}
static void check_desktop_bridge(void)
{
    NptDesktopResource memory = {0}, retained = {0};
    npt_desktop_resource_release(&memory);
    npt_desktop_resource_release(&memory);
    assert(!npt_desktop_context_create(10, 7, "producer", 8));
    assert(npt_desktop_abi() == NPT_DESKTOP_ABI);
    assert(!npt_desktop_init(NULL));
    assert(npt_desktop_init(retire));
    assert(!npt_desktop_init(retire));
    unsigned char capset[256] = {0};
    uint32_t length = npt_desktop_capset(NULL, 0);
    assert(length > 0 && length <= sizeof(capset));
    assert(npt_desktop_capset(capset, sizeof(capset)) == length);
    assert(!npt_desktop_context_create(10, 0, "producer", 8));
    assert(!npt_desktop_context_create(10, 7, NULL, 1));
    assert(npt_desktop_context_create(10, 7, "producer", 8));
    assert(!npt_desktop_context_create(10, 7, "duplicate", 9));
    assert(npt_desktop_context_create(11, 7, "consumer", 8));
    use_desktop_bridge = true;
    assert(!npt_desktop_submit(10, NULL, 0));
    assert(!npt_desktop_submit(99, capset, length));
    assert(npt_desktop_blob_create(10, 200, 0, 65536, 0, &memory));
    assert(memory.kind == 1 && memory.mapping && memory.size == 65536);
    assert(npt_desktop_resource_attach(11, 200, &memory));
    assert(!npt_desktop_resource_attach(11, 200, &memory));
    assert(npt_desktop_resource_ref(&memory, &retained));
    struct npt_context *consumer = npt_renderer_lookup_context(11);
    struct npt_resource *imported = npt_context_get_resource(consumer, 200);
    assert(imported && imported->u.data);
    ((BYTE *)memory.mapping)[65000] = 174;
    assert(((BYTE *)imported->u.data)[65000] == 174);
    npt_desktop_context_destroy(10);
    assert(((BYTE *)memory.mapping)[65000] == 174);
    ((BYTE *)imported->u.data)[17] = 221;
    assert(((BYTE *)memory.mapping)[17] == 221);
    npt_desktop_resource_release(&memory);
    assert(((BYTE *)imported->u.data)[17] == 221);
    npt_desktop_resource_detach(11, 200);
    npt_desktop_context_destroy(11);
    npt_desktop_cleanup();
    npt_desktop_cleanup();
    assert(((BYTE *)retained.mapping)[17] == 221);
    npt_desktop_resource_release(&retained);
    assert(npt_win32_descriptor_count() == 0);
    assert(npt_desktop_init(retire));
    npt_desktop_cleanup();
    use_desktop_bridge = false;
    puts("PASS: desktop ABI rejects invalid lifecycle calls and duplicate context/resource IDs.");
    puts("PASS: desktop blob mapping and imports survive creator destruction and independent release.");
    puts("PASS: desktop bridge can reinitialize without leaked descriptors.");
}
static void create_device(struct npt_context *ctx)
{
    begin(NPT_CMD_TYPE_TOPLEVEL(2, 0), 0);
    u64(0); u32(D3D_DRIVER_TYPE_HARDWARE); u64(0); u32(0);
    u64(0); u32(0); u32(7); u64(100); u64(101);
    submit(ctx);
    assert(npt_context_lookup_object(ctx, NULL, 101, NPT_OBJECT_TYPE_ID3D11DEVICECONTEXT));
}
static void texture(struct npt_context *ctx, uint64_t id, bool staging, uint32_t shared_flags)
{
    begin(NPT_CMD_TYPE(255, NPT_IFACE_ID_ID3D11Device, NPT_METHOD_ID3D11Device_CreateTexture2D), 100);
    u64(1);
    uint32_t desc[] = { 32, 24, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, 1, 0,
        staging ? D3D11_USAGE_STAGING : D3D11_USAGE_DEFAULT,
        staging ? 0 : D3D11_BIND_RENDER_TARGET,
        staging ? D3D11_CPU_ACCESS_READ : 0, staging ? 0 : shared_flags };
    write_bytes(desc, sizeof(desc));
    u64(0); u64(id);
    submit(ctx);
    assert(npt_context_lookup_object(ctx, NULL, id, NPT_OBJECT_TYPE_ID3D11TEXTURE2D));
}

typedef HRESULT (WINAPI *compile_fn)(const void *, SIZE_T, const char *,
    const void *, void *, const char *, const char *, UINT, UINT, void **, void **);
typedef void *(NPT_STDMETHODCALLTYPE *blob_pointer_fn)(void *);

static void shader(struct npt_context *ctx, compile_fn compile, const char *hlsl,
    const char *profile, uint32_t method, uint64_t id)
{
    void *blob = NULL, *errors = NULL;
    HRESULT result = compile(hlsl, strlen(hlsl), "neptune-test", NULL, NULL,
        "main", profile, 0, 0, &blob, &errors);
    if (errors) {
        if (FAILED(result)) fprintf(stderr, "%s\n",
            (char *)NPT_COM_VTBL_FUNC(blob_pointer_fn, npt_com_vtable(errors), 3)(errors));
        npt_com_release(errors);
    }
    assert(SUCCEEDED(result) && blob);
    SIZE_T length = NPT_COM_VTBL_FUNC(PFN_ID3D10Blob_GetBufferSize, npt_com_vtable(blob), 4)(blob);
    void *bytes = NPT_COM_VTBL_FUNC(blob_pointer_fn, npt_com_vtable(blob), 3)(blob);
    begin(NPT_CMD_TYPE(255, NPT_IFACE_ID_ID3D11Device, method), 100);
    u64(length); write_bytes(bytes, length);
    while (used % 4) command[used++] = 0;
    u64(length); u64(0); u64(id);
    submit(ctx);
    npt_com_release(blob);
}

static void draw(struct npt_context *ctx)
{
    HMODULE compiler = LoadLibraryExW(L"d3dcompiler_47.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    assert(compiler);
    compile_fn compile = ((union { FARPROC raw; compile_fn fn; }){
        .raw = GetProcAddress(compiler, "D3DCompile") }).fn;
    assert(compile);
    shader(ctx, compile,
        "float4 main(uint id:SV_VertexID):SV_Position {"
        "return float4(id==2?3:-1,id==1?3:-1,0,1);}",
        "vs_5_0", NPT_METHOD_ID3D11Device_CreateVertexShader, 120);
    shader(ctx, compile, "float4 main():SV_Target {return float4(0.25,0.5,0.75,1);}",
        "ps_5_0", NPT_METHOD_ID3D11Device_CreatePixelShader, 121);
    FreeLibrary(compiler);
    begin(NPT_CMD_TYPE(255, NPT_IFACE_ID_ID3D11DeviceContext, NPT_METHOD_ID3D11DeviceContext_VSSetShader), 101);
    u64(120); u64(0); u32(0); submit(ctx);
    begin(NPT_CMD_TYPE(255, NPT_IFACE_ID_ID3D11DeviceContext, NPT_METHOD_ID3D11DeviceContext_PSSetShader), 101);
    u64(121); u64(0); u32(0); submit(ctx);
    begin(NPT_CMD_TYPE(255, NPT_IFACE_ID_ID3D11DeviceContext, NPT_METHOD_ID3D11DeviceContext_OMSetRenderTargets), 101);
    u32(1); u64(1); u64(104); u64(0); submit(ctx);
    begin(NPT_CMD_TYPE(255, NPT_IFACE_ID_ID3D11DeviceContext, NPT_METHOD_ID3D11DeviceContext_RSSetViewports), 101);
    u32(1); u64(1);
    float viewport[] = { 0, 0, 32, 24, 0, 1 };
    write_bytes(viewport, sizeof(viewport)); submit(ctx);
    begin(NPT_CMD_TYPE(255, NPT_IFACE_ID_ID3D11DeviceContext,
        NPT_METHOD_ID3D11DeviceContext_IASetPrimitiveTopology), 101);
    u32(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST); submit(ctx);
    begin(NPT_CMD_TYPE(255, NPT_IFACE_ID_ID3D11DeviceContext, NPT_METHOD_ID3D11DeviceContext_Draw), 101);
    u32(3); u32(0); submit(ctx);
}

int main(void)
{
    int probe = npt_win32_event_create();
    int probe_copy = probe >= 0 ? npt_win32_event_dup(probe) : -1;
    assert(probe >= 0 && probe_copy >= 0);
    npt_win32_event_close(probe_copy); npt_win32_event_close(probe);
    assert(!npt_win32_event_handle(probe) && npt_win32_event_dup(probe) < 0);
    struct npt_renderer_callbacks callbacks = { .retire_fence = retire };
    assert(npt_renderer_init(0, &callbacks));
    struct npt_context *ctx = npt_context_create(1, retire, 4, "test");
    assert(ctx);
    create_device(ctx);
    void *context = npt_context_lookup_object(ctx, NULL, 101, NPT_OBJECT_TYPE_ID3D11DEVICECONTEXT);
    assert(context);
    void *multithread = NULL;
    assert(SUCCEEDED(npt_com_query_interface(context, &NPT_IID_ID3D11Multithread, &multithread)));
    assert(NPT_COM_VTBL_FUNC(PFN_ID3D11Multithread_GetMultithreadProtected,
        npt_com_vtable(multithread), NPT_VTBL_ID3D11Multithread_GetMultithreadProtected)(multithread));
    npt_com_release(multithread);
    puts("PASS: original Neptune decoder creates a native hardware D3D11 device.");
    texture(ctx, 102, false, D3D11_RESOURCE_MISC_SHARED);
    texture(ctx, 103, true, 0);
    begin(NPT_CMD_TYPE(255, NPT_IFACE_ID_ID3D11Device, NPT_METHOD_ID3D11Device_CreateRenderTargetView), 100);
    u64(102); u64(0); u64(104);
    submit(ctx);
    assert(npt_context_lookup_object(ctx, NULL, 104, NPT_OBJECT_TYPE_ID3D11RENDERTARGETVIEW));
    begin(NPT_CMD_TYPE(255, NPT_IFACE_ID_ID3D11DeviceContext, NPT_METHOD_ID3D11DeviceContext_ClearRenderTargetView), 101);
    u64(104); u64(4);
    float clear[] = { 1, 0, 0, 1 };
    float color[] = { 0.25f, 0.5f, 0.75f, 1.0f };
    write_bytes(clear, sizeof(clear));
    submit(ctx);
    draw(ctx);
    begin(NPT_CMD_TYPE(255, NPT_IFACE_ID_ID3D11DeviceContext, NPT_METHOD_ID3D11DeviceContext_CopyResource), 101);
    u64(103); u64(102);
    submit(ctx);
    void *staging = npt_context_lookup_object(ctx, NULL, 103, NPT_OBJECT_TYPE_ID3D11RESOURCE);
    PFN_ID3D11DeviceContext_Map map = NPT_COM_VTBL_FUNC(PFN_ID3D11DeviceContext_Map,
        npt_com_vtable(context), NPT_VTBL_ID3D11DeviceContext_Map);
    D3D11_MAPPED_SUBRESOURCE mapped = {0};
    assert(SUCCEEDED(map(context, staging, 0, D3D11_MAP_READ, 0, &mapped)));
    for (unsigned y = 0; y < 24; y++)
        for (unsigned x = 0; x < 32; x++)
            for (unsigned channel = 0; channel < 4; channel++)
                assert(abs((int)((BYTE *)mapped.pData)[y * mapped.RowPitch + x * 4 + channel] -
                    (int)lroundf(color[channel] * 255)) <= 1);
    NPT_COM_VTBL_FUNC(PFN_ID3D11DeviceContext_Unmap, npt_com_vtable(context),
        NPT_VTBL_ID3D11DeviceContext_Unmap)(context, staging, 0);
    puts("PASS: wire shaders and Draw overwrite the clear color; all 768 GPU pixels match.");

    struct virgl_context_blob blob = {0};
    assert(npt_context_create_resource(ctx, 200, 0, 65536, 0, &blob));
    void *mapping = npt_win32_mmap(NULL, 65536, PROT_READ | PROT_WRITE, MAP_SHARED, blob.u.fd, 0);
    assert(mapping != MAP_FAILED);
    struct npt_resource *resource = npt_context_get_resource(ctx, 200);
    assert(resource && resource->u.data);
    ((BYTE *)mapping)[65000] = 219;
    assert(((BYTE *)resource->u.data)[65000] == 219);
    munmap(mapping, 65536);
    npt_win32_fd_close(blob.u.fd);
    puts("PASS: native SHM mappings share the same bytes without a transfer copy.");

    assert(SUCCEEDED(npt_shared_export_blob(ctx, 102, 300, 200, 0)));
    unsigned before_duplicate = npt_win32_descriptor_count();
    assert(FAILED(npt_shared_export_blob(ctx, 102, 300, 200, 0)));
    assert(npt_win32_descriptor_count() == before_duplicate);
    struct virgl_context_blob shared = {0};
    assert(npt_context_create_resource(ctx, 201, 300, 0, 0, &shared));
    assert(shared.type == VIRGL_RESOURCE_FD_OPAQUE);
    struct npt_context *consumer = npt_context_create(2, retire, 8, "consumer");
    assert(consumer);
    create_device(consumer);
    assert(npt_context_import_resource(consumer, 201, shared.type,
        npt_win32_fd_dup(shared.u.fd), (uint64_t)32 * 24 * 4));
    struct npt_cmd_shared_open_res open = { .mint_object_id = 105, .res_id = 201 };
    npt_context_release_object(ctx, 104);
    npt_context_release_object(ctx, 102);
    npt_context_destroy_resource(ctx, 201);
    assert(SUCCEEDED(npt_shared_open_res(consumer, 100, &open)));
    assert(npt_context_lookup_object(consumer, NULL, 105, NPT_OBJECT_TYPE_ID3D11TEXTURE2D));
    texture(consumer, 103, true, 0);
    begin(NPT_CMD_TYPE(255, NPT_IFACE_ID_ID3D11DeviceContext,
        NPT_METHOD_ID3D11DeviceContext_CopyResource), 101);
    u64(103); u64(105);
    submit(consumer);
    void *consumer_context = npt_context_lookup_object(consumer, NULL, 101, NPT_OBJECT_TYPE_ID3D11DEVICECONTEXT);
    void *consumer_staging = npt_context_lookup_object(consumer, NULL, 103, NPT_OBJECT_TYPE_ID3D11RESOURCE);
    assert(SUCCEEDED(map(consumer_context, consumer_staging, 0, D3D11_MAP_READ, 0, &mapped)));
    for (unsigned y = 0; y < 24; y++)
        for (unsigned x = 0; x < 32; x++)
            for (unsigned channel = 0; channel < 4; channel++)
                assert(abs((int)((BYTE *)mapped.pData)[y * mapped.RowPitch + x * 4 + channel] -
                    (int)lroundf(color[channel] * 255)) <= 1);
    NPT_COM_VTBL_FUNC(PFN_ID3D11DeviceContext_Unmap, npt_com_vtable(consumer_context),
        NPT_VTBL_ID3D11DeviceContext_Unmap)(consumer_context, consumer_staging, 0);
    npt_context_destroy(consumer);
    npt_win32_fd_close(shared.u.fd);
    puts("PASS: another Neptune context/device reads the same GPU pixels after source texture release.");
    texture(ctx, 106, false, D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX);
    assert(SUCCEEDED(npt_shared_export_blob(ctx, 106, 301, 200, 0)));
    assert(npt_context_create_resource(ctx, 202, 301, 0, 0, &shared));
    open.res_id = 202; open.mint_object_id = 107;
    assert(SUCCEEDED(npt_shared_open_res(ctx, 100, &open)));
    bool native_nt = false;
    assert(npt_win32_shared_handle(shared.u.fd, &native_nt) && native_nt);
    int retained = npt_win32_fd_dup(shared.u.fd);
    npt_win32_fd_close(shared.u.fd);
    assert(npt_win32_shared_handle(retained, &native_nt) && native_nt);
    npt_win32_fd_close(retained);
    puts("PASS: native NT shared-texture handles are duplicated, imported and closed independently.");

    npt_event_register(ctx, 1234);
    assert(npt_event_arm(ctx, 1234, NPT_EVENT_RING_BASE));
    HANDLE event = npt_event_replace_by_token(&ctx->dispatch, 1234);
    assert(event);
    assert(npt_context_submit_fence(ctx, NPT_EVENT_RING_BASE, 99));
    npt_event_unpin_dispatched(ctx);
    npt_event_release(ctx, 1234);
    assert(atomic_load(&retired) == 0);
    assert(SetEvent(event));
    for (unsigned i = 0; i < 1000 && atomic_load(&retired) != 99; i++) Sleep(1);
    assert(atomic_load(&retired) == 99);
    puts("PASS: Windows event completion retires a queued Neptune fence after guest event release.");
    void *device = npt_context_lookup_object(ctx, NULL, 100, NPT_OBJECT_TYPE_ID3D11DEVICE);
    void *device5 = NULL, *context4 = NULL;
    assert(SUCCEEDED(npt_com_query_interface(device, &NPT_IID_ID3D11Device5, &device5)));
    assert(SUCCEEDED(npt_com_query_interface(context, &NPT_IID_ID3D11DeviceContext4, &context4)));
    npt_context_register_object(ctx, 108, device5, NPT_OBJECT_TYPE_ID3D11DEVICE5);
    npt_context_register_object(ctx, 109, context4, NPT_OBJECT_TYPE_ID3D11DEVICECONTEXT4);
    begin(NPT_CMD_TYPE(255, NPT_IFACE_ID_ID3D11Device5, NPT_METHOD_ID3D11Device5_CreateFence), 108);
    u64(0); u32(0); u64(1); write_bytes(&NPT_IID_ID3D11Fence, sizeof(GUID)); u64(110);
    submit(ctx);
    assert(npt_context_lookup_object(ctx, NULL, 110, NPT_OBJECT_TYPE_ID3D11FENCE));
    npt_event_register(ctx, 1235);
    assert(npt_event_arm(ctx, 1235, NPT_EVENT_RING_BASE));
    assert(npt_context_submit_fence(ctx, NPT_EVENT_RING_BASE, 100));
    begin(NPT_CMD_TYPE(255, NPT_IFACE_ID_ID3D11Fence, NPT_METHOD_ID3D11Fence_SetEventOnCompletion), 110);
    u64(1); u64(1235); submit(ctx);
    npt_event_release(ctx, 1235);
    assert(atomic_load(&retired) == 99);
    begin(NPT_CMD_TYPE(255, NPT_IFACE_ID_ID3D11DeviceContext4, NPT_METHOD_ID3D11DeviceContext4_Signal), 109);
    u64(110); u64(1); submit(ctx);
    begin(NPT_CMD_TYPE(255, NPT_IFACE_ID_ID3D11DeviceContext, NPT_METHOD_ID3D11DeviceContext_Flush), 101);
    submit(ctx);
    for (unsigned i = 0; i < 3000 && atomic_load(&retired) != 100; i++) Sleep(1);
    assert(atomic_load(&retired) == 100);
    puts("PASS: wire D3D11 GPU fence Signal/SetEventOnCompletion retires the Neptune timeline.");
    npt_context_destroy(ctx);
    npt_renderer_fini();
    assert(npt_win32_descriptor_count() == 0);
    puts("PASS: teardown closes all registered Windows event and texture handles.");
    check_desktop_bridge();
    puts("11 native Neptune renderer checks, 0 failures.");
    return 0;
}
