#include "npt_shared.h"
#include "npt_context.h"
#include "virgl_hw.h"
#include "neptune-protocol/npt_protocol_transport.h"

static uint32_t virgl_format(DXGI_FORMAT format)
{
    switch (format) {
    case DXGI_FORMAT_B8G8R8A8_UNORM: return VIRGL_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_B8G8R8X8_UNORM: return VIRGL_FORMAT_B8G8R8X8_UNORM;
    case DXGI_FORMAT_R8G8B8A8_UNORM: return VIRGL_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_R10G10B10A2_UNORM: return VIRGL_FORMAT_R10G10B10A2_UNORM;
    default: return 0;
    }
}

HRESULT npt_shared_export_blob(struct npt_context *ctx, uint64_t texture_id,
    uint64_t blob_id, uint32_t data_res_id, uint32_t data_off)
{
    if (!texture_id || !blob_id) return NPT_E_INVALIDARG;
    struct npt_resource *data = npt_context_pin_shm_resource(ctx, data_res_id);
    if (!data) return NPT_E_INVALIDARG;
    HRESULT result = NPT_E_INVALIDARG;
    void *texture = npt_context_lookup_object(ctx, NULL, texture_id, NPT_OBJECT_TYPE_ID3D11TEXTURE2D);
    if (!texture || (uint64_t)data_off + sizeof(struct npt_blob_export_info) > data->size) goto done;
    D3D11_TEXTURE2D_DESC desc = {0};
    NPT_COM_VTBL_FUNC(PFN_ID3D11Texture2D_GetDesc, npt_com_vtable(texture),
        NPT_VTBL_ID3D11Texture2D_GetDesc)(texture, &desc);
    uint32_t format = virgl_format(desc.Format);
    if (!format || desc.SampleDesc.Count != 1 || desc.ArraySize != 1 || desc.MipLevels != 1) goto done;
    void *resource = NULL;
    bool nt_handle = (desc.MiscFlags & D3D11_RESOURCE_MISC_SHARED_NTHANDLE) != 0;
    result = npt_com_query_interface(texture,
        nt_handle ? &NPT_IID_IDXGIResource1 : &NPT_IID_IDXGIResource, &resource);
    if (NPT_FAILED(result)) goto done;
    HANDLE handle = NULL;
    if (nt_handle)
        result = NPT_COM_VTBL_FUNC(PFN_IDXGIResource1_CreateSharedHandle, npt_com_vtable(resource),
            NPT_VTBL_IDXGIResource1_CreateSharedHandle)(resource, NULL,
                DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, NULL, &handle);
    else
        result = NPT_COM_VTBL_FUNC(PFN_IDXGIResource_GetSharedHandle, npt_com_vtable(resource),
            NPT_VTBL_IDXGIResource_GetSharedHandle)(resource, &handle);
    npt_com_release(resource);
    if (NPT_FAILED(result) || !handle) goto done;
    int fd = npt_win32_shared_register(handle, texture, nt_handle);
    if (fd < 0) { result = NPT_E_OUTOFMEMORY; goto done; }
    // Opaque Windows GPU storage has no linear CPU mapping or DRM modifier.
    struct npt_blob_export_info info = { .modifier = UINT64_MAX, .plane_count = 1 };
    info.planes[0].pitch = (uint64_t)desc.Width * 4;
    info.allocation_size = info.planes[0].pitch * desc.Height;
    if (!npt_context_register_pending_blob(ctx, blob_id, VIRGL_RESOURCE_FD_OPAQUE,
                                           fd, info.allocation_size, format)) {
        npt_win32_fd_close(fd);
        result = NPT_E_OUTOFMEMORY;
        goto done;
    }
    memcpy((BYTE *)data->u.data + data_off, &info, sizeof(info));
    result = NPT_S_OK;
done:
    npt_context_unpin_resource(ctx, data);
    return result;
}

HRESULT npt_shared_open_res(struct npt_context *ctx, uint64_t device_id,
    const struct npt_cmd_shared_open_res *cmd)
{
    if (!device_id || !cmd->res_id || !cmd->mint_object_id) return NPT_E_INVALIDARG;
    void *device = npt_context_lookup_object(ctx, NULL, device_id, NPT_OBJECT_TYPE_ID3D11DEVICE);
    if (!device) return NPT_E_INVALIDARG;
    int reference = -1;
    for (unsigned waited = 0; waited <= 1000; waited += 2) {
        mtx_lock(&ctx->resource_mutex);
        struct hash_entry *entry = _mesa_hash_table_search(ctx->resource_table, &cmd->res_id);
        struct npt_resource *resource = entry ? entry->data : NULL;
        if (resource && resource->fd_type == VIRGL_RESOURCE_FD_OPAQUE)
            reference = npt_win32_fd_dup(resource->u.fd);
        mtx_unlock(&ctx->resource_mutex);
        if (entry) break;
        Sleep(2);
    }
    if (reference < 0) return NPT_E_INVALIDARG;
    bool nt_handle = false;
    HANDLE handle = npt_win32_shared_handle(reference, &nt_handle);
    HRESULT result = NPT_E_INVALIDARG;
    if (handle) {
        void *texture = NULL;
        if (nt_handle) {
            void *device1 = NULL;
            result = npt_com_query_interface(device, &NPT_IID_ID3D11Device1, &device1);
            if (NPT_SUCCEEDED(result)) {
                result = NPT_COM_VTBL_FUNC(PFN_ID3D11Device1_OpenSharedResource1, npt_com_vtable(device1),
                    NPT_VTBL_ID3D11Device1_OpenSharedResource1)(device1, handle, &NPT_IID_ID3D11Texture2D, &texture);
                npt_com_release(device1);
            }
        } else
            result = NPT_COM_VTBL_FUNC(PFN_ID3D11Device_OpenSharedResource, npt_com_vtable(device),
                NPT_VTBL_ID3D11Device_OpenSharedResource)(device, handle, &NPT_IID_ID3D11Texture2D, &texture);
        if (NPT_SUCCEEDED(result) && texture)
            npt_context_register_object(ctx, cmd->mint_object_id, texture, NPT_OBJECT_TYPE_ID3D11TEXTURE2D);
    }
    npt_win32_fd_close(reference);
    return result;
}
