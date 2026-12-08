set(DISK_THIRD_PARTY "${CMAKE_CURRENT_LIST_DIR}/../third_party")
file(GLOB NTFS_SOURCES "${DISK_THIRD_PARTY}/ntfs-3g/libntfs-3g/*.c")
list(FILTER NTFS_SOURCES EXCLUDE REGEX "/(unix_io|win32_io)\\.c$")
add_library(ntfs_disk STATIC ${NTFS_SOURCES})
set_target_properties(ntfs_disk PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_include_directories(ntfs_disk PRIVATE
    "${CMAKE_CURRENT_LIST_DIR}/ntfs_config"
    "${DISK_THIRD_PARTY}/ntfs-3g/include/ntfs-3g")
target_compile_definitions(ntfs_disk PRIVATE HAVE_CONFIG_H=1 _GNU_SOURCE=1)
add_library(disk_files STATIC "${CMAKE_CURRENT_LIST_DIR}/disk_files.c" "${CMAKE_CURRENT_LIST_DIR}/disk_lock.c"
    "${CMAKE_CURRENT_LIST_DIR}/disk_maintenance.c"
    "${DISK_THIRD_PARTY}/fatfs/ff.c" "${DISK_THIRD_PARTY}/fatfs/ffunicode.c")
set_target_properties(disk_files PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_include_directories(disk_files PUBLIC "${CMAKE_CURRENT_LIST_DIR}")
target_include_directories(disk_files PRIVATE "${DISK_THIRD_PARTY}/fatfs"
    "${DISK_THIRD_PARTY}/ntfs-3g/include" "${CMAKE_CURRENT_LIST_DIR}/ntfs_config")
target_compile_definitions(disk_files PRIVATE HAVE_CONFIG_H=1 _GNU_SOURCE=1)
target_compile_options(disk_files PRIVATE -include "${CMAKE_CURRENT_LIST_DIR}/fatfs_config.h")
target_link_libraries(disk_files PUBLIC ntfs_disk)
