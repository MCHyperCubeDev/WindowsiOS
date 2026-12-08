cmake_minimum_required(VERSION 3.22)
project(WindowsAndroid C ASM)

if(NOT ANDROID OR NOT ANDROID_ABI STREQUAL "arm64-v8a")
    message(FATAL_ERROR "This target requires the Android NDK and arm64-v8a.")
endif()

set(CMAKE_C_STANDARD 11)
include(native/disk_files.cmake)
include(native/ntfs_resize.cmake)
add_library(windowsdisk SHARED native/disk_files_jni.c)
target_link_libraries(windowsdisk PRIVATE disk_files)

# Standalone root-side capability probe. It is deliberately separate from the
# JNI VM library: a Gunyah VM's address-space owner must remain one process.
add_library(gunyah_host STATIC ../host/gunyah.c ../host/gunyah_memory.c)
target_include_directories(gunyah_host PUBLIC ../host)
target_compile_options(gunyah_host PRIVATE -Wall -Wextra -Werror -O2)
add_executable(gunyah_probe native/gunyah_helper.c)
set_target_properties(gunyah_probe PROPERTIES OUTPUT_NAME libgunyah_helper.so)
target_link_libraries(gunyah_probe PRIVATE gunyah_host)
target_compile_options(gunyah_probe PRIVATE -Wall -Wextra -Werror -O2)
target_link_options(gunyah_probe PRIVATE -Wl,-z,max-page-size=16384 -Wl,-z,common-page-size=16384)
add_executable(android_gunyah_test ../tests/test_gunyah.c)
target_link_libraries(android_gunyah_test PRIVATE gunyah_host)
target_compile_options(android_gunyah_test PRIVATE -Wall -Wextra -Werror -UNDEBUG -O2)
add_executable(android_gunyah_memory_test ../tests/test_gunyah_memory.c)
target_link_libraries(android_gunyah_memory_test PRIVATE gunyah_host)
target_compile_options(android_gunyah_memory_test PRIVATE -Wall -Wextra -Werror -UNDEBUG -O2)
add_executable(gunyah_runner native/gunyah_runner.c)
target_link_libraries(gunyah_runner PRIVATE gunyah_host)
target_compile_options(gunyah_runner PRIVATE -Wall -Wextra -Werror -O2 -pthread)
target_link_options(gunyah_runner PRIVATE -pthread -Wl,-z,max-page-size=16384 -Wl,-z,common-page-size=16384)
add_executable(gunyah_launch native/gunyah_launch.c)
target_compile_options(gunyah_launch PRIVATE -Wall -Wextra -Werror -O2)
target_link_options(gunyah_launch PRIVATE -Wl,-z,max-page-size=16384 -Wl,-z,common-page-size=16384)
set_target_properties(gunyah_launch PROPERTIES OUTPUT_NAME libgunyah_launch.so)
add_executable(cpu_affinity_helper native/cpu_affinity_helper.c)
set_target_properties(cpu_affinity_helper PROPERTIES OUTPUT_NAME libcpu_affinity_helper.so)
target_compile_options(cpu_affinity_helper PRIVATE -Wall -Wextra -Werror -O2)
target_link_options(cpu_affinity_helper PRIVATE -Wl,-z,max-page-size=16384 -Wl,-z,common-page-size=16384)
target_link_options(windowsdisk PRIVATE -Wl,-z,max-page-size=16384 -Wl,-z,common-page-size=16384 -Wl,--no-undefined)
set(ROOT "${CMAKE_CURRENT_SOURCE_DIR}/..")
set(ENGINE
    ${ROOT}/core/classify.c
    ${ROOT}/core/operands.c
    ${ROOT}/core/translate.c
    ${ROOT}/core/dispatch.c
    ${ROOT}/core/mmu.c
    ${ROOT}/core/memop.c
    ${ROOT}/core/mem_profile.c
    ${ROOT}/core/exception.c
    ${ROOT}/core/sysreg.c
    ${ROOT}/core/machine.c
    ${ROOT}/core/window.c
    ${ROOT}/host/jit_region.c
    ${ROOT}/host/android_cpu.c
    ${ROOT}/host/disk.c
    native/disk_overlay.c
    native/live_snapshot.c
    native/guest_suspend.c
    native/gpu_trace.c
    ${ROOT}/host/enter.S
)
set(DEVICES
    acpi fb_display fdt fw_cfg gicv3 hda nvme pcie pflash
    pl011 pl031 pl061 timer virtio virtio_blk virtio_input
    virtio_gpu virtio_gpu_backend virtio_net virtio_serial virtio_snd winvirt xhci usb_cdrom
)
foreach(DEVICE IN LISTS DEVICES)
    list(APPEND ENGINE "${ROOT}/devices/${DEVICE}.c")
endforeach()

file(GLOB LIBSLIRP_SOURCES "${CMAKE_CURRENT_SOURCE_DIR}/third_party/libslirp/src/*.c")
add_library(libslirp_android STATIC ${LIBSLIRP_SOURCES})
target_include_directories(libslirp_android PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/glib_compat
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/libslirp/src)
target_compile_definitions(libslirp_android PRIVATE BUILDING_LIBSLIRP G_OS_UNIX=1)
target_compile_options(libslirp_android PRIVATE -Wall -Wextra -Wno-unknown-attributes -Wno-unused-parameter -O2)

add_executable(android_port_forward_test ${ROOT}/tests/test_android_port_forwards.c native/android_net.c)
target_include_directories(android_port_forward_test PRIVATE ${ROOT}/core ${ROOT}/host ${ROOT}/devices native
    third_party/glib_compat third_party/libslirp/src)
target_compile_options(android_port_forward_test PRIVATE -Wall -Wextra -O2 -UNDEBUG -ffixed-x18)
target_link_libraries(android_port_forward_test PRIVATE libslirp_android)

# Checkpoints contain private device layouts and may only resume on the same engine build.
file(GLOB_RECURSE SNAPSHOT_SOURCES CONFIGURE_DEPENDS
    "${ROOT}/core/*.c" "${ROOT}/core/*.h" "${ROOT}/host/*.c" "${ROOT}/host/*.h"
    "${ROOT}/host/*.S" "${ROOT}/devices/*.c" "${ROOT}/devices/*.h" "${CMAKE_CURRENT_SOURCE_DIR}/native/*.c"
    "${CMAKE_CURRENT_SOURCE_DIR}/native/*.h")
set(SNAPSHOT_HASHES "${ANDROID_ABI};${CMAKE_C_COMPILER_VERSION}")
foreach(SOURCE IN LISTS SNAPSHOT_SOURCES)
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${SOURCE}")
    file(SHA256 "${SOURCE}" SOURCE_HASH)
    string(APPEND SNAPSHOT_HASHES "${SOURCE_HASH}")
endforeach()
string(SHA256 SNAPSHOT_BUILD_ID "${SNAPSHOT_HASHES}")
add_library(winvm_core STATIC ${ENGINE})
target_compile_definitions(winvm_core PRIVATE HV_SNAPSHOT_BUILD_ID="${SNAPSHOT_BUILD_ID}")
target_link_libraries(winvm_core PUBLIC z)
set_target_properties(winvm_core PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_include_directories(winvm_core PUBLIC ${ROOT}/core ${ROOT}/host ${ROOT}/devices)
target_include_directories(winvm_core PRIVATE native)
# hv_android_cpu_check already requires LSE; avoid generic atomic dispatch helpers.
target_compile_options(winvm_core PRIVATE -Wall -Wextra -O3 -ffixed-x18 -mbranch-protection=none
    -march=armv8-a+lse -mno-outline-atomics
    -mtune=cortex-x4 -fno-semantic-interposition
    -fomit-frame-pointer -falign-functions=32 -falign-loops=32)
set_target_properties(winvm_core PROPERTIES INTERPROCEDURAL_OPTIMIZATION TRUE)
# The refill and exception preflight thunks leave all guest SIMD registers live.
set_source_files_properties(${ROOT}/core/mmu.c ${ROOT}/core/exception.c ${ROOT}/core/window.c
    PROPERTIES COMPILE_OPTIONS "-mgeneral-regs-only")

add_library(windowsandroid SHARED native/android_vm.c native/android_audio.c native/android_memory.c native/android_net.c native/disk_lock.c native/gpu_present.c native/gpu_buffer.c native/framebuffer.c native/display_sources.c)
add_library(fusiongpu SHARED native/fusion_gpu.c native/gpu_buffer.c native/framebuffer.c)
target_include_directories(fusiongpu PRIVATE ${ROOT}/core ${ROOT}/host ${ROOT}/devices native)
target_link_libraries(fusiongpu PRIVATE android log EGL GLESv3 windowsvulkan)
target_compile_options(fusiongpu PRIVATE -Wall -Wextra -Werror -O2)
target_link_options(fusiongpu PRIVATE -Wl,-z,max-page-size=16384 -Wl,--no-undefined)
target_link_libraries(windowsandroid PRIVATE winvm_core libslirp_android android aaudio log dl EGL GLESv3 windowsvulkan)
target_include_directories(windowsandroid PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/glib_compat
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/libslirp/src)
target_compile_options(windowsandroid PRIVATE -Wall -Wextra -O3 -ffixed-x18
    -march=armv8-a+lse -mno-outline-atomics
    -mtune=cortex-x4 -fno-semantic-interposition
    -fomit-frame-pointer -falign-functions=32 -falign-loops=32)
set_target_properties(windowsandroid PROPERTIES INTERPROCEDURAL_OPTIMIZATION TRUE)
target_link_options(windowsandroid PRIVATE -Wl,-z,max-page-size=16384 -Wl,-z,common-page-size=16384 -Wl,--no-undefined)

add_executable(android_framebuffer_test ${ROOT}/tests/test_framebuffer.c)
target_link_libraries(android_framebuffer_test PRIVATE windowsandroid)
target_include_directories(android_framebuffer_test PRIVATE ${ROOT}/core ${ROOT}/host ${ROOT}/devices native)
target_compile_options(android_framebuffer_test PRIVATE -Wall -Wextra -O3 -mtune=cortex-x4 -UNDEBUG)
target_link_options(android_framebuffer_test PRIVATE -Wl,-z,max-page-size=16384 -Wl,-z,common-page-size=16384)

add_executable(android_core_test ${ROOT}/tests/test_android.c ${ROOT}/tests/test_usb_cdrom.c
    ${ROOT}/tests/test_virtio_gpu.c ${ROOT}/tests/test_input_audio.c ${ROOT}/tests/test_virtio_serial.c ${ROOT}/tests/test_live_snapshot.c)
target_link_libraries(android_core_test PRIVATE windowsandroid)
target_include_directories(android_core_test PRIVATE ${ROOT}/core ${ROOT}/host ${ROOT}/devices)
target_include_directories(android_core_test PRIVATE native)
target_compile_options(android_core_test PRIVATE -Wall -Wextra -O2 -ffixed-x18)
target_link_options(android_core_test PRIVATE -Wl,-z,max-page-size=16384 -Wl,-z,common-page-size=16384)

add_executable(android_venus_probe ${ROOT}/tests/test_android_venus.c ${ROOT}/devices/virtio_gpu_backend.c)
target_include_directories(android_venus_probe PRIVATE ${ROOT}/devices)
target_link_libraries(android_venus_probe PRIVATE dl)
target_compile_options(android_venus_probe PRIVATE -Wall -Wextra -O2)
target_link_options(android_venus_probe PRIVATE -Wl,-z,max-page-size=16384 -Wl,-z,common-page-size=16384)

add_executable(android_neptune_context_test ${ROOT}/tests/test_suspend_process.c)
target_link_libraries(android_neptune_context_test PRIVATE windowsandroid)
target_include_directories(android_neptune_context_test PRIVATE ${ROOT}/core ${ROOT}/host ${ROOT}/devices native)
target_compile_definitions(android_neptune_context_test PRIVATE HV_TEST_NEPTUNE_CONTEXTS=1)
target_compile_options(android_neptune_context_test PRIVATE -Wall -Wextra -O2 -ffixed-x18 -UNDEBUG)
target_link_options(android_neptune_context_test PRIVATE -Wl,-z,max-page-size=16384 -Wl,-z,common-page-size=16384)

add_executable(android_suspend_test ${ROOT}/tests/test_suspend_process.c)
target_link_libraries(android_suspend_test PRIVATE windowsandroid)
target_include_directories(android_suspend_test PRIVATE ${ROOT}/core ${ROOT}/host ${ROOT}/devices native)
target_compile_options(android_suspend_test PRIVATE -Wall -Wextra -O2 -ffixed-x18 -UNDEBUG)
target_link_options(android_suspend_test PRIVATE -Wl,-z,max-page-size=16384 -Wl,-z,common-page-size=16384)

add_executable(android_memory_runs_test ${ROOT}/tests/test_memory_runs.c)
target_link_libraries(android_memory_runs_test PRIVATE windowsandroid)
target_include_directories(android_memory_runs_test PRIVATE ${ROOT}/core ${ROOT}/host ${ROOT}/devices native)
target_compile_options(android_memory_runs_test PRIVATE -Wall -Wextra -O2 -ffixed-x18 -UNDEBUG)
target_link_options(android_memory_runs_test PRIVATE -Wl,-z,max-page-size=16384 -Wl,-z,common-page-size=16384)

add_executable(android_ui_locks_test ${ROOT}/tests/test_android_ui_locks.c native/display_sources.c)
target_link_libraries(android_ui_locks_test PRIVATE winvm_core android log)
target_include_directories(android_ui_locks_test PRIVATE ${ROOT}/core ${ROOT}/host ${ROOT}/devices native)
target_compile_options(android_ui_locks_test PRIVATE -Wall -Wextra -O2 -ffixed-x18 -UNDEBUG -ffunction-sections -fdata-sections)
target_link_options(android_ui_locks_test PRIVATE -Wl,--gc-sections -Wl,-z,max-page-size=16384 -Wl,-z,common-page-size=16384)

add_executable(android_display_sources_test ${ROOT}/tests/test_display_sources.c native/display_sources.c ${ROOT}/devices/fb_display.c native/framebuffer.c)
target_include_directories(android_display_sources_test PRIVATE ${ROOT}/core ${ROOT}/host ${ROOT}/devices native)
target_compile_options(android_display_sources_test PRIVATE -Wall -Wextra -O2 -UNDEBUG -ffunction-sections -fdata-sections)
target_link_options(android_display_sources_test PRIVATE -Wl,--gc-sections -Wl,-z,max-page-size=16384 -Wl,-z,common-page-size=16384)

add_executable(android_nvme_async_test ${ROOT}/tests/test_nvme_async.c)
target_link_libraries(android_nvme_async_test PRIVATE winvm_core)
target_include_directories(android_nvme_async_test PRIVATE ${ROOT}/core ${ROOT}/host ${ROOT}/devices native)
target_compile_options(android_nvme_async_test PRIVATE -Wall -Wextra -O2 -ffixed-x18 -UNDEBUG -ffunction-sections -fdata-sections)
target_link_options(android_nvme_async_test PRIVATE -Wl,--gc-sections -Wl,-z,max-page-size=16384 -Wl,-z,common-page-size=16384)
set_target_properties(android_nvme_async_test PROPERTIES INTERPROCEDURAL_OPTIMIZATION TRUE)

add_executable(android_smp_test ${ROOT}/tests/test_android_smp.c)
target_link_libraries(android_smp_test PRIVATE winvm_core log)
target_compile_options(android_smp_test PRIVATE -Wall -Wextra -O3 -ffixed-x18 -UNDEBUG)
target_link_options(android_smp_test PRIVATE -Wl,-z,max-page-size=16384 -Wl,-z,common-page-size=16384)
set_target_properties(android_smp_test PROPERTIES INTERPROCEDURAL_OPTIMIZATION TRUE)

add_executable(android_mmu_test ${ROOT}/tests/test_mmu.c)
target_link_libraries(android_mmu_test PRIVATE windowsandroid)
target_include_directories(android_mmu_test PRIVATE ${ROOT}/core ${ROOT}/host ${ROOT}/devices)
target_compile_options(android_mmu_test PRIVATE -Wall -Wextra -O2 -ffixed-x18 -UNDEBUG)
target_link_options(android_mmu_test PRIVATE -Wl,-z,max-page-size=16384 -Wl,-z,common-page-size=16384)

add_executable(android_native_mapping_test ${ROOT}/tests/test_native_mapping.c)
target_link_libraries(android_native_mapping_test PRIVATE winvm_core log)
target_compile_options(android_native_mapping_test PRIVATE -Wall -Wextra -O2 -ffixed-x18 -UNDEBUG)
target_link_options(android_native_mapping_test PRIVATE -Wl,-z,max-page-size=16384 -Wl,-z,common-page-size=16384)
set_target_properties(android_native_mapping_test PROPERTIES INTERPROCEDURAL_OPTIMIZATION TRUE)

add_executable(android_group_replay_test ${ROOT}/tests/test_group_replay.c)
target_link_libraries(android_group_replay_test PRIVATE windowsandroid)
target_include_directories(android_group_replay_test PRIVATE ${ROOT}/core ${ROOT}/host ${ROOT}/devices)
target_compile_options(android_group_replay_test PRIVATE -Wall -Wextra -O2 -ffixed-x18 -UNDEBUG)
target_link_options(android_group_replay_test PRIVATE -Wl,-z,max-page-size=16384 -Wl,-z,common-page-size=16384)

add_executable(android_jit_fastpaths_test ${ROOT}/tests/test_jit_fastpaths.c ${ROOT}/host/enter.S)
target_link_libraries(android_jit_fastpaths_test PRIVATE windowsandroid)
target_include_directories(android_jit_fastpaths_test PRIVATE ${ROOT}/core ${ROOT}/host ${ROOT}/devices)
target_compile_options(android_jit_fastpaths_test PRIVATE -Wall -Wextra -O2 -ffixed-x18 -UNDEBUG)
target_link_options(android_jit_fastpaths_test PRIVATE -Wl,-z,max-page-size=16384 -Wl,-z,common-page-size=16384)

add_executable(android_mmu_geometry_test ${ROOT}/tests/test_mmu_geometry.c)
add_executable(android_alignment_test ${ROOT}/tests/test_alignment.c)
add_executable(android_window_refill_test ${ROOT}/tests/test_window_refill.c)
target_link_libraries(android_window_refill_test PRIVATE windowsandroid)
add_executable(android_stash_restore_test ${ROOT}/tests/test_stash_restore.c)
add_executable(android_fill_compaction_test ${ROOT}/tests/test_fill_compaction.c)
target_link_libraries(android_fill_compaction_test PRIVATE windowsandroid)
target_include_directories(android_fill_compaction_test PRIVATE ${ROOT}/core ${ROOT}/host ${ROOT}/devices native)
target_compile_options(android_fill_compaction_test PRIVATE -Wall -Wextra -O2 -ffixed-x18 -UNDEBUG)
target_link_options(android_fill_compaction_test PRIVATE -Wl,-z,max-page-size=16384 -Wl,-z,common-page-size=16384)
target_link_libraries(android_stash_restore_test PRIVATE windowsandroid)
target_include_directories(android_stash_restore_test PRIVATE ${ROOT}/core ${ROOT}/host ${ROOT}/devices native)
target_compile_options(android_stash_restore_test PRIVATE -Wall -Wextra -O2 -ffixed-x18 -UNDEBUG)
target_link_options(android_stash_restore_test PRIVATE -Wl,-z,max-page-size=16384 -Wl,-z,common-page-size=16384)
target_include_directories(android_window_refill_test PRIVATE ${ROOT}/core ${ROOT}/host ${ROOT}/devices native)
target_compile_options(android_window_refill_test PRIVATE -Wall -Wextra -O2 -ffixed-x18 -UNDEBUG)
target_link_options(android_window_refill_test PRIVATE -Wl,-z,max-page-size=16384 -Wl,-z,common-page-size=16384)
target_link_libraries(android_alignment_test PRIVATE windowsandroid)
target_include_directories(android_alignment_test PRIVATE ${ROOT}/core ${ROOT}/host ${ROOT}/devices native)
target_compile_options(android_alignment_test PRIVATE -Wall -Wextra -O2 -ffixed-x18 -UNDEBUG)
target_link_options(android_alignment_test PRIVATE -Wl,-z,max-page-size=16384 -Wl,-z,common-page-size=16384)
target_link_libraries(android_mmu_geometry_test PRIVATE winvm_core log)
target_compile_options(android_mmu_geometry_test PRIVATE -Wall -Wextra -O2 -ffixed-x18 -UNDEBUG)
target_link_options(android_mmu_geometry_test PRIVATE -Wl,-z,max-page-size=16384 -Wl,-z,common-page-size=16384)
set_target_properties(android_mmu_geometry_test PROPERTIES INTERPROCEDURAL_OPTIMIZATION TRUE)

add_executable(android_jit_profile_test ${ROOT}/tests/test_jit_profile.c)
target_include_directories(android_jit_profile_test PRIVATE ${ROOT}/core)
target_compile_options(android_jit_profile_test PRIVATE -Wall -Wextra -O2 -UNDEBUG)
target_link_options(android_jit_profile_test PRIVATE -Wl,-z,max-page-size=16384 -Wl,-z,common-page-size=16384)

add_executable(android_memory_profile_test ${ROOT}/tests/test_memory_profile.c)
target_link_libraries(android_memory_profile_test PRIVATE winvm_core log)
target_compile_options(android_memory_profile_test PRIVATE -Wall -Wextra -O2 -ffixed-x18 -UNDEBUG)
target_link_options(android_memory_profile_test PRIVATE -Wl,-z,max-page-size=16384 -Wl,-z,common-page-size=16384)
set_target_properties(android_memory_profile_test PROPERTIES INTERPROCEDURAL_OPTIMIZATION TRUE)

add_executable(android_gpu_test ${ROOT}/tests/test_android_gpu.c)
target_link_libraries(android_gpu_test PRIVATE dl)
target_compile_options(android_gpu_test PRIVATE -Wall -Wextra -O2)
target_link_options(android_gpu_test PRIVATE -Wl,-z,max-page-size=16384 -Wl,-z,common-page-size=16384)
set(VIRGL_INCLUDE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../.cache/android/downloads/utm-virglrenderer/src")
if(EXISTS "${VIRGL_INCLUDE_DIR}/virglrenderer.h")
    target_compile_definitions(android_gpu_test PRIVATE WINDOWS_ANDROID_HAS_VIRGL_HEADERS=1)
    target_include_directories(android_gpu_test PRIVATE
        "${VIRGL_INCLUDE_DIR}"
        "${CMAKE_CURRENT_SOURCE_DIR}/../.cache/android/gpu-build/virglrenderer/src"
        "${VIRGL_INCLUDE_DIR}/drm"
        "${VIRGL_INCLUDE_DIR}/neptune")
endif()
set(VKD3D_INCLUDE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../.cache/android/gpu-install/include/vkd3d-proton")
if(EXISTS "${VKD3D_INCLUDE_DIR}/vkd3d_d3d12.h")
    target_compile_definitions(android_gpu_test PRIVATE WINDOWS_ANDROID_HAS_VKD3D_HEADERS=1)
    target_include_directories(android_gpu_test PRIVATE "${VKD3D_INCLUDE_DIR}")
endif()
set(DXVK_INCLUDE_DIR "${ROOT}/.cache/android/downloads/dxvk-native/include/native")
if(EXISTS "${DXVK_INCLUDE_DIR}/directx/d3d11.h")
    target_sources(android_gpu_test PRIVATE ${ROOT}/tests/test_android_dx11.c)
    target_compile_definitions(android_gpu_test PRIVATE WINDOWS_ANDROID_HAS_DXVK_HEADERS=1)
    target_include_directories(android_gpu_test PRIVATE
        "${DXVK_INCLUDE_DIR}/windows" "${DXVK_INCLUDE_DIR}/directx"
        "${ROOT}/.cache/android/downloads/dxvk-native/subprojects/directx-native/include")
endif()

add_executable(android_vulkan_probe ${ROOT}/tests/android_vulkan_probe.c)
target_link_libraries(android_vulkan_probe PRIVATE dl)
target_include_directories(android_vulkan_probe PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/../.cache/android/downloads/vkd3d-proton/khronos/Vulkan-Headers/include")
target_compile_options(android_vulkan_probe PRIVATE -Wall -Wextra -O2)
target_link_options(android_vulkan_probe PRIVATE -Wl,-z,max-page-size=16384 -Wl,-z,common-page-size=16384)

add_library(windowsvulkan SHARED native/android_vulkan.c)
target_include_directories(windowsvulkan PRIVATE
    "${ROOT}/.cache/android/downloads/vkd3d-proton/khronos/Vulkan-Headers/include"
    "${ROOT}/.cache/android/downloads/libadrenotools/include")
target_link_libraries(windowsvulkan PRIVATE dl)
target_compile_options(windowsvulkan PRIVATE -Wall -Wextra -O2)
target_link_options(windowsvulkan PRIVATE -Wl,-z,max-page-size=16384 -Wl,-z,common-page-size=16384)
