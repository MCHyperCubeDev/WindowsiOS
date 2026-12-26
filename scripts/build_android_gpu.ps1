param(
    [ValidateSet('virglrenderer', 'vkd3d-proton', 'libepoxy', 'dxvk-native')]
    [string]$Target = 'virglrenderer',
    [string]$NdkRoot,
    [int]$Api = 28,
    [switch]$ConfigureOnly
)

$ErrorActionPreference = 'Stop'
$projectRoot = Split-Path $PSScriptRoot -Parent
$cache = Join-Path $projectRoot '.cache/android'
$downloads = Join-Path $cache 'downloads'
$buildRoot = Join-Path $cache 'gpu-build'
$prefix = Join-Path $cache 'gpu-install'
$tools = Join-Path $cache 'gpu-tools'
$python = Join-Path $cache 'gpu-venv/Scripts/python.exe'
if (Test-Path -LiteralPath $python) {
    try { & $python --version 2>&1 | Out-Null } catch { $LASTEXITCODE = 1 }
}
if (-not (Test-Path -LiteralPath $python) -or $LASTEXITCODE) {
    $python = (Get-Command python -ErrorAction Stop).Source
    $gpuSitePackages = Join-Path $cache 'gpu-venv/Lib/site-packages'
    if (Test-Path -LiteralPath $gpuSitePackages) {
        $env:PYTHONPATH = if ($env:PYTHONPATH) { "$gpuSitePackages;$env:PYTHONPATH" } else { $gpuSitePackages }
    }
}
if (-not $NdkRoot) {
    $NdkRoot = Join-Path $downloads 'android-ndk-r30-windows/android-ndk-r30'
}
$toolchain = Join-Path $NdkRoot 'toolchains/llvm/prebuilt/windows-x86_64'
$glslc = Join-Path $NdkRoot 'shader-tools/windows-x86_64/glslc.exe'
$llvmNm = Join-Path $toolchain 'bin/llvm-nm.exe'
$llvmReadelf = Join-Path $toolchain 'bin/llvm-readelf.exe'
foreach ($required in @($python, "$toolchain/bin/clang.exe", "$toolchain/bin/llvm-ar.exe", $llvmNm, $llvmReadelf, $glslc)) {
    if (-not (Test-Path -LiteralPath $required)) { throw "Missing build prerequisite: $required" }
}
New-Item -ItemType Directory -Force -Path $buildRoot, $prefix | Out-Null
New-Item -ItemType Directory -Force -Path $tools | Out-Null
$pkgConfig = Join-Path $tools 'pkg-config.cmd'
$pkgConfigScript = Join-Path $projectRoot 'scripts/gpu_pkg_config.ps1'
if (-not (Test-Path -LiteralPath $pkgConfig)) {
    "@powershell -NoProfile -ExecutionPolicy Bypass -File `"$pkgConfigScript`" %*" |
        Set-Content -LiteralPath $pkgConfig -Encoding ASCII
}
$glslang = Join-Path $tools 'glslangValidator.cmd'
@"
@"$python" "$projectRoot/scripts/glslang_validator.py" %*
"@ | Set-Content -LiteralPath $glslang -Encoding ASCII
$cp = Join-Path $tools 'cp.cmd'
@'
@powershell -NoProfile -ExecutionPolicy Bypass -Command "Copy-Item -LiteralPath '%~1' -Destination '%~2' -Force"
'@ | Set-Content -LiteralPath $cp -Encoding ASCII
$crossFile = Join-Path $buildRoot 'android-arm64.ini'
$toolchainPath = $toolchain.Replace('\', '/')
$pkgConfigPath = $pkgConfig.Replace('\', '/')
$cross = @"
[binaries]
c = ['$toolchainPath/bin/clang.exe', '--target=aarch64-linux-android$Api']
cpp = ['$toolchainPath/bin/clang++.exe', '--target=aarch64-linux-android$Api']
ar = '$toolchainPath/bin/llvm-ar.exe'
strip = '$toolchainPath/bin/llvm-strip.exe'
pkg-config = '$pkgConfigPath'

[host_machine]
system = 'android'
cpu_family = 'aarch64'
cpu = 'armv8-a'
endian = 'little'

[properties]
needs_exe_wrapper = true

[built-in options]
c_link_args = ['-Wl,-z,max-page-size=16384']
cpp_link_args = ['-Wl,-z,max-page-size=16384', '-static-libstdc++']
"@
[System.IO.File]::WriteAllText($crossFile, $cross, (New-Object System.Text.UTF8Encoding $false))
$sourceName = if ($Target -eq 'virglrenderer') { 'utm-virglrenderer' } else { $Target }
$source = Join-Path $downloads $sourceName
$directxNative = Join-Path $downloads 'directx-native'
$directxSubproject = Join-Path $source 'subprojects/directx-native'
$usesDirectxNative = $Target -in @('virglrenderer', 'dxvk-native')
if ($usesDirectxNative -and -not (Test-Path -LiteralPath $directxSubproject) -and
    (Test-Path -LiteralPath $directxNative)) {
    Copy-Item -LiteralPath $directxNative -Destination $directxSubproject -Recurse
}
if ($usesDirectxNative -and (Test-Path -LiteralPath (Join-Path $directxSubproject 'meson.build'))) {
    $directxBuild = Join-Path $directxSubproject 'meson.build'
    $text = Get-Content -LiteralPath $directxBuild -Raw
    $text = [regex]::Replace($text, "elif system == 'linux'(?: or system == 'android')*",
                             "elif system == 'linux' or system == 'android'")
    Set-Content -LiteralPath $directxBuild -Value $text -NoNewline
    $dxnShm = Join-Path $directxSubproject 'src/dxn_shm_linux.c'
    if (Test-Path -LiteralPath $dxnShm) {
        $text = Get-Content -LiteralPath $dxnShm -Raw
        if ($text -notmatch '<android/sharedmem.h>') {
            $text = $text.Replace('#include <errno.h>', @'
#include <errno.h>
#if defined(__ANDROID__)
#include <android/sharedmem.h>
#endif
'@.TrimEnd())
        }
        $pattern = '(?s)    int fd = memfd_create\("dxn-shm", MFD_CLOEXEC \| MFD_ALLOW_SEALING\);.*?    return fd;'
        $replacement = @'
#if defined(__ANDROID__)
    return ASharedMemory_create("dxn-shm", (size_t)size);
#else
    int fd = memfd_create("dxn-shm", MFD_CLOEXEC | MFD_ALLOW_SEALING);
    if (fd < 0)
        return -1;
    /* udmabuf refuses a memfd that could shrink under its pages. */
    if (ftruncate(fd, (off_t)size) != 0 ||
        fcntl(fd, F_ADD_SEALS, F_SEAL_SHRINK) != 0) {
        const int saved_errno = errno;
        close(fd);
        errno = saved_errno;
        return -1;
    }
    return fd;
#endif
'@
        if ($text -notmatch 'return ASharedMemory_create') {
            $text = [regex]::Replace($text, $pattern, $replacement.TrimEnd())
        }
        Set-Content -LiteralPath $dxnShm -Value $text -NoNewline
    }
}
if ($Target -eq 'virglrenderer') {
    foreach ($patchName in @('virgl-venus-android-loader.patch', 'virgl-android-memfd-seals.patch',
                              'virgl-neptune-creation-shadow.patch')) {
        $patch = Join-Path $projectRoot "patches/$patchName"
        & git -C $source apply --reverse --check $patch 2>$null
        if ($LASTEXITCODE -ne 0) {
            & git -C $source apply --whitespace=nowarn $patch
            if ($LASTEXITCODE -ne 0) { throw "Android renderer patch failed: $patchName" }
        }
    }
    $blobDiagnostic = Join-Path $source 'src/virglrenderer.c'
    if (-not (Get-Content -LiteralPath $blobDiagnostic -Raw).Contains('info->virgl_format = res->export_format')) {
        & git -C $source apply --whitespace=nowarn (Join-Path $projectRoot 'patches/virgl-neptune-scanout-format.patch')
        if ($LASTEXITCODE -ne 0) { throw 'Android Neptune scanout format patch failed.' }
    }
    if (-not (Get-Content -LiteralPath $blobDiagnostic -Raw).Contains('create_blob: duplicate global resource')) {
        $blobDiagnosticPatch = Join-Path $projectRoot 'patches/virgl-neptune-blob-diagnostics.patch'
        & git -C $source apply --whitespace=nowarn $blobDiagnosticPatch
        if ($LASTEXITCODE -ne 0) { throw "Android Neptune blob diagnostic patch failed: $blobDiagnosticPatch" }
    }
    $proxyBlobDiagnostic = Join-Path $source 'src/proxy/proxy_context.c'
    if (-not (Get-Content -LiteralPath $proxyBlobDiagnostic -Raw).Contains('proxy: create_blob reply')) {
        $proxyBlobDiagnosticPatch = Join-Path $projectRoot 'patches/virgl-neptune-proxy-blob-diagnostics.patch'
        & git -C $source apply --whitespace=nowarn $proxyBlobDiagnosticPatch
        if ($LASTEXITCODE -ne 0) { throw "Android Neptune proxy blob diagnostic patch failed: $proxyBlobDiagnosticPatch" }
    }
    $misc = Join-Path $source 'src/mesa/util/os_misc.c'
    $text = Get-Content -LiteralPath $misc -Raw
    $text = $text.Replace('#  include <log/log.h>', '#  include <android/log.h>')
    $text = $text.Replace('#  include <cutils/properties.h>', @'
#  include <sys/system_properties.h>
#  define PROPERTY_VALUE_MAX PROP_VALUE_MAX
#  define PROPERTY_KEY_MAX 256
#  define property_get(key, value, fallback) __system_property_get(key, value)
'@)
    $text = $text.Replace('LOG_PRI(ANDROID_LOG_ERROR, LOG_TAG, "%s", message);',
                           '__android_log_print(ANDROID_LOG_ERROR, LOG_TAG, "%s", message);')
    Set-Content -LiteralPath $misc -Value $text -NoNewline
    $nptCommon = Join-Path $source 'src/neptune/npt_common.c'
    if (Test-Path -LiteralPath $nptCommon) {
        $text = Get-Content -LiteralPath $nptCommon -Raw
        $androidWait = @'
#if defined(__ANDROID__)
   clock_gettime(CLOCK_REALTIME, &ts);
   ts.tv_sec += (time_t)(ns / ns_per_sec);
   ts.tv_nsec += (long)(ns % ns_per_sec);
   if (ts.tv_nsec >= (long)ns_per_sec) {
      ts.tv_sec += 1;
      ts.tv_nsec -= (long)ns_per_sec;
   }
   rc = pthread_cond_timedwait(cond, mutex, &ts);
#else
   clock_gettime(CLOCK_MONOTONIC, &ts);
   ts.tv_sec += (time_t)(ns / ns_per_sec);
   ts.tv_nsec += (long)(ns % ns_per_sec);
   if (ts.tv_nsec >= (long)ns_per_sec) {
      ts.tv_sec += 1;
      ts.tv_nsec -= (long)ns_per_sec;
   }
   rc = pthread_cond_clockwait(cond, mutex, CLOCK_MONOTONIC, &ts);
#endif
'@
        $pattern = '(?s)#else\s+struct timespec ts;.*?\r?\n\s*if \(rc == 0\)'
        $replacement = "#else`n   struct timespec ts;`n" + $androidWait.TrimEnd() + "`n#endif`n   if (rc == 0)"
        $text = [regex]::Replace($text, $pattern, $replacement)
        Set-Content -LiteralPath $nptCommon -Value $text -NoNewline
    }
    $srcMeson = Join-Path $source 'src/meson.build'
    if (Test-Path -LiteralPath $srcMeson) {
        $text = Get-Content -LiteralPath $srcMeson -Raw
        $text = [regex]::Replace($text,
            "if host_machine\.system\(\) == 'linux'(?: or host_machine\.system\(\) == 'android')*",
            "if host_machine.system() == 'linux' or host_machine.system() == 'android'")
        Set-Content -LiteralPath $srcMeson -Value $text -NoNewline
    }
    $hostmemHeader = Join-Path $source 'src/neptune/npt_hostmem.h'
    if (Test-Path -LiteralPath $hostmemHeader) {
        $text = Get-Content -LiteralPath $hostmemHeader -Raw
        $text = $text.Replace('#ifdef __linux__',
                             '#if defined(__linux__) || defined(__ANDROID__)')
        Set-Content -LiteralPath $hostmemHeader -Value $text -NoNewline
    }
    $hostmem = Join-Path $source 'src/neptune/npt_hostmem.c'
    if (Test-Path -LiteralPath $hostmem) {
        $text = Get-Content -LiteralPath $hostmem -Raw
        $androidVulkan = (@'
#if defined(__ANDROID__)
   hostmem.lib = dlopen("libwindowsvulkan.so", RTLD_NOW | RTLD_LOCAL);
#else
   hostmem.lib = dlopen("libvulkan.so.1", RTLD_NOW | RTLD_LOCAL);
#endif
'@.TrimEnd() + "`n   ")
        $text = [regex]::Replace(
            $text,
            '(?s)(?:#if defined\(__ANDROID__\)\s+hostmem\.lib = dlopen\("lib(?:windows)?vulkan\.so".*?#else\s+)?\s*hostmem\.lib = dlopen\("libvulkan\.so\.1", RTLD_NOW \| RTLD_LOCAL\);\s*(?:#endif\s*)*',
            $androidVulkan,
            1)
        $text = $text.Replace('npt_log("hostmem: dlopen(libvulkan.so.1) failed: %s", dlerror());',
                             'npt_log("hostmem: dlopen(libvulkan) failed: %s", dlerror());')
        Set-Content -LiteralPath $hostmem -Value $text -NoNewline
    }
    $virglMeson = Join-Path $source 'meson.build'
    if (Test-Path -LiteralPath $virglMeson) {
        $text = Get-Content -LiteralPath $virglMeson -Raw
        if ($text -notmatch "host_machine\.system\(\) == 'android'") {
            $pattern = "(?m)^      else\r?\n         if libdrm_dep\.found\(\)"
            $replacement = @'
      elif host_machine.system() == 'android'
         have_egl = cc.has_header('sys/mman.h', required: require_egl)
      else
         if libdrm_dep.found()
'@
            $patched = [regex]::Replace($text, $pattern, $replacement.TrimEnd(), 1)
            if ($patched -eq $text) { throw "Android EGL patch did not match $virglMeson" }
            $text = $patched
        }
        Set-Content -LiteralPath $virglMeson -Value $text -NoNewline
    }
    $virglWinsys = Join-Path $source 'src/vrend/vrend_winsys.c'
    if (Test-Path -LiteralPath $virglWinsys) {
        $text = Get-Content -LiteralPath $virglWinsys -Raw
        if ($text -notmatch 'virgl_egl_init\(\(EGLNativeDisplayType\)EGL_DEFAULT_DISPLAY') {
            $pattern = '(?s)#else\s+\(void\)preferred_fd;\s+virgl_error\("EGL is not supported on this platform\\n"\);\s+return -1;\s+#endif'
            $replacement = @'
#else
      (void)preferred_fd;
      egl = virgl_egl_init((EGLNativeDisplayType)EGL_DEFAULT_DISPLAY,
                           flags & VIRGL_RENDERER_USE_SURFACELESS,
                           flags & VIRGL_RENDERER_USE_GLES);
      if (!egl)
         return -1;
      use_context = CONTEXT_EGL;
#endif
'@
            $patched = [regex]::Replace($text, $pattern, $replacement.TrimEnd(), 1)
            if ($patched -eq $text) { throw "Android EGL winsys patch did not match $virglWinsys" }
            $text = $patched
        }
        if ($text -match '(?s)#ifdef ENABLE_GBM\s+if \(use_context == CONTEXT_EGL\) \{\s+virgl_egl_destroy') {
            $pattern = '(?s)#ifdef ENABLE_GBM\s+if \(use_context == CONTEXT_EGL\) \{\s+virgl_egl_destroy\(egl\);\s+egl = NULL;\s+use_context = CONTEXT_NONE;\s+if \(gbm\) \{\s+virgl_gbm_fini\(gbm\);\s+gbm = NULL;\s+\}\s+\} else if \(use_context == CONTEXT_EGL_EXTERNAL\) \{\s+free\(egl\);\s+egl = NULL;\s+use_context = CONTEXT_NONE;\s+\}\s+#endif'
            $replacement = @'
#ifdef HAVE_EPOXY_EGL_H
   if (use_context == CONTEXT_EGL) {
      virgl_egl_destroy(egl);
      egl = NULL;
      use_context = CONTEXT_NONE;
#ifdef ENABLE_GBM
      if (gbm) {
         virgl_gbm_fini(gbm);
         gbm = NULL;
      }
#endif
   } else if (use_context == CONTEXT_EGL_EXTERNAL) {
      free(egl);
      egl = NULL;
      use_context = CONTEXT_NONE;
   }
#endif
'@
            $patched = [regex]::Replace($text, $pattern, $replacement.TrimEnd(), 1)
            if ($patched -eq $text) { throw "Android EGL cleanup patch did not match $virglWinsys" }
            $text = $patched
        }
        Set-Content -LiteralPath $virglWinsys -Value $text -NoNewline
    }
    $fencePatch = Join-Path $projectRoot 'patches/virgl-fence-shared-lifetime.patch'
    & git -C $source apply --reverse --check $fencePatch 2>$null
    if ($LASTEXITCODE -ne 0) {
        $virglFence = Join-Path $source 'src/virgl_fence.c'
        $text = Get-Content -LiteralPath $virglFence -Raw
        $text = [regex]::Replace($text,
            '(?s)(virgl_fence_table_cleanup\(void\)\s*\{)\s*if \(!virgl_fence_table\)\s*return;\s*(_mesa_hash_table_u64_destroy)',
            '$1' + "`n" + '   $2')
        Set-Content -LiteralPath $virglFence -Value $text -NoNewline
        & git -C $source apply --whitespace=nowarn $fencePatch
        if ($LASTEXITCODE -ne 0) { throw 'Android shared fence lifetime patch failed.' }
    }
    $cleanupPatch = Join-Path $projectRoot 'patches/virgl-venus-device-cleanup-lock.patch'
    & git -C $source apply --reverse --check $cleanupPatch 2>$null
    if ($LASTEXITCODE -ne 0) {
        & git -C $source apply --whitespace=nowarn $cleanupPatch
        if ($LASTEXITCODE -ne 0) { throw 'Venus device cleanup lock patch failed.' }
    }
}
if ($Target -eq 'vkd3d-proton') {
    $sonamesFile = Join-Path $source 'include/vkd3d_sonames.h'
    $text = Get-Content -LiteralPath $sonamesFile -Raw
    $text = $text.Replace('#define SONAME_LIBVULKAN "libvulkan.so"',
                          '#define SONAME_LIBVULKAN "libwindowsvulkan.so"')
    Set-Content -LiteralPath $sonamesFile -Value $text -NoNewline
    $d3d12Main = Join-Path $source 'libs/d3d12/main.c'
    if (Test-Path -LiteralPath $d3d12Main) {
        $text = Get-Content -LiteralPath $d3d12Main -Raw
        if ($text -notmatch 'vkd3d_native_abi_version') {
            $abiExport = @'

#if !defined(_WIN32)
__attribute__((visibility("default"))) uint32_t
vkd3d_native_abi_version(void)
{
    return 1u;
}
#endif
'@
            $text = $text.Replace('#include <inttypes.h>', '#include <inttypes.h>' + $abiExport)
            Set-Content -LiteralPath $d3d12Main -Value $text -NoNewline
        }
    }
    $fileUtils = Join-Path $source 'libs/vkd3d-common/file_utils.c'
    if (Test-Path -LiteralPath $fileUtils) {
        $text = Get-Content -LiteralPath $fileUtils -Raw
        $replacement = @'
#elif defined(__ANDROID__)
    if (link(from_path, to_path) != 0)
        return false;
    if (unlink(from_path) != 0) {
        unlink(to_path);
        return false;
    }
    return true;
#else
    return renameat2(AT_FDCWD, from_path, AT_FDCWD, to_path, RENAME_NOREPLACE) == 0;
#endif
'@
        $pattern = '(?s)#else\s+return renameat2\(AT_FDCWD, from_path, AT_FDCWD, to_path, RENAME_NOREPLACE\) == 0;\s+#endif'
        $text = [regex]::new($pattern).Replace($text, $replacement.TrimEnd(), 1)
        Set-Content -LiteralPath $fileUtils -Value $text -NoNewline
    }
    $d3d12Device = Join-Path $source 'libs/vkd3d/device.c'
    if (Test-Path -LiteralPath $d3d12Device) {
        $text = Get-Content -LiteralPath $d3d12Device -Raw
        $pattern = '(?s)    if \(!single_storage_texel \|\| !single_uniform_texel\)\s+\{\s+ERR\("Lacking support for single texel alignment\.\\n"\);\s+return E_INVALIDARG;\s+\}'
        $replacement = @'
#if !defined(__ANDROID__)
    if (!single_storage_texel || !single_uniform_texel)
    {
        ERR("Lacking support for single texel alignment.\n");
        return E_INVALIDARG;
    }
#endif
'@
        $patched = [regex]::Replace($text, $pattern, $replacement.TrimEnd(), 1)
        if ($patched -eq $text -and $text -notmatch '(?s)#if !defined\(__ANDROID__\)\s+if \(!single_storage_texel \|\| !single_uniform_texel\)') {
            throw "Android vkd3d texel alignment patch did not match $d3d12Device"
        }
        $maintenancePattern = '(?s)    if \(!physical_device_info->maintenance_5_features\.maintenance5 \|\|\s+!physical_device_info->maintenance_6_features\.maintenance6\)\s+\{\s+ERR\("maintenance5 and/or maintenance6 not supported by this implementation\. This is required for correct operation\.\\n"\);\s+return E_INVALIDARG;\s+\}'
        $maintenanceReplacement = @'
#if !defined(__ANDROID__)
    if (!physical_device_info->maintenance_5_features.maintenance5 ||
            !physical_device_info->maintenance_6_features.maintenance6)
    {
        ERR("maintenance5 and/or maintenance6 not supported by this implementation. This is required for correct operation.\n");
        return E_INVALIDARG;
    }
#endif
'@
        $patched = [regex]::Replace($patched, $maintenancePattern, $maintenanceReplacement.TrimEnd(), 1)
        if ($patched -eq $text -and $text -notmatch '(?s)#if !defined\(__ANDROID__\)\s+if \(!physical_device_info->maintenance_5_features\.maintenance5') {
            throw "Android vkd3d maintenance feature patch did not match $d3d12Device"
        }

        Set-Content -LiteralPath $d3d12Device -Value $patched -NoNewline
    }
    $resource = Join-Path $source 'libs/vkd3d/resource.c'
    if (Test-Path -LiteralPath $resource) {
        $text = Get-Content -LiteralPath $resource -Raw
        if ($text -notmatch '(?s)#if defined\(__ANDROID__\)\s+return S_OK;\s+#endif\s+\s+VkBufferUsageFlags2KHR') {
            $descriptorBufferPattern = '(?s)(HRESULT vkd3d_global_descriptor_buffer_init\(struct vkd3d_global_descriptor_buffer \*global_descriptor_buffer,\s+struct d3d12_device \*device\)\s+\{\s+)'
            $patched = [regex]::Replace($text, $descriptorBufferPattern, {
                param($match)
                $match.Groups[1].Value +
                    "#if defined(__ANDROID__)`r`n    return S_OK;`r`n#endif`r`n"
            }, 1)
            if ($patched -eq $text) {
                throw "Android descriptor buffer compatibility patch did not match $resource"
            }
            Set-Content -LiteralPath $resource -Value $patched -NoNewline
        }
    }
    $meta = Join-Path $source 'libs/vkd3d/meta.c'
    if (Test-Path -LiteralPath $meta) {
        $text = Get-Content -LiteralPath $meta -Raw
        $patched = $text
        if ($patched -notmatch '(?s)vkd3d_dstorage_ops_init\(.*?#if defined\(__ANDROID__\)\s+return S_OK;\s+#endif') {
            $pattern = '(?s)(static HRESULT vkd3d_dstorage_ops_init\(.*?\{\s+)'
            $replacement = '$1#if defined(__ANDROID__)' + "`r`n" +
                '    return S_OK;' + "`r`n" +
                '#endif' + "`r`n`r`n"
            $patched = [regex]::Replace($patched, $pattern, $replacement, 1)
            if ($patched -eq $text) {
                throw "Android DirectStorage compatibility patch did not match $meta"
            }
        }
        if ($patched -ne $text) {
            Set-Content -LiteralPath $meta -Value $patched -NoNewline
        }
    }
}
if ($Target -eq 'dxvk-native') {
    $rasterizerFile = Join-Path $source 'src/d3d11/d3d11_rasterizer.cpp'
    if (-not (Get-Content -LiteralPath $rasterizerFile -Raw).Contains(
        'dstDesc.ForcedSampleCount     = pSrcDesc->ForcedSampleCount;')) {
        $rasterizerPatch = Join-Path $projectRoot 'patches/dxvk-rasterizer-forced-sample-count.patch'
        & git -C $source apply --whitespace=nowarn $rasterizerPatch
        if ($LASTEXITCODE -ne 0) { throw "DXVK rasterizer sample-count patch failed: $rasterizerPatch" }
    }
    foreach ($patchName in @('dxvk-shared-deferred-clear.patch', 'dxvk-android-explicit-flush.patch')) {
        $patch = Join-Path $projectRoot "patches/$patchName"
        & git -C $source apply --reverse --check $patch 2>$null
        if ($LASTEXITCODE -ne 0) {
            & git -C $source apply --whitespace=nowarn $patch
            if ($LASTEXITCODE -ne 0) { throw "DXVK patch failed: $patch" }
        }
    }
    $signaturePatch = Join-Path $projectRoot 'patches/droidvm-minf10-signature.patch'
    $dxbcSource = Join-Path $source 'subprojects/dxbc-spirv'
    & git -C $dxbcSource apply -p5 --reverse --check $signaturePatch 2>$null
    if ($LASTEXITCODE -ne 0) {
        & git -C $dxbcSource apply -p5 --whitespace=nowarn $signaturePatch
        if ($LASTEXITCODE -ne 0) { throw "DXVK shader signature patch failed: $signaturePatch" }
    }

    # Ignore serialized shader IR produced before the stage interface correction.
    $versionTemplate = Join-Path $source 'version.h.in'
    $oldCacheVersion = '"@VCS_TAG@"'
    $newCacheVersion = '"@VCS_TAG@-android-minf10-v1"'
    $versionText = Get-Content -LiteralPath $versionTemplate -Raw
    if ($versionText.Contains($oldCacheVersion)) {
        Set-Content -LiteralPath $versionTemplate -Value ($versionText.Replace($oldCacheVersion, $newCacheVersion)) -Encoding ascii -NoNewline
    } elseif (-not $versionText.Contains($newCacheVersion)) {
        throw 'Unexpected DXVK version template. Check shader-cache invalidation before building.'
    }

    $loaderFile = Join-Path $source 'src/vulkan/vulkan_loader.cpp'
    $text = Get-Content -LiteralPath $loaderFile -Raw
    if ($text -notmatch 'libwindowsvulkan.so') {
        $text = [regex]::Replace($text, '#else\r?\n      "libvulkan\.so",', @'
#elif defined(__ANDROID__)
      "libwindowsvulkan.so",
      "libwindowsvulkan.so",
#else
      "libvulkan.so",
'@.TrimEnd())
        if ($text -notmatch 'libwindowsvulkan.so') { throw "Android Vulkan loader patch did not match $loaderFile" }
        Set-Content -LiteralPath $loaderFile -Value $text -NoNewline
    }
    $touch = Join-Path $tools 'touch.cmd'
    @'
@powershell -NoProfile -ExecutionPolicy Bypass -Command "New-Item -ItemType File -Force -Path '%~1' | Out-Null"
'@ | Set-Content -LiteralPath $touch -Encoding ASCII
    $mesonFile = Join-Path $source 'meson.build'
    $text = Get-Content -LiteralPath $mesonFile -Raw
    if ($text -notmatch "dxvk_so_version = \{\}") {
        $text = $text.Replace("dxbc_spirv = subproject('dxbc-spirv')", @'
if platform == 'android'
  dxvk_so_version = {}
  dxvk_name_prefix = ''
endif

dxbc_spirv = subproject('dxbc-spirv')
'@.TrimEnd())
        Set-Content -LiteralPath $mesonFile -Value $text -NoNewline
    }
}
$build = Join-Path $buildRoot $Target
$options = switch ($Target) {
    'virglrenderer' {
        @('-Dneptune=true', '-Dvenus=true', '-Dvulkan-dload=true', '-Dvulkan-preload=false',
          "-Dplatforms=['egl']", '-Dtests=false',
          '-Dvtest=false', '-Dvideo=false', '-Ddrm-renderers=[]',
          '-Drender-server-mode=thread', '-Drender-server-worker=thread')
    }
    'libepoxy' { @('-Degl=yes', '-Dglx=no', '-Dx11=false', '-Dtests=false', '-Ddocs=false') }
    'vkd3d-proton' { @('-Denable_tests=false', '-Denable_extras=false') }
    'dxvk-native' {
        @('-Denable_d3d8=false', '-Denable_d3d9=false', '-Denable_d3d10=false',
          '-Dnative_headless=true', '-Dnative_sdl2=disabled', '-Dnative_sdl3=disabled',
          '-Dnative_glfw=disabled')
    }
}
$env:PATH = "$tools;$(Split-Path $python);$env:PATH"
$env:GLSLC_PATH = $glslc
$env:PKG_CONFIG_LIBDIR = (Join-Path $prefix 'lib/pkgconfig')
$setup = @('-m', 'mesonbuild.mesonmain', 'setup', $build, $source,
           '--cross-file', $crossFile, '--prefix', $prefix, '--libdir=lib',
           '--buildtype=release', '-Dc_link_args=-Wl,-z,max-page-size=16384 -llog -landroid')
if ($Target -eq 'virglrenderer') {
    $fingerprintScript = Join-Path $projectRoot 'scripts/neptune_checkpoint_fingerprint.py'
    $creationDefine = & $python $fingerprintScript --source $source --libraries (Join-Path $prefix 'lib') `
        --cross-file $crossFile --api $Api
    if ($LASTEXITCODE -ne 0 -or $creationDefine -notmatch '^-DNPT_CREATION_CONTRACT_TAG=0x[0-9a-f]{16}ULL$') {
        throw 'Cannot compute the private Neptune checkpoint compatibility fingerprint.'
    }
    $setup += "-Dc_args=$creationDefine"
}
if (Test-Path -LiteralPath (Join-Path $build 'meson-private/coredata.dat')) { $setup += '--reconfigure' }
& $python @setup @options 2>&1 | Tee-Object -FilePath (Join-Path $buildRoot "$Target-setup.log")
if ($LASTEXITCODE -ne 0) { throw "$Target configure failed; see $buildRoot/$Target-setup.log" }
if (-not $ConfigureOnly) {
    & $python -m mesonbuild.mesonmain compile -C $build -j 6 2>&1 |
        Tee-Object -FilePath (Join-Path $buildRoot "$Target-build.log")
    if ($LASTEXITCODE -ne 0) { throw "$Target compile failed; see $buildRoot/$Target-build.log" }
    if ($Target -eq 'virglrenderer') {
        $rendererConfig = Get-Content -LiteralPath (Join-Path $build 'config.h') -Raw
        foreach ($feature in @('ENABLE_VENUS', 'ENABLE_NEPTUNE', 'ENABLE_VULKAN_DLOAD',
                               'HAVE_EVENTFD_H', 'ENABLE_SAME_PROCESS_RENDER_SERVER')) {
            if ($rendererConfig -notmatch "(?m)^#define $feature 1\s*$") {
                throw "Dual-protocol Android renderer is missing $feature."
            }
        }
        $rendererLibrary = Join-Path $build 'src/libvirglrenderer.so'
        $dynamicInfo = & $llvmReadelf --dynamic $rendererLibrary
        if ($LASTEXITCODE -ne 0) { throw 'Cannot inspect renderer dynamic dependencies.' }
        if ($dynamicInfo -match 'NEEDED.*libvulkan') {
            throw 'Venus must load libwindowsvulkan.so dynamically, not link a system Vulkan loader.'
        }
        $rendererSymbols = & $llvmNm $rendererLibrary
        if ($LASTEXITCODE -ne 0) { throw 'Cannot inspect renderer decoder symbols.' }
        foreach ($entry in @('vkr_get_capset', 'vkr_renderer_submit_cmd', 'npt_renderer_submit_cmd')) {
            if (-not ($rendererSymbols -match "\b$entry\b")) {
                throw "Dual-protocol renderer is missing decoder $entry."
            }
        }
        if ($rendererSymbols -match '\bU\s+vk[A-Z]') {
            throw 'Venus has a direct unresolved Vulkan entry point despite vulkan-dload=true.'
        }
        $installedRenderer = Join-Path $prefix 'lib/libvirglrenderer.so'
        $neptuneBaseline = Join-Path $prefix 'lib/libvirglrenderer-neptune-baseline.so'
        if ((Test-Path -LiteralPath $installedRenderer) -and
            -not (Test-Path -LiteralPath $neptuneBaseline)) {
            Copy-Item -LiteralPath $installedRenderer -Destination $neptuneBaseline
        }
    }
    & $python -m mesonbuild.mesonmain install -C $build --no-rebuild 2>&1 |
        Tee-Object -FilePath (Join-Path $buildRoot "$Target-install.log")
    if ($LASTEXITCODE -ne 0) { throw "$Target install failed" }
    if ($Target -eq 'vkd3d-proton') {
        $d3d12Library = Join-Path $prefix 'lib/libvkd3d-proton-d3d12.so'
        $symbols = & $llvmNm -D $d3d12Library
        if ($LASTEXITCODE -ne 0 -or -not ($symbols -match '\bvkd3d_native_abi_version\b')) {
            throw "vkd3d-proton D3D12 library is missing vkd3d_native_abi_version: $d3d12Library"
        }
    }
    if ($Target -eq 'dxvk-native') {
        foreach ($library in @('libd3d11.so', 'libdxgi.so')) {
            $symbols = & $llvmNm -D (Join-Path $prefix "lib/$library")
            $required = if ($library -eq 'libd3d11.so') {
                @('D3D11CreateDevice', 'dxvk_native_abi_version')
            } else {
                @('CreateDXGIFactory1')
            }
            if ($LASTEXITCODE -ne 0) { throw "Cannot inspect $library exports." }
            foreach ($entry in $required) {
                if (-not ($symbols -match "\b$entry\b")) { throw "$library is missing $entry." }
            }
        }
    }
}
