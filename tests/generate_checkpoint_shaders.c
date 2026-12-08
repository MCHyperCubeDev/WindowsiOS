/* Compile deterministic fixtures using the Windows SDK; no external compiler. */
#define COBJMACROS
#include <windows.h>
#pragma warning(push)
#pragma warning(disable:4115)
#include <d3dcompiler.h>
#pragma warning(pop)
#include <stdio.h>
#include <string.h>

static int emit(FILE *file, const char *name, const char *entry, const char *target)
{
    static const char source[] =
        "float4 vs(uint id : SV_VertexID) : SV_POSITION {"
        " float2 p = float2((id << 1) & 2, id & 2);"
        " return float4(p * float2(2, -2) + float2(-1, 1), 0, 1); }"
        "float4 ps() : SV_TARGET { return float4(1, 0, 0, 1); }";
    ID3DBlob *blob = NULL, *errors = NULL;
    HRESULT hr = D3DCompile(source, strlen(source), "checkpoint-fixture", NULL, NULL,
        entry, target, D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &blob, &errors);
    if (FAILED(hr)) {
        if (errors) fwrite(ID3D10Blob_GetBufferPointer(errors), 1,
            ID3D10Blob_GetBufferSize(errors), stderr);
        if (errors) ID3D10Blob_Release(errors);
        if (blob) ID3D10Blob_Release(blob);
        return 1;
    }
    const unsigned char *bytes = ID3D10Blob_GetBufferPointer(blob);
    SIZE_T size = ID3D10Blob_GetBufferSize(blob);
    fprintf(file, "static const unsigned char %s[] = {", name);
    for (SIZE_T i = 0; i < size; i++) fprintf(file, "%s0x%02x,", i % 16 ? "" : "\n", bytes[i]);
    fprintf(file, "\n};\n");
    ID3D10Blob_Release(blob);
    if (errors) ID3D10Blob_Release(errors);
    return ferror(file) ? 1 : 0;
}
int main(int argc, char **argv)
{
    if (argc != 2) return 2;
    FILE *file = NULL;
    if (fopen_s(&file, argv[1], "wb") || !file) return 3;
    int failed = emit(file, "checkpoint_vs", "vs", "vs_5_0") ||
                 emit(file, "checkpoint_ps", "ps", "ps_5_0");
    if (fclose(file)) failed = 1;
    return failed;
}
