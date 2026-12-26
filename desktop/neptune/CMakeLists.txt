cmake_minimum_required(VERSION 3.22)
project(WindowsiOSNeptune C)
if(NOT WIN32 OR NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
    message(FATAL_ERROR "The Neptune desktop backend requires Windows x64.")
endif()
set(CMAKE_C_STANDARD 11)
set(NEPTUNE_SOURCE_ROOT "" CACHE PATH "Existing UTM virglrenderer checkout")
if(NOT EXISTS "${NEPTUNE_SOURCE_ROOT}/src/neptune/npt_renderer.c")
    message(FATAL_ERROR "Set NEPTUNE_SOURCE_ROOT to the UTM virglrenderer checkout.")
endif()
find_package(Python3 REQUIRED COMPONENTS Interpreter)
set(SRC "${NEPTUNE_SOURCE_ROOT}/src")
set(STAGED "${CMAKE_CURRENT_BINARY_DIR}/neptune")
file(MAKE_DIRECTORY "${STAGED}")
file(GLOB NPT_INPUTS CONFIGURE_DEPENDS "${SRC}/neptune/*.h" "${SRC}/neptune/*.c")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/stage_win32.py" ${NPT_INPUTS})
execute_process(COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/stage_win32.py" "${SRC}/neptune" "${STAGED}"
    COMMAND_ERROR_IS_FATAL ANY)
file(READ "${SRC}/drm/drm-uapi/virtgpu_drm.h" VIRTGPU_HEADER)
string(REGEX MATCH "#define VIRTGPU_DRM_CAPSET_NEPTUNE[ \t]+([0-9]+)" CAPSET_MATCH "${VIRTGPU_HEADER}")
set(VIRTGPU_DRM_CAPSET_NEPTUNE "${CMAKE_MATCH_1}")
configure_file(config.h.in config.h @ONLY)
file(READ "${NEPTUNE_SOURCE_ROOT}/meson.build" MESON_PROJECT)
string(REGEX MATCH "version:[ \t]*'([0-9]+)\\.([0-9]+)\\.([0-9]+)'" VERSION_MATCH "${MESON_PROJECT}")
set(VIRGL_MAJOR_VERSION "${CMAKE_MATCH_1}")
set(VIRGL_MINOR_VERSION "${CMAKE_MATCH_2}")
set(VIRGL_MICRO_VERSION "${CMAKE_MATCH_3}")
configure_file("${SRC}/virgl-version.h.meson" virgl-version.h @ONLY)
set(NPT_NAMES common context creation cs feedback event heap12 profile
    overrides_d3d11_fence overrides_d3d11_query overrides_d3d12_device
    overrides_d3d12_fence overrides_d3d12_pipeline overrides_shared_handle
    overrides_toplevel queue renderer resource ring shared dispatch)
list(REMOVE_ITEM NPT_NAMES shared)
set(SOURCES npt_desktop.c npt_library_win32.c npt_platform_win32.c npt_shared_win32.c "${SRC}/mman_win32.c" "${SRC}/virgl_util.c")
foreach(NAME IN LISTS NPT_NAMES)
    list(APPEND SOURCES "${STAGED}/npt_${NAME}.c")
endforeach()
foreach(NAME bitscan hash_table os_file os_misc ralloc u_cpu_detect u_debug u_math)
    list(APPEND SOURCES "${SRC}/mesa/util/${NAME}.c")
endforeach()
add_library(windowsios_neptune SHARED ${SOURCES})
set_target_properties(windowsios_neptune PROPERTIES PREFIX "" WINDOWS_EXPORT_ALL_SYMBOLS ON)
target_include_directories(windowsios_neptune PUBLIC
    "${CMAKE_CURRENT_BINARY_DIR}" "${CMAKE_CURRENT_SOURCE_DIR}" "${STAGED}"
    "${SRC}" "${SRC}/neptune" "${SRC}/mesa" "${SRC}/mesa/compat"
    "${SRC}/mesa/pipe" "${SRC}/mesa/util" "${SRC}/gallium/include" "${SRC}/gallium/auxiliary"
    "${NEPTUNE_SOURCE_ROOT}/subprojects/directx-native/include")
target_compile_definitions(windowsios_neptune PRIVATE
    HAVE_CONFIG_H=1 _WIN32_WINNT=0x0A00 WIN32_LEAN_AND_MEAN NOMINMAX
    _FILE_OFFSET_BITS=64 UTIL_ARCH_LITTLE_ENDIAN=1 UTIL_ARCH_BIG_ENDIAN=0)
target_compile_options(windowsios_neptune PRIVATE -Wall -Wextra -Werror=implicit-function-declaration
    -Wno-unused-parameter -Wno-cast-function-type -O2 -include "${CMAKE_CURRENT_SOURCE_DIR}/npt_platform_win32.h")
target_link_libraries(windowsios_neptune PUBLIC winpthread psapi)
add_executable(windowsios_neptune_test "../tests/native/test_neptune_renderer.c")
target_compile_options(windowsios_neptune_test PRIVATE -Wall -Wextra -Wno-unused-parameter -O2 -UNDEBUG
    -include "${CMAKE_CURRENT_SOURCE_DIR}/npt_platform_win32.h")
target_compile_definitions(windowsios_neptune_test PRIVATE UTIL_ARCH_LITTLE_ENDIAN=1 UTIL_ARCH_BIG_ENDIAN=0)
target_link_libraries(windowsios_neptune_test PRIVATE windowsios_neptune)
enable_testing()
add_test(NAME native_neptune_renderer COMMAND windowsios_neptune_test)
set_tests_properties(native_neptune_renderer PROPERTIES TIMEOUT 30)

add_executable(windowsios_checkpoint_test
    "../../tests/test_android_neptune_d3d11_checkpoint.c"
    "${STAGED}/npt_creation.c" "${SRC}/mesa/util/hash_table.c"
    "${SRC}/mesa/util/ralloc.c" "${SRC}/mesa/util/u_debug.c")
get_target_property(NPT_INCLUDES windowsios_neptune INCLUDE_DIRECTORIES)
target_include_directories(windowsios_checkpoint_test PRIVATE ${NPT_INCLUDES}
    "${CMAKE_CURRENT_SOURCE_DIR}/../../build/android/neptune-d3d11-checkpoint")
target_compile_definitions(windowsios_checkpoint_test PRIVATE
    HAVE_CONFIG_H=1 _WIN32_WINNT=0x0A00 WIN32_LEAN_AND_MEAN NOMINMAX
    _FILE_OFFSET_BITS=64 UTIL_ARCH_LITTLE_ENDIAN=1 UTIL_ARCH_BIG_ENDIAN=0)
target_compile_options(windowsios_checkpoint_test PRIVATE
    -Wall -Wextra -Wno-unused-parameter -Wno-cast-function-type
    -Werror=implicit-function-declaration -Werror=incompatible-pointer-types
    -ffunction-sections -fdata-sections -O1 -UNDEBUG
    -include "${CMAKE_CURRENT_SOURCE_DIR}/npt_platform_win32.h")
target_link_options(windowsios_checkpoint_test PRIVATE -Wl,--gc-sections)
target_link_libraries(windowsios_checkpoint_test PRIVATE windowsios_neptune winpthread psapi)
add_executable(windowsios_checkpoint_wire_test "../tests/native/test_neptune_checkpoint_wire.c")
target_compile_options(windowsios_checkpoint_wire_test PRIVATE
    -Wall -Wextra -Wno-unused-parameter -O2 -UNDEBUG
    -Werror=implicit-function-declaration -Werror=incompatible-pointer-types
    -include "${CMAKE_CURRENT_SOURCE_DIR}/npt_platform_win32.h")
target_compile_definitions(windowsios_checkpoint_wire_test PRIVATE
    UTIL_ARCH_LITTLE_ENDIAN=1 UTIL_ARCH_BIG_ENDIAN=0)
target_link_libraries(windowsios_checkpoint_wire_test PRIVATE windowsios_neptune)
