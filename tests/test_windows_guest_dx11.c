#define COBJMACROS
#define INITGUID
#include <windows.h>
#include <d3d11.h>
#include <d3d11_1.h>
#include <d3dcompiler.h>
#include <dxgi1_2.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int check(int passed, const char *name, HRESULT result) {
    printf("%s: %s (HRESULT=0x%08lx)\n", passed ? "PASS" : "FAIL", name,
        (unsigned long)result);
    fflush(stdout);
    return !passed;
}

struct vertex {
    float x, y, r, g;
};

static int test_draw(ID3D11Device *device, ID3D11DeviceContext *context,
    ID3D11Texture2D *texture, ID3D11Texture2D *staging, ID3D11RenderTargetView *view) {
    static const char shader[] =
        "struct V { float4 p : SV_POSITION; float2 c : COLOR; };"
        "V vs(float2 p : POSITION, float2 c : COLOR) {"
        "  V o; o.p = float4(p, 0, 1); o.c = c; return o; }"
        "float4 ps(V i) : SV_TARGET { return float4(i.c, 0, 0.5); }";
    static const struct vertex vertices[] = {
        {-1, -1, 1, 0}, {-1, 3, 1, 0}, {3, -1, 1, 0},
        {-1, -1, 0, 1}, {-1, 3, 0, 1}, {3, -1, 0, 1}
    };
    const D3D11_INPUT_ELEMENT_DESC elements[] = {
        {"POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0},
        {"COLOR", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 8, D3D11_INPUT_PER_VERTEX_DATA, 0}
    };
    ID3DBlob *vs = NULL, *ps = NULL;
    ID3D11VertexShader *vertex_shader = NULL;
    ID3D11PixelShader *pixel_shader = NULL;
    ID3D11InputLayout *layout = NULL;
    ID3D11BlendState *blend = NULL;
    ID3D11Buffer *buffer = NULL;
    HRESULT hr = D3DCompile(shader, sizeof(shader) - 1, NULL, NULL, NULL, "vs", "vs_5_0", 0, 0, &vs, NULL);
    if (SUCCEEDED(hr)) hr = D3DCompile(shader, sizeof(shader) - 1, NULL, NULL, NULL, "ps", "ps_5_0", 0, 0, &ps, NULL);
    if (SUCCEEDED(hr)) hr = ID3D11Device_CreateVertexShader(device,
        ID3D10Blob_GetBufferPointer(vs), ID3D10Blob_GetBufferSize(vs), NULL, &vertex_shader);
    if (SUCCEEDED(hr)) hr = ID3D11Device_CreatePixelShader(device,
        ID3D10Blob_GetBufferPointer(ps), ID3D10Blob_GetBufferSize(ps), NULL, &pixel_shader);
    if (SUCCEEDED(hr)) hr = ID3D11Device_CreateInputLayout(device, elements, ARRAYSIZE(elements),
        ID3D10Blob_GetBufferPointer(vs), ID3D10Blob_GetBufferSize(vs), &layout);
    const D3D11_BLEND_DESC blend_desc = {.RenderTarget = {{
        TRUE, D3D11_BLEND_SRC_ALPHA, D3D11_BLEND_INV_SRC_ALPHA, D3D11_BLEND_OP_ADD,
        D3D11_BLEND_ONE, D3D11_BLEND_ZERO, D3D11_BLEND_OP_ADD, D3D11_COLOR_WRITE_ENABLE_ALL
    }}};
    if (SUCCEEDED(hr)) hr = ID3D11Device_CreateBlendState(device, &blend_desc, &blend);
    int failed = check(SUCCEEDED(hr), "create DX11 shaders, input layout and alpha blend", hr);
    if (failed) goto cleanup;

    ID3D11DeviceContext_IASetInputLayout(context, layout);
    ID3D11DeviceContext_IASetPrimitiveTopology(context, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ID3D11DeviceContext_VSSetShader(context, vertex_shader, NULL, 0);
    ID3D11DeviceContext_PSSetShader(context, pixel_shader, NULL, 0);
    ID3D11DeviceContext_OMSetBlendState(context, blend, NULL, ~0u);

    for (int dynamic = 0; dynamic <= 1; dynamic++) {
        const char *name = dynamic ? "dynamic DISCARD + NO_OVERWRITE draw" : "immutable alpha blend draw";
        const D3D11_BUFFER_DESC desc = {
            .ByteWidth = sizeof(vertices), .Usage = dynamic ? D3D11_USAGE_DYNAMIC : D3D11_USAGE_IMMUTABLE,
            .BindFlags = D3D11_BIND_VERTEX_BUFFER, .CPUAccessFlags = dynamic ? D3D11_CPU_ACCESS_WRITE : 0
        };
        const D3D11_SUBRESOURCE_DATA data = {.pSysMem = vertices};
        hr = ID3D11Device_CreateBuffer(device, &desc, dynamic ? NULL : &data, &buffer);
        if (FAILED(hr)) {
            failed += check(0, name, hr);
            continue;
        }
        const UINT stride = sizeof(vertices[0]), offset = 0;
        ID3D11DeviceContext_IASetVertexBuffers(context, 0, 1, &buffer, &stride, &offset);
        for (UINT frame = 0; frame < (dynamic ? 16u : 2u); frame++) {
            D3D11_MAPPED_SUBRESOURCE mapped = {0};
            const FLOAT background[] = {0, 0, 1, 1};
            ID3D11DeviceContext_OMSetRenderTargets(context, 1, &view, NULL);
            ID3D11DeviceContext_ClearRenderTargetView(context, view, background);
            for (UINT half = 0; half < 2; half++) {
                UINT group = (frame + half) % 2;
                UINT first = (dynamic ? half : group) * 3;
                if (dynamic) {
                    hr = ID3D11DeviceContext_Map(context, (ID3D11Resource *)buffer, 0,
                        half ? D3D11_MAP_WRITE_NO_OVERWRITE : D3D11_MAP_WRITE_DISCARD, 0, &mapped);
                    if (FAILED(hr)) break;
                    memcpy((struct vertex *)mapped.pData + first, vertices + group * 3, 3 * stride);
                    ID3D11DeviceContext_Unmap(context, (ID3D11Resource *)buffer, 0);
                }
                const D3D11_VIEWPORT viewport = {(float)(half * 16), 0, 16, 32, 0, 1};
                ID3D11DeviceContext_RSSetViewports(context, 1, &viewport);
                ID3D11DeviceContext_Draw(context, 3, first);
            }
            ID3D11DeviceContext_OMSetRenderTargets(context, 0, NULL, NULL);
            if (FAILED(hr)) {
                printf("frame %u: vertex buffer Map failed\n", frame);
                break;
            }
            ID3D11DeviceContext_CopyResource(context, (ID3D11Resource *)staging, (ID3D11Resource *)texture);
            hr = ID3D11DeviceContext_Map(context, (ID3D11Resource *)staging, 0, D3D11_MAP_READ, 0, &mapped);
            if (FAILED(hr)) break;
            for (UINT y = 0; SUCCEEDED(hr) && y < 32; y++) {
                const BYTE *row = (const BYTE *)mapped.pData + y * mapped.RowPitch;
                for (UINT x = 0; x < 32; x++) {
                    const BYTE *pixel = row + x * 4;
                    int green = (frame + x / 16) % 2;
                    if (abs(pixel[0] - (green ? 0 : 128)) > 1 ||
                        abs(pixel[1] - (green ? 128 : 0)) > 1 ||
                        abs(pixel[2] - 128) > 1 || abs(pixel[3] - 128) > 1) {
                        printf("frame %u pixel (%u,%u): RGBA=%u,%u,%u,%u expected %s + blue\n",
                            frame, x, y, pixel[0], pixel[1], pixel[2], pixel[3], green ? "green" : "red");
                        hr = E_FAIL;
                        break;
                    }
                }
            }
            ID3D11DeviceContext_Unmap(context, (ID3D11Resource *)staging, 0);
            if (FAILED(hr)) break;
        }
        failed += check(SUCCEEDED(hr), name, hr);
        ID3D11Buffer_Release(buffer);
        buffer = NULL;
    }

cleanup:
    if (blend) ID3D11BlendState_Release(blend);
    if (layout) ID3D11InputLayout_Release(layout);
    if (pixel_shader) ID3D11PixelShader_Release(pixel_shader);
    if (vertex_shader) ID3D11VertexShader_Release(vertex_shader);
    if (ps) ID3D10Blob_Release(ps);
    if (vs) ID3D10Blob_Release(vs);
    return failed;
}

/* Exercise glyph coverage, per-channel blending and padded uploads; a solid
 * clear or triangle cannot detect a mask turning into an opaque rectangle. */
static int test_masks(ID3D11Device *device, ID3D11DeviceContext *context,
    ID3D11Texture2D *target, ID3D11Texture2D *staging, ID3D11RenderTargetView *view) {
    static const char vs_code[] =
        "float4 main(uint id : SV_VertexID) : SV_POSITION {"
        "return float4(id == 2 ? 3 : -1, id == 1 ? 3 : -1, 0, 1); }";
    const DXGI_FORMAT formats[] = {
        DXGI_FORMAT_R8_UNORM, DXGI_FORMAT_A8_UNORM, DXGI_FORMAT_B8G8R8A8_UNORM
    };
    const char *names[] = {"R8", "A8", "BGRA"};
    const FLOAT background[] = {0.125f, 0.25f, 0.5f, 1};
    const D3D11_VIEWPORT viewport = {0, 0, 32, 32, 0, 1};
    const D3D11_RECT rect = {3, 5, 20, 18};
    ID3DBlob *code = NULL;
    ID3D11VertexShader *vs = NULL;
    ID3D11RasterizerState *raster = NULL;
    ID3D11SamplerState *sampler = NULL;
    const D3D11_RASTERIZER_DESC raster_desc = {
        .FillMode = D3D11_FILL_SOLID, .CullMode = D3D11_CULL_NONE,
        .DepthClipEnable = TRUE, .ScissorEnable = TRUE
    };
    const D3D11_SAMPLER_DESC sampler_desc = {
        .Filter = D3D11_FILTER_MIN_MAG_MIP_POINT,
        .AddressU = D3D11_TEXTURE_ADDRESS_CLAMP,
        .AddressV = D3D11_TEXTURE_ADDRESS_CLAMP,
        .AddressW = D3D11_TEXTURE_ADDRESS_CLAMP,
        .ComparisonFunc = D3D11_COMPARISON_NEVER, .MaxLOD = D3D11_FLOAT32_MAX
    };
    HRESULT hr = D3DCompile(vs_code, sizeof(vs_code) - 1, NULL, NULL, NULL,
        "main", "vs_5_0", 0, 0, &code, NULL);
    if (SUCCEEDED(hr)) hr = ID3D11Device_CreateVertexShader(device,
        ID3D10Blob_GetBufferPointer(code), ID3D10Blob_GetBufferSize(code), NULL, &vs);
    if (SUCCEEDED(hr)) hr = ID3D11Device_CreateRasterizerState(device, &raster_desc, &raster);
    if (SUCCEEDED(hr)) hr = ID3D11Device_CreateSamplerState(device, &sampler_desc, &sampler);
    int failed = check(SUCCEEDED(hr), "create mask pipeline", hr);
    if (failed) goto cleanup;

    for (UINT format = 0; format < ARRAYSIZE(formats); format++) {
        const UINT bpp = format == 2 ? 4 : 1, pitch = 17 * bpp + 12;
        BYTE pixels[13 * (17 * 4 + 12)];
        memset(pixels, 0xa5, sizeof(pixels));
        for (UINT y = 0; y < 13; y++) {
            for (UINT x = 0; x < 17; x++) {
                const BYTE mask = (x < 2 || x > 14 || y < 2 || y > 10) ?
                    0 : (BYTE)(((x + 3 * y) % 5) * 255 / 4);
                BYTE *p = pixels + y * pitch + x * bpp;
                if (bpp == 1) p[0] = mask;
                else {
                    p[0] = mask / 3;
                    p[1] = mask / 2;
                    p[2] = mask;
                    p[3] = mask;
                }
            }
        }
        ID3D11Texture2D *mask_texture = NULL;
        ID3D11ShaderResourceView *srv = NULL;
        const D3D11_TEXTURE2D_DESC desc = {
            .Width = 17, .Height = 13, .MipLevels = 1, .ArraySize = 1,
            .Format = formats[format], .SampleDesc = {1, 0},
            .Usage = D3D11_USAGE_IMMUTABLE, .BindFlags = D3D11_BIND_SHADER_RESOURCE
        };
        const D3D11_SUBRESOURCE_DATA data = {.pSysMem = pixels, .SysMemPitch = pitch};
        hr = ID3D11Device_CreateTexture2D(device, &desc, &data, &mask_texture);
        if (SUCCEEDED(hr)) hr = ID3D11Device_CreateShaderResourceView(device,
            (ID3D11Resource *)mask_texture, NULL, &srv);
        failed += check(SUCCEEDED(hr), names[format], hr);
        for (UINT mode = 0; SUCCEEDED(hr) && mode < 8; mode++) {
            const int minimum = !!(mode & 1), sampled = !!(mode & 2), dual = !!(mode & 4);
            ID3DBlob *ps_code = NULL, *errors = NULL;
            ID3D11PixelShader *ps = NULL;
            ID3D11BlendState *blend = NULL;
            char shader[1536], name[96];
            snprintf(name, sizeof(name), "%s mask %s %s %s", names[format],
                minimum ? "min16" : "float32", sampled ? "sample" : "load",
                dual ? "dual-source" : "alpha");
            snprintf(shader, sizeof(shader),
                "Texture2D<float4> tex : register(t0); SamplerState samp : register(s0);"
                "struct O { float4 c : SV_Target0; float4 m : SV_Target1; };"
                "O main(float4 pos : SV_POSITION) {"
                "%s4 v = tex.%s;"
                "float4 m = %s;"
                "O o; o.c = %s; o.m = m; return o; }",
                minimum ? "min16float" : "float",
                sampled ? "SampleLevel(samp, (pos.xy - float2(3,5))/float2(17,13),0)" :
                          "Load(int3(int2(pos.xy)-int2(3,5),0))",
                format == 0 ? "v.rrrr" : format == 1 ? "v.aaaa" : "v",
                dual ? "m * float4(1,0.5,0.25,1)" : "float4(1,0.5,0.25,m.a)");
            hr = D3DCompile(shader, strlen(shader), NULL, NULL, NULL, "main", "ps_5_0",
                D3DCOMPILE_ENABLE_STRICTNESS, 0, &ps_code, &errors);
            if (FAILED(hr) && errors)
                printf("%s\n", (const char *)ID3D10Blob_GetBufferPointer(errors));
            if (SUCCEEDED(hr)) hr = ID3D11Device_CreatePixelShader(device,
                ID3D10Blob_GetBufferPointer(ps_code), ID3D10Blob_GetBufferSize(ps_code), NULL, &ps);
            const D3D11_BLEND_DESC blend_desc = {.RenderTarget = {{
                TRUE, dual ? D3D11_BLEND_ONE : D3D11_BLEND_SRC_ALPHA,
                dual ? D3D11_BLEND_INV_SRC1_COLOR : D3D11_BLEND_INV_SRC_ALPHA,
                D3D11_BLEND_OP_ADD, D3D11_BLEND_ONE, D3D11_BLEND_ZERO,
                D3D11_BLEND_OP_ADD, D3D11_COLOR_WRITE_ENABLE_ALL
            }}};
            if (SUCCEEDED(hr)) hr = ID3D11Device_CreateBlendState(device, &blend_desc, &blend);
            if (SUCCEEDED(hr)) {
                ID3D11DeviceContext_ClearState(context);
                ID3D11DeviceContext_IASetPrimitiveTopology(context, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
                ID3D11DeviceContext_VSSetShader(context, vs, NULL, 0);
                ID3D11DeviceContext_PSSetShader(context, ps, NULL, 0);
                ID3D11DeviceContext_PSSetShaderResources(context, 0, 1, &srv);
                ID3D11DeviceContext_PSSetSamplers(context, 0, 1, &sampler);
                ID3D11DeviceContext_RSSetState(context, raster);
                ID3D11DeviceContext_RSSetViewports(context, 1, &viewport);
                ID3D11DeviceContext_RSSetScissorRects(context, 1, &rect);
                ID3D11DeviceContext_OMSetBlendState(context, blend, NULL, ~0u);
                ID3D11DeviceContext_OMSetRenderTargets(context, 1, &view, NULL);
                ID3D11DeviceContext_ClearRenderTargetView(context, view, background);
                ID3D11DeviceContext_Draw(context, 3, 0);
                ID3D11DeviceContext_OMSetRenderTargets(context, 0, NULL, NULL);
                ID3D11DeviceContext_CopyResource(context, (ID3D11Resource *)staging, (ID3D11Resource *)target);
                D3D11_MAPPED_SUBRESOURCE mapped = {0};
                hr = ID3D11DeviceContext_Map(context, (ID3D11Resource *)staging,
                    0, D3D11_MAP_READ, 0, &mapped);
                if (SUCCEEDED(hr)) {
                    for (UINT y = 0; SUCCEEDED(hr) && y < 32; y++) {
                        for (UINT x = 0; x < 32; x++) {
                            float mask[4] = {0};
                            const int inside = x >= 3 && x < 20 && y >= 5 && y < 18;
                            if (inside) {
                                const BYTE *p = pixels + (y - 5) * pitch + (x - 3) * bpp;
                                for (UINT c = 0; c < 4; c++)
                                    mask[c] = p[bpp == 1 ? 0 : c == 3 ? 3 : 2 - c] / 255.0f;
                            }
                            const BYTE *actual = (const BYTE *)mapped.pData + y * mapped.RowPitch + x * 4;
                            for (UINT c = 0; c < 4; c++) {
                                const float color = c == 0 ? 1 : c == 1 ? 0.5f : 0.25f;
                                const float m = dual ? mask[c] : mask[3];
                                const float expected = !inside ? background[c] :
                                    c == 3 ? mask[3] : color * m + background[c] * (1 - m);
                                if (abs((int)actual[c] - (int)(expected * 255 + 0.5f)) > 2) {
                                    printf("%s pixel (%u,%u) channel %u: got %u expected %.2f\n",
                                        name, x, y, c, actual[c], expected * 255);
                                    hr = E_FAIL;
                                    break;
                                }
                            }
                            if (FAILED(hr)) break;
                        }
                    }
                    ID3D11DeviceContext_Unmap(context, (ID3D11Resource *)staging, 0);
                }
            }
            failed += check(SUCCEEDED(hr), name, hr);
            ID3D11DeviceContext_ClearState(context);
            if (blend) ID3D11BlendState_Release(blend);
            if (ps) ID3D11PixelShader_Release(ps);
            if (ps_code) ID3D10Blob_Release(ps_code);
            if (errors) ID3D10Blob_Release(errors);
        }
        if (srv) ID3D11ShaderResourceView_Release(srv);
        if (mask_texture) ID3D11Texture2D_Release(mask_texture);
    }

cleanup:
    ID3D11DeviceContext_ClearState(context);
    if (sampler) ID3D11SamplerState_Release(sampler);
    if (raster) ID3D11RasterizerState_Release(raster);
    if (vs) ID3D11VertexShader_Release(vs);
    if (code) ID3D10Blob_Release(code);
    return failed;
}

static int test_shared(ID3D11Device *producer, ID3D11DeviceContext *write_context,
    IDXGIAdapter1 *adapter, int warp, int keyed, int wait_for_write) {
    ID3D11Device *consumer = NULL;
    ID3D11Device1 *consumer1 = NULL;
    ID3D11DeviceContext *read_context = NULL;
    ID3D11Texture2D *source = NULL, *opened = NULL, *staging = NULL;
    ID3D11RenderTargetView *view = NULL;
    IDXGIResource *legacy = NULL;
    IDXGIResource1 *resource = NULL;
    IDXGIKeyedMutex *writer = NULL, *reader = NULL;
    ID3D11Query *completion = NULL;
    HANDLE handle = NULL;
    const char *mode = !keyed ? "legacy shared / GPU completion" :
        wait_for_write ? "NT handle / keyed mutex + GPU completion" : "NT handle / keyed mutex";
    printf("SHARED TEST: %s\n", mode);
    D3D11_TEXTURE2D_DESC desc = {
        .Width = 257, .Height = 143, .MipLevels = 1, .ArraySize = 1,
        .Format = DXGI_FORMAT_B8G8R8A8_UNORM, .SampleDesc = {1, 0},
        .Usage = D3D11_USAGE_DEFAULT,
        .BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE,
        .MiscFlags = keyed ? D3D11_RESOURCE_MISC_SHARED_NTHANDLE |
            D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX : D3D11_RESOURCE_MISC_SHARED
    };
    const D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_0;
    HRESULT hr = D3D11CreateDevice((IDXGIAdapter *)adapter,
        warp ? D3D_DRIVER_TYPE_WARP : D3D_DRIVER_TYPE_UNKNOWN, NULL,
        D3D11_CREATE_DEVICE_BGRA_SUPPORT, &level, 1, D3D11_SDK_VERSION, &consumer, NULL,
        &read_context);
    int failed = check(SUCCEEDED(hr), "create second D3D11 device", hr);
    if (failed) goto cleanup;
    hr = ID3D11Device_CreateTexture2D(producer, &desc, NULL, &source);
    if (SUCCEEDED(hr)) hr = ID3D11Device_CreateRenderTargetView(producer,
        (ID3D11Resource *)source, NULL, &view);
    failed = check(SUCCEEDED(hr), "create shared BGRA target", hr);
    if (failed) goto cleanup;

    if (keyed) {
        hr = ID3D11Texture2D_QueryInterface(source, &IID_IDXGIResource1, (void **)&resource);
        if (SUCCEEDED(hr)) hr = IDXGIResource1_CreateSharedHandle(resource, NULL,
            DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, NULL, &handle);
    } else {
        hr = ID3D11Texture2D_QueryInterface(source, &IID_IDXGIResource, (void **)&legacy);
        if (SUCCEEDED(hr)) hr = IDXGIResource_GetSharedHandle(legacy, &handle);
    }
    failed = check(SUCCEEDED(hr) && handle, "export shared texture handle", hr);
    if (failed) goto cleanup;
    if (keyed) {
        hr = ID3D11Device_QueryInterface(consumer, &IID_ID3D11Device1, (void **)&consumer1);
        if (SUCCEEDED(hr)) hr = ID3D11Device1_OpenSharedResource1(consumer1, handle,
            &IID_ID3D11Texture2D, (void **)&opened);
    } else {
        hr = ID3D11Device_OpenSharedResource(consumer, handle, &IID_ID3D11Texture2D, (void **)&opened);
    }
    failed = check(SUCCEEDED(hr) && opened, "open shared texture on second device", hr);
    if (failed) goto cleanup;
    if (keyed) {
        hr = ID3D11Texture2D_QueryInterface(source, &IID_IDXGIKeyedMutex, (void **)&writer);
        if (SUCCEEDED(hr)) hr = ID3D11Texture2D_QueryInterface(opened,
            &IID_IDXGIKeyedMutex, (void **)&reader);
        failed = check(SUCCEEDED(hr), "query keyed mutex on both devices", hr);
        if (failed) goto cleanup;
    }
    desc.Usage = D3D11_USAGE_STAGING;
    desc.BindFlags = desc.MiscFlags = 0;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    hr = ID3D11Device_CreateTexture2D(consumer, &desc, NULL, &staging);
    failed = check(SUCCEEDED(hr), "create consumer readback", hr);
    if (failed) goto cleanup;
    if (wait_for_write) {
        const D3D11_QUERY_DESC query = {D3D11_QUERY_EVENT, 0};
        hr = ID3D11Device_CreateQuery(producer, &query, &completion);
        failed = check(SUCCEEDED(hr), "create producer completion query", hr);
        if (failed) goto cleanup;
    }

    for (UINT frame = 0; frame < 16; frame++) {
        const char *stage = "producer AcquireSync";
        const UINT64 write_key = frame * 2u, read_key = write_key + 1;
        const FLOAT color[] = {(frame & 1) ? 0.25f : 1.0f, 0.5f, 0.0f, 0.75f};
        const int expected[] = {0, 128, (frame & 1) ? 64 : 255, 191};
        hr = writer ? IDXGIKeyedMutex_AcquireSync(writer, write_key, 2000) : S_OK;
        if (hr == S_OK) {
            if (reader && frame == 0 && !wait_for_write) {
                const HRESULT blocked = IDXGIKeyedMutex_AcquireSync(reader, read_key, 0);
                failed += check(blocked == WAIT_TIMEOUT, "consumer blocked before producer releases key", blocked);
                if (blocked == S_OK) IDXGIKeyedMutex_ReleaseSync(reader, write_key);
            }
            ID3D11DeviceContext_ClearRenderTargetView(write_context, view, color);
            if (completion) {
                stage = "producer GPU completion";
                ID3D11DeviceContext_End(write_context, (ID3D11Asynchronous *)completion);
                ID3D11DeviceContext_Flush(write_context);
                const ULONGLONG deadline = GetTickCount64() + 5000;
                do {
                    hr = ID3D11DeviceContext_GetData(write_context, (ID3D11Asynchronous *)completion, NULL, 0, 0);
                    if (hr != S_FALSE) break;
                    Sleep(1);
                } while (GetTickCount64() < deadline);
            }
            if (writer) {
                const HRESULT release = IDXGIKeyedMutex_ReleaseSync(writer, read_key);
                if (hr == S_OK) {
                    stage = "producer ReleaseSync";
                    hr = release;
                }
            }
        }
        if (hr == S_OK && reader) {
            stage = "consumer AcquireSync";
            hr = IDXGIKeyedMutex_AcquireSync(reader, read_key, 2000);
        }
        if (hr == S_OK) {
            ID3D11DeviceContext_CopyResource(read_context, (ID3D11Resource *)staging, (ID3D11Resource *)opened);
            D3D11_MAPPED_SUBRESOURCE mapped = {0};
            stage = "consumer Map";
            hr = ID3D11DeviceContext_Map(read_context, (ID3D11Resource *)staging, 0, D3D11_MAP_READ, 0, &mapped);
            if (SUCCEEDED(hr)) {
                stage = "consumer pixel comparison";
                if (!mapped.pData || mapped.RowPitch < desc.Width * 4) hr = E_FAIL;
                for (UINT row = 0; hr == S_OK && row < desc.Height; row++) {
                    const BYTE *pixels = (const BYTE *)mapped.pData + (size_t)row * mapped.RowPitch;
                    for (UINT column = 0; column < desc.Width; column++) {
                        const BYTE *pixel = pixels + column * 4;
                        if (abs(pixel[0] - expected[0]) > 1 || abs(pixel[1] - expected[1]) > 1 ||
                            abs(pixel[2] - expected[2]) > 1 || abs(pixel[3] - expected[3]) > 1) {
                            printf("frame %u pixel (%u,%u): BGRA=%u,%u,%u,%u expected %d,%d,%d,%d\n",
                                frame, column, row, pixel[0], pixel[1], pixel[2], pixel[3],
                                expected[0], expected[1], expected[2], expected[3]);
                            hr = E_FAIL;
                            break;
                        }
                    }
                }
                ID3D11DeviceContext_Unmap(read_context, (ID3D11Resource *)staging, 0);
            }
            if (reader) {
                HRESULT release = IDXGIKeyedMutex_ReleaseSync(reader, write_key + 2);
                if (hr == S_OK && release != S_OK) {
                    stage = "consumer ReleaseSync";
                    hr = release;
                }
            }
        }
        if (hr != S_OK) {
            printf("frame %u: %s\n", frame, stage);
            break;
        }
    }
    failed += check(hr == S_OK, mode, hr);

cleanup:
    if (completion) ID3D11Query_Release(completion);
    if (reader) IDXGIKeyedMutex_Release(reader);
    if (writer) IDXGIKeyedMutex_Release(writer);
    if (keyed && handle) CloseHandle(handle);
    if (legacy) IDXGIResource_Release(legacy);
    if (resource) IDXGIResource1_Release(resource);
    if (view) ID3D11RenderTargetView_Release(view);
    if (staging) ID3D11Texture2D_Release(staging);
    if (opened) ID3D11Texture2D_Release(opened);
    if (source) ID3D11Texture2D_Release(source);
    if (read_context) ID3D11DeviceContext_Release(read_context);
    if (consumer1) ID3D11Device1_Release(consumer1);
    if (consumer) ID3D11Device_Release(consumer);
    return failed;
}

int main(int argc, char **argv) {
    int warp = 0, shared = 0, masks = 0;
    for (int arg = 1; arg < argc; arg++) {
        if (strcmp(argv[arg], "--warp") == 0) warp = 1;
        else if (strcmp(argv[arg], "--shared") == 0) shared = 1;
        else if (strcmp(argv[arg], "--masks") == 0) masks = 1;
        else {
            fprintf(stderr, "Usage: %s [--warp] [--shared | --masks]\n", argv[0]);
            return 2;
        }
    }
    const UINT flags = shared ? D3D11_CREATE_DEVICE_BGRA_SUPPORT : 0;
    int failed = 0;
    ID3D11Device *device = NULL;
    ID3D11DeviceContext *context = NULL;
    IDXGIFactory1 *factory = NULL;
    IDXGIAdapter1 *selected = NULL;
    IDXGIDevice *dxgi_device = NULL;
    IDXGIAdapter *adapter = NULL;
    IDXGIAdapter1 *adapter1 = NULL;
    ID3D11Texture2D *texture = NULL, *staging = NULL;
    ID3D11RenderTargetView *view = NULL;
    const D3D_FEATURE_LEVEL requested = D3D_FEATURE_LEVEL_11_0;
    D3D_FEATURE_LEVEL actual = 0;
    HRESULT result;
    if (warp) {
        result = D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_WARP, NULL, flags,
            &requested, 1, D3D11_SDK_VERSION, &device, &actual, &context);
        failed += check(SUCCEEDED(result), "create WARP reference device", result);
        if (failed) goto cleanup;
        goto render;
    }
    result = CreateDXGIFactory1(&IID_IDXGIFactory1, (void **)&factory);
    failed += check(SUCCEEDED(result), "enumerate DXGI adapters", result);
    if (failed) goto cleanup;
    for (UINT index = 0; ; index++) {
        IDXGIAdapter1 *candidate = NULL;
        result = IDXGIFactory1_EnumAdapters1(factory, index, &candidate);
        if (FAILED(result)) break;
        DXGI_ADAPTER_DESC1 description = {0};
        result = IDXGIAdapter1_GetDesc1(candidate, &description);
        if (SUCCEEDED(result)) {
            char name[512] = {0};
            WideCharToMultiByte(CP_UTF8, 0, description.Description, -1,
                name, sizeof name, NULL, NULL);
            printf("DXGI adapter %u: %s; vendor=0x%04x device=0x%04x flags=0x%x\n",
                index, name, description.VendorId, description.DeviceId, description.Flags);
        }
        if (SUCCEEDED(result) && description.VendorId == 0x1af4 &&
            description.DeviceId == 0x1050 && !(description.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)) {
            selected = candidate;
            break;
        }
        IDXGIAdapter1_Release(candidate);
    }
    failed += check(selected != NULL, "locate the VirtIO GPU in DXGI", selected ? S_OK : result);
    if (failed) goto cleanup;
    result = D3D11CreateDevice((IDXGIAdapter *)selected, D3D_DRIVER_TYPE_UNKNOWN, NULL, flags,
        &requested, 1, D3D11_SDK_VERSION, &device, &actual, &context);
    failed += check(SUCCEEDED(result) && device && context && actual >= requested,
        "create DX11 hardware device at feature level 11_0", result);
    if (failed) goto cleanup;

    result = ID3D11Device_QueryInterface(device, &IID_IDXGIDevice, (void **)&dxgi_device);
    if (SUCCEEDED(result)) result = IDXGIDevice_GetAdapter(dxgi_device, &adapter);
    if (SUCCEEDED(result))
        result = IDXGIAdapter_QueryInterface(adapter, &IID_IDXGIAdapter1, (void **)&adapter1);
    DXGI_ADAPTER_DESC1 adapter_description = {0};
    if (SUCCEEDED(result)) result = IDXGIAdapter1_GetDesc1(adapter1, &adapter_description);
    failed += check(SUCCEEDED(result), "identify the adapter used by D3D11", result);
    if (failed) goto cleanup;
    char adapter_name[512] = {0};
    WideCharToMultiByte(CP_UTF8, 0, adapter_description.Description, -1,
        adapter_name, sizeof adapter_name, NULL, NULL);
    printf("Adapter: %s; vendor=0x%04x device=0x%04x flags=0x%x feature=0x%x\n",
        adapter_name, adapter_description.VendorId, adapter_description.DeviceId,
        adapter_description.Flags, actual);
    failed += check(!(adapter_description.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) &&
        adapter_description.VendorId == 0x1af4 && adapter_description.DeviceId == 0x1050,
        "adapter is the VirtIO GPU, without Microsoft Basic Render fallback", S_OK);
    if (failed) goto cleanup;

render:;
    if (shared) {
        failed += test_shared(device, context, selected, warp, 0, 1);
        failed += test_shared(device, context, selected, warp, 1, 0);
        failed += test_shared(device, context, selected, warp, 1, 1);
        goto cleanup;
    }
    D3D11_TEXTURE2D_DESC description = {
        .Width = 32, .Height = 32, .MipLevels = 1, .ArraySize = 1,
        .Format = DXGI_FORMAT_R8G8B8A8_UNORM,
        .SampleDesc = {1, 0}, .Usage = D3D11_USAGE_DEFAULT,
        .BindFlags = D3D11_BIND_RENDER_TARGET
    };
    result = ID3D11Device_CreateTexture2D(device, &description, NULL, &texture);
    failed += check(SUCCEEDED(result) && texture, "create DX11 render target", result);
    if (failed) goto cleanup;
    result = ID3D11Device_CreateRenderTargetView(device, (ID3D11Resource *)texture, NULL, &view);
    failed += check(SUCCEEDED(result) && view, "create render target view", result);
    if (failed) goto cleanup;
    description.Usage = D3D11_USAGE_STAGING;
    description.BindFlags = 0;
    description.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    result = ID3D11Device_CreateTexture2D(device, &description, NULL, &staging);
    failed += check(SUCCEEDED(result) && staging, "create readback texture", result);
    if (failed) goto cleanup;

    const FLOAT color[] = {0.25f, 0.5f, 0.75f, 1.0f};
    ID3D11DeviceContext_ClearRenderTargetView(context, view, color);
    ID3D11DeviceContext_CopyResource(context, (ID3D11Resource *)staging, (ID3D11Resource *)texture);
    D3D11_MAPPED_SUBRESOURCE mapped = {0};
    result = ID3D11DeviceContext_Map(context, (ID3D11Resource *)staging, 0, D3D11_MAP_READ, 0, &mapped);
    failed += check(SUCCEEDED(result), "wait for completed GPU readback", result);
    if (FAILED(result)) goto cleanup;
    int pixels_match = mapped.pData && mapped.RowPitch >= 32 * 4;
    const int expected[] = {64, 128, 191, 255};
    for (UINT row = 0; pixels_match && row < description.Height; row++) {
        const unsigned char *pixels = (const unsigned char *)mapped.pData + row * mapped.RowPitch;
        for (UINT column = 0; column < description.Width; column++)
            for (int channel = 0; channel < 4; channel++)
                if (abs(pixels[column * 4 + channel] - expected[channel]) > 1)
                    pixels_match = 0;
    }
    ID3D11DeviceContext_Unmap(context, (ID3D11Resource *)staging, 0);
    failed += check(pixels_match, "all rendered pixels match the GPU clear color", S_OK);
    if (pixels_match) failed += masks ?
        test_masks(device, context, texture, staging, view) :
        test_draw(device, context, texture, staging, view);
    result = ID3D11Device_GetDeviceRemovedReason(device);
    failed += check(SUCCEEDED(result), "device remains healthy after GPU work", result);

cleanup:
    if (selected) IDXGIAdapter1_Release(selected);
    if (factory) IDXGIFactory1_Release(factory);
    if (view) ID3D11RenderTargetView_Release(view);
    if (staging) ID3D11Texture2D_Release(staging);
    if (texture) ID3D11Texture2D_Release(texture);
    if (adapter1) IDXGIAdapter1_Release(adapter1);
    if (adapter) IDXGIAdapter_Release(adapter);
    if (dxgi_device) IDXGIDevice_Release(dxgi_device);
    if (context) {
        ID3D11DeviceContext_ClearState(context);
        ID3D11DeviceContext_Flush(context);
        ID3D11DeviceContext_Release(context);
    }
    if (device) ID3D11Device_Release(device);
    printf("RESULT: %s\n", failed ? "FAIL" : "PASS");
    return failed ? 1 : 0;
}
