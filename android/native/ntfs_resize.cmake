add_executable(ntfs_resize_tool "${CMAKE_CURRENT_LIST_DIR}/ntfs_resize_tool.c"
    "${DISK_THIRD_PARTY}/ntfs-3g/ntfsprogs/ntfsresize.c"
    "${DISK_THIRD_PARTY}/ntfs-3g/ntfsprogs/utils.c")
set_source_files_properties("${DISK_THIRD_PARTY}/ntfs-3g/ntfsprogs/ntfsresize.c"
    PROPERTIES COMPILE_DEFINITIONS "main=ntfsresize_main")
target_compile_definitions(ntfs_resize_tool PRIVATE WINDOWS_NTFS_RESIZER=1 HAVE_CONFIG_H=1 _GNU_SOURCE=1)
target_include_directories(ntfs_resize_tool PRIVATE "${CMAKE_CURRENT_LIST_DIR}/ntfs_config"
    "${DISK_THIRD_PARTY}/ntfs-3g/include/ntfs-3g")
target_link_libraries(ntfs_resize_tool PRIVATE ntfs_disk)
target_link_options(ntfs_resize_tool PRIVATE -Wl,--wrap=ntfs_mount)
set_target_properties(ntfs_resize_tool PROPERTIES OUTPUT_NAME "libntfsresize.so")
if(ANDROID)
    target_link_options(ntfs_resize_tool PRIVATE -Wl,-z,max-page-size=16384 -Wl,-z,common-page-size=16384)
endif()
