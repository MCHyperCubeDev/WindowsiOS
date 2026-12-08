#include "config.h"
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#include "device.h"
#include "logfile.h"

static int64_t slice_offset, slice_length;
static int read_only;

struct Slice {
    int descriptor;
    int64_t position;
};

static int slice_open(struct ntfs_device *device, int flags) {
    struct Slice *slice = calloc(1, sizeof *slice);
    if (!slice) return -1;
    slice->descriptor = open(device->d_name, (read_only ? O_RDONLY : flags) | O_CLOEXEC);
    struct stat status;
    if (slice->descriptor < 0 || fstat(slice->descriptor, &status) ||
        !S_ISREG(status.st_mode) || slice_offset > status.st_size ||
        slice_length > status.st_size - slice_offset) {
        if (slice->descriptor >= 0) close(slice->descriptor);
        free(slice);
        errno = EINVAL;
        return -1;
    }
    device->d_private = slice;
    NDevSetOpen(device);
    if (read_only) NDevSetReadOnly(device);
    return 0;
}

static int slice_close(struct ntfs_device *device) {
    struct Slice *slice = device->d_private;
    int result = close(slice->descriptor);
    free(slice);
    device->d_private = NULL;
    NDevClearOpen(device);
    return result;
}

static s64 slice_seek(struct ntfs_device *device, s64 offset, int origin) {
    struct Slice *slice = device->d_private;
    s64 base = origin == SEEK_SET ? 0 : origin == SEEK_CUR ? slice->position :
        origin == SEEK_END ? slice_length : -1;
    if (base < 0 || offset < -base || offset > INT64_MAX - base) { errno = EINVAL; return -1; }
    return slice->position = base + offset;
}

static s64 slice_pread(struct ntfs_device *device, void *buffer, s64 count, s64 offset) {
    struct Slice *slice = device->d_private;
    if (offset < 0 || count < 0 || offset > slice_length || count > slice_length - offset) { errno = EIO; return -1; }
    return pread(slice->descriptor, buffer, (size_t)count, slice_offset + offset);
}

static s64 slice_pwrite(struct ntfs_device *device, const void *buffer, s64 count, s64 offset) {
    struct Slice *slice = device->d_private;
    if (read_only) { errno = EROFS; return -1; }
    if (offset < 0 || count < 0 || offset > slice_length || count > slice_length - offset) { errno = EIO; return -1; }
    return pwrite(slice->descriptor, buffer, (size_t)count, slice_offset + offset);
}

static s64 slice_read(struct ntfs_device *device, void *buffer, s64 count) {
    struct Slice *slice = device->d_private;
    s64 result = slice_pread(device, buffer, count, slice->position);
    if (result > 0) slice->position += result;
    return result;
}

static s64 slice_write(struct ntfs_device *device, const void *buffer, s64 count) {
    struct Slice *slice = device->d_private;
    s64 result = slice_pwrite(device, buffer, count, slice->position);
    if (result > 0) slice->position += result;
    return result;
}

static int slice_sync(struct ntfs_device *device) {
    return read_only ? 0 : fsync(((struct Slice *)device->d_private)->descriptor);
}

static int slice_stat(struct ntfs_device *device, struct stat *status) {
    if (fstat(((struct Slice *)device->d_private)->descriptor, status)) return -1;
    status->st_size = slice_length;
    return 0;
}

static int slice_ioctl(struct ntfs_device *device, unsigned long request, void *argument) {
    (void)device; (void)request; (void)argument;
    errno = ENOTTY;
    return -1;
}

struct ntfs_device_operations ntfs_device_unix_io_ops = {
    slice_open, slice_close, slice_seek, slice_read, slice_write,
    slice_pread, slice_pwrite, slice_sync, slice_stat, slice_ioctl
};

ntfs_volume *__wrap_ntfs_mount(const char *name, ntfs_mount_flags flags) {
    struct ntfs_device *device = ntfs_device_alloc(name, 0, &ntfs_device_unix_io_ops, NULL);
    if (!device) return NULL;
    ntfs_volume *volume = ntfs_device_mount(device, flags);
    if (!volume) { int error = errno; ntfs_device_free(device); errno = error; return NULL; }
    int safe = !(volume->flags & VOLUME_IS_DIRTY) && !ntfs_volume_check_hiberfile(volume, 1);
    ntfs_inode *inode = safe ? ntfs_inode_open(volume, FILE_LogFile) : NULL;
    ntfs_attr *attribute = inode ? ntfs_attr_open(inode, AT_DATA, AT_UNNAMED, 0) : NULL;
    RESTART_PAGE_HEADER *restart = NULL;
    safe = attribute && ntfs_check_logfile(attribute, &restart) && ntfs_is_logfile_clean(attribute, restart) &&
        !(restart && restart->major_ver == const_cpu_to_le16(2) && restart->minor_ver == 0);
    free(restart);
    if (attribute) ntfs_attr_close(attribute);
    if (inode && ntfs_inode_close(inode)) safe = 0;
    if (!safe) {
        ntfs_umount(volume, FALSE);
        errno = EUCLEAN;
        fprintf(stderr, "Unsafe NTFS state: finish Windows shutdown and chkdsk before resizing.\n");
        return NULL;
    }
    return volume;
}

int ntfsresize_main(int argc, char **argv);

static int64_t number(const char *text) {
    char *end;
    errno = 0;
    int64_t value = strtoll(text, &end, 10);
    if (errno || end == text || *end || value < 0) return -1;
    return value;
}

int main(int argc, char **argv) {
    if (argc != 7) return 2;
    if (strcmp(argv[5], "check") && strcmp(argv[5], "resize")) return 2;
    slice_offset = number(argv[2]);
    slice_length = number(argv[3]);
    int64_t target = number(argv[4]);
    read_only = !strcmp(argv[5], "check");
    int64_t lock = number(argv[6]);
    if (slice_offset < 0 || slice_length < 512 || target < (1 << 20) || target > slice_length ||
        lock < 0 || lock > INT32_MAX || flock((int)lock, LOCK_EX | LOCK_NB)) return 2;
    char lock_path[4096];
    if (snprintf(lock_path, sizeof lock_path, "%s.lock", argv[1]) >= (int)sizeof lock_path) return 2;
    struct stat held, expected;
    if (fstat((int)lock, &held) || stat(lock_path, &expected) ||
        held.st_ino != expected.st_ino || held.st_dev != expected.st_dev) return 2;
    char *arguments[] = {"ntfsresize", "--no-progress-bar", "--size", argv[4], argv[1], NULL, NULL};
    int argument_count = 5;
    if (read_only) { arguments[5] = "--no-action"; argument_count++; }
    return ntfsresize_main(argument_count, arguments);
}
