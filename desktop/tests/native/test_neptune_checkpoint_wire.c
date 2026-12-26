/* Use the real protocol decoder, production tracking hooks and real GPU.
 * No test-side object registration; import continues with a Draw command only.
 */
#define main neptune_original_validation
#include "test_neptune_renderer.c"
#undef main

static void clear_green(struct npt_context *ctx)
{
    begin(NPT_CMD_TYPE(255, NPT_IFACE_ID_ID3D11DeviceContext,
        NPT_METHOD_ID3D11DeviceContext_ClearRenderTargetView), 101);
    u64(104); u64(4);
    const float green[] = {0,1,0,1};
    write_bytes(green, sizeof(green)); submit(ctx);
}
static void check_pixels(struct npt_context *ctx, bool drawn)
{
    void *device = npt_context_lookup_object(ctx, NULL, 100, NPT_OBJECT_TYPE_ID3D11DEVICE);
    void *context = npt_context_lookup_object(ctx, NULL, 101, NPT_OBJECT_TYPE_ID3D11DEVICECONTEXT);
    void *source = npt_context_lookup_object(ctx, NULL, 102, NPT_OBJECT_TYPE_ID3D11TEXTURE2D);
    assert(device && context && source);
    D3D11_TEXTURE2D_DESC desc = { .Width = 32, .Height = 24, .MipLevels = 1,
        .ArraySize = 1, .Format = DXGI_FORMAT_R8G8B8A8_UNORM,
        .SampleDesc = { .Count = 1 }, .Usage = D3D11_USAGE_STAGING,
        .CPUAccessFlags = D3D11_CPU_ACCESS_READ };
    ID3D11Texture2D *staging = NULL;
    assert(SUCCEEDED(NPT_COM_VTBL_FUNC(PFN_ID3D11Device_CreateTexture2D,
        npt_com_vtable(device), NPT_VTBL_ID3D11Device_CreateTexture2D)(device, &desc, NULL, &staging)));
    NPT_COM_VTBL_FUNC(PFN_ID3D11DeviceContext_CopyResource, npt_com_vtable(context),
        NPT_VTBL_ID3D11DeviceContext_CopyResource)(context, (ID3D11Resource *)staging, source);
    D3D11_MAPPED_SUBRESOURCE mapped = {0};
    assert(SUCCEEDED(NPT_COM_VTBL_FUNC(PFN_ID3D11DeviceContext_Map, npt_com_vtable(context),
        NPT_VTBL_ID3D11DeviceContext_Map)(context, (ID3D11Resource *)staging, 0, D3D11_MAP_READ, 0, &mapped)));
    const unsigned expected[] = { drawn ? 64 : 0, drawn ? 128 : 255, drawn ? 191 : 0, 255 };
    for (unsigned y = 0; y < 24; y++)
        for (unsigned x = 0; x < 32; x++)
            for (unsigned c = 0; c < 4; c++)
                assert(abs((int)((BYTE *)mapped.pData)[y*mapped.RowPitch+x*4+c] - (int)expected[c]) <= 1);
    NPT_COM_VTBL_FUNC(PFN_ID3D11DeviceContext_Unmap, npt_com_vtable(context),
        NPT_VTBL_ID3D11DeviceContext_Unmap)(context, (ID3D11Resource *)staging, 0);
    npt_com_release(staging);
}
int main(int argc, char **argv)
{
    assert(argc == 3 && (!strcmp(argv[1], "export") || !strcmp(argv[1], "import")));
    setvbuf(stdout, NULL, _IONBF, 0);
    printf("Protocol checkpoint mode=%s pid=%lu\n", argv[1], GetCurrentProcessId());
    struct npt_renderer_callbacks callbacks = { .retire_fence = retire };
    assert(npt_renderer_init(0, &callbacks));
    struct npt_context *ctx = npt_context_create(1, retire, 10, "checkpoint");
    assert(ctx);
    FILE *file = fopen(argv[2], !strcmp(argv[1], "export") ? "w+b" : "rb");
    assert(file);
    if (!strcmp(argv[1], "export")) {
        create_device(ctx); texture(ctx, 102, false, 0);
        begin(NPT_CMD_TYPE(255, NPT_IFACE_ID_ID3D11Device,
            NPT_METHOD_ID3D11Device_CreateRenderTargetView), 100);
        u64(102); u64(0); u64(104); submit(ctx);
        draw(ctx); check_pixels(ctx, true);
        clear_green(ctx); check_pixels(ctx, false);
        assert(!atomic_load(&ctx->archive_unsafe));
        int error = npt_context_export_creations(ctx, file, 123);
        printf("production_export=%d\n", error); assert(!error);
        assert(!fflush(file));
    } else {
        int error = npt_context_import_creations(ctx, file, 123);
        printf("production_import=%d\n", error); assert(!error);
        check_pixels(ctx, false);
        /* No Create*, SetShader, SetTargets or viewport initialization here. */
        begin(NPT_CMD_TYPE(255, NPT_IFACE_ID_ID3D11DeviceContext,
            NPT_METHOD_ID3D11DeviceContext_Draw), 101);
        u32(3); u32(0); submit(ctx);
        check_pixels(ctx, true);
        puts("PASS actual guest protocol Draw continues restored bindings and GPU resources");
        /* Unsupported bindings still poison save eligibility before mutation. */
        begin(NPT_CMD_TYPE(255, NPT_IFACE_ID_ID3D11DeviceContext,
            NPT_METHOD_ID3D11DeviceContext_IASetInputLayout), 101);
        u64(0); submit(ctx);
        assert(atomic_load(&ctx->archive_unsafe));
        char rejected[4096];
        assert(snprintf(rejected, sizeof(rejected), "%s.rejected", argv[2]) < (int)sizeof(rejected));
        FILE *bad = fopen(rejected, "w+b"); assert(bad);
        assert(npt_context_export_creations(ctx, bad, 123) == ENOTSUP && !ftell(bad));
        fclose(bad); remove(rejected);
        puts("PASS unsupported protocol state rejects save with zero output");
    }
    fclose(file);
    begin(NPT_CMD_TYPE(255, NPT_IFACE_ID_ID3D11DeviceContext,
        NPT_METHOD_ID3D11DeviceContext_ClearState), 101); submit(ctx);
    const uint64_t ids[] = {104,121,120,102,101,100};
    for (unsigned i = 0; i < ARRAY_SIZE(ids); i++) npt_context_release_object(ctx, ids[i]);
    npt_context_destroy(ctx); npt_renderer_fini();
    assert(npt_win32_descriptor_count() == 0);
    puts("PASS production protocol checkpoint cleanup");
    return 0;
}
