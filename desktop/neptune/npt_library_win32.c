#include "npt_library.h"
#include <windows.h>
#include "npt_com.h"
#include "neptune-protocol/npt_protocol_defs.h"

static PFN_D3D11CreateDevice native_create_device;

static HRESULT NPT_STDMETHODCALLTYPE create_device(IDXGIAdapter *adapter,
    D3D_DRIVER_TYPE driver, HMODULE software, UINT flags,
    const D3D_FEATURE_LEVEL *levels, UINT level_count, UINT sdk,
    ID3D11Device **device, D3D_FEATURE_LEVEL *level, ID3D11DeviceContext **context)
{
    ID3D11DeviceContext *immediate = NULL;
    HRESULT result = native_create_device(adapter, driver, software,
        flags & ~D3D11_CREATE_DEVICE_SINGLETHREADED, levels, level_count,
        sdk, device, level, &immediate);
    if (SUCCEEDED(result) && immediate) {
        void *multithread = NULL;
        HRESULT query = npt_com_query_interface(immediate, &NPT_IID_ID3D11Multithread, &multithread);
        if (SUCCEEDED(query)) {
            NPT_COM_VTBL_FUNC(PFN_ID3D11Multithread_SetMultithreadProtected,
                npt_com_vtable(multithread), NPT_VTBL_ID3D11Multithread_SetMultithreadProtected)(multithread, TRUE);
            npt_com_release(multithread);
        } else {
            npt_com_release(immediate);
            if (device && *device) { npt_com_release(*device); *device = NULL; }
            if (context) *context = NULL;
            return query;
        }
    }
    if (context) *context = immediate;
    else if (immediate) npt_com_release(immediate);
    return result;
}

static void *system_library(const WCHAR *name)
{
    return LoadLibraryExW(name, NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
}

#define LOAD_ENTRY(module, field, type, symbol) \
    lib->field = ((union { FARPROC raw; type fn; }){ .raw = (module) ? GetProcAddress((HMODULE)(module), symbol) : NULL }).fn

bool npt_library_init(struct npt_d3d_library *lib)
{
    memset(lib, 0, sizeof(*lib));
    lib->d3d11_module = system_library(L"d3d11.dll");
    lib->dxgi_module = system_library(L"dxgi.dll");
    lib->d3d12_module = system_library(L"d3d12.dll");
    LOAD_ENTRY(lib->d3d11_module, pfn_D3D11CreateDevice, PFN_D3D11CreateDevice, "D3D11CreateDevice");
    LOAD_ENTRY(lib->d3d11_module, pfn_D3D11On12CreateDevice, PFN_D3D11On12CreateDevice, "D3D11On12CreateDevice");
    LOAD_ENTRY(lib->dxgi_module, pfn_CreateDXGIFactory1, PFN_CreateDXGIFactory1, "CreateDXGIFactory1");
    LOAD_ENTRY(lib->d3d12_module, pfn_D3D12CreateDevice, PFN_D3D12CreateDevice, "D3D12CreateDevice");
    LOAD_ENTRY(lib->d3d12_module, pfn_D3D12SerializeRootSignature,
               PFN_npt_lib_D3D12SerializeRootSignature, "D3D12SerializeRootSignature");
    LOAD_ENTRY(lib->d3d12_module, pfn_D3D12SerializeVersionedRootSignature,
               PFN_npt_lib_D3D12SerializeVersionedRootSignature, "D3D12SerializeVersionedRootSignature");
    if (!lib->pfn_D3D11CreateDevice || !lib->pfn_CreateDXGIFactory1) {
        npt_log("Windows native D3D11/DXGI entry points are unavailable");
        npt_library_fini(lib);
        return false;
    }
    native_create_device = lib->pfn_D3D11CreateDevice;
    lib->pfn_D3D11CreateDevice = create_device;
    npt_log("loaded Windows native D3D11/DXGI; D3D12=%d", lib->pfn_D3D12CreateDevice != NULL);
    return true;
}

void npt_library_fini(struct npt_d3d_library *lib)
{
    if (lib->d3d11_module) FreeLibrary((HMODULE)lib->d3d11_module);
    if (lib->dxgi_module) FreeLibrary((HMODULE)lib->dxgi_module);
    if (lib->d3d12_module) FreeLibrary((HMODULE)lib->d3d12_module);
    memset(lib, 0, sizeof(*lib));
    native_create_device = NULL;
}
