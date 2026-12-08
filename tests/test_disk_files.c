#include "disk_files.h"
#include "disk_lock.h"
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int found, total;

static int find_entry(void *context, const char *name, int directory, int64_t size) {
    (void)directory; (void)size;
    total++;
    if (context && !strcmp(name, context)) found++;
    assert(strstr(name, ".windowsios-") == NULL);
    return 0;
}

static int cancel_transfer(void *context, int64_t done) {
    (void)context;
    return done >= (1 << 20);
}

static uint64_t checksum(const char *path) {
    int descriptor = open(path, O_RDONLY);
    assert(descriptor >= 0);
    unsigned char buffer[65536];
    uint64_t hash = 1469598103934665603ULL;
    ssize_t count;
    while ((count = read(descriptor, buffer, sizeof buffer)) > 0)
        for (ssize_t index = 0; index < count; index++) hash = (hash ^ buffer[index]) * 1099511628211ULL;
    assert(count == 0);
    close(descriptor);
    return hash;
}

int main(int argc, char **argv) {
    assert(argc == 3);
    struct stat source;
    assert(!stat(argv[1], &source));
    int input = open(argv[1], O_RDONLY);
    int output = open(argv[2], O_RDWR | O_CREAT | O_TRUNC, 0600);
    assert(input >= 0 && output >= 0);
    const int64_t prefix = 4096;
    unsigned char buffer[65536];
    memset(buffer, 0xa5, (size_t)prefix);
    assert(write(output, buffer, (size_t)prefix) == prefix);
    ssize_t count;
    while ((count = read(input, buffer, sizeof buffer)) > 0) assert(write(output, buffer, (size_t)count) == count);
    assert(count == 0);
    close(input);
    memset(buffer, 0x5a, (size_t)prefix);
    assert(write(output, buffer, (size_t)prefix) == prefix);
    close(output);
    uint64_t original = checksum(argv[2]);
    DiskFiles *disk = disk_files_open(argv[2], 0, NULL);
    assert(disk);
    assert(disk_lock_acquire(argv[2]) < 0 && (errno == EWOULDBLOCK || errno == EAGAIN));
    assert(!disk_files_select(disk, prefix, source.st_size));
    assert(!disk_files_list(disk, "/", find_entry, NULL));
    assert(disk_files_mkdir(disk, "/forbidden") < 0 && errno == EROFS);
    assert(disk_files_delete(disk, "/forbidden") < 0 && errno == EROFS);
    assert(disk_files_import(disk, "/forbidden", -1, NULL, NULL) < 0 && errno == EROFS);
    assert(disk_files_list(disk, "/../", find_entry, NULL) < 0 && errno == EINVAL);
    assert(!disk_files_close(disk));
    assert(original == checksum(argv[2]));

    char payload_path[4096], exported_path[4096];
    snprintf(payload_path, sizeof payload_path, "%s.payload", argv[2]);
    snprintf(exported_path, sizeof exported_path, "%s.export", argv[2]);
    output = open(payload_path, O_RDWR | O_CREAT | O_TRUNC, 0600);
    assert(output >= 0);
    for (size_t index = 0; index < sizeof buffer; index++) buffer[index] = (unsigned char)(index * 31 + index / 256);
    for (int index = 0; index < 48; index++) assert(write(output, buffer, sizeof buffer) == sizeof buffer);
    assert(write(output, buffer, 19) == 19);
    close(output);

    disk = disk_files_open(argv[2], 1, argv[2]);
    assert(!disk && errno == EPERM);
    disk = disk_files_open(argv[2], 0, argv[2]);
    assert(disk && !disk_files_close(disk));
    disk = disk_files_open(argv[2], 1, NULL);
    assert(disk && !disk_files_select(disk, prefix, source.st_size));
    assert(!disk_files_mkdir(disk, "/测试😀"));
    input = open(payload_path, O_RDONLY);
    assert(!disk_files_import(disk, "/测试😀/驱动.bin", input, NULL, NULL));
    close(input);
    input = open(payload_path, O_RDONLY);
    assert(disk_files_import(disk, "/测试😀/驱动.bin", input, NULL, NULL) < 0 && errno == EEXIST);
    close(input);
    found = total = 0;
    assert(!disk_files_list(disk, "/测试😀", find_entry, "驱动.bin") && found == 1 && total == 1);
    output = open(exported_path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    assert(!disk_files_export(disk, "/测试😀/驱动.bin", output, NULL, NULL));
    close(output);
    assert(checksum(payload_path) == checksum(exported_path));
    assert(disk_files_delete(disk, "/测试😀") < 0);
    assert(!disk_files_rename(disk, "/测试😀/驱动.bin", "/测试😀/重命名.bin"));
    assert(!disk_files_rename(disk, "/测试😀", "/新目录"));
    found = total = 0;
    assert(!disk_files_list(disk, "/新目录", find_entry, "重命名.bin") && found == 1);
    input = open(payload_path, O_RDONLY);
    assert(disk_files_import(disk, "/新目录/取消.bin", input, cancel_transfer, NULL) < 0 && errno == ECANCELED);
    close(input);
    found = total = 0;
    assert(!disk_files_list(disk, "/新目录", find_entry, "取消.bin") && found == 0 && total == 1);
    assert(!disk_files_delete(disk, "/新目录/重命名.bin"));
    assert(!disk_files_delete(disk, "/新目录"));
    input = open(payload_path, O_RDONLY);
    assert(lseek(input, 0, SEEK_END) > 0);
    assert(!disk_files_import(disk, "/empty", input, NULL, NULL));
    close(input);
    assert(!disk_files_close(disk));
    disk = disk_files_open(argv[2], 0, NULL);
    assert(disk && !disk_files_select(disk, prefix, source.st_size));
    found = 0;
    assert(!disk_files_list(disk, "/", find_entry, "empty") && found == 1);
    assert(!disk_files_close(disk));
    input = open(argv[2], O_RDONLY);
    assert(pread(input, buffer, (size_t)prefix, 0) == prefix);
    for (int index = 0; index < prefix; index++) assert(buffer[index] == 0xa5);
    assert(pread(input, buffer, (size_t)prefix, prefix + source.st_size) == prefix);
    for (int index = 0; index < prefix; index++) assert(buffer[index] == 0x5a);
    close(input);
    puts("PASS: read-only checksum, lock exclusion, bounded partition IO, Unicode, import/export, rename, delete, cancellation and remount");
    return 0;
}
