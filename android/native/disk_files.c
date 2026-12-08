#include "disk_files.h"
#include "disk_lock.h"
#include "fatfs_config.h"
#include "ff.h"
#include "diskio.h"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include "ntfs-3g/device.h"
#include "ntfs-3g/dir.h"
#include "ntfs-3g/unistr.h"

struct DiskFiles {
    int descriptor, lock, writable;
    int64_t image_size, offset, length, position;
    unsigned sector_size;
    ntfs_volume *ntfs;
    FATFS fat;
    int fat_mounted;
};

static DiskFiles *fat_disk;

static int fail(int error) {
    errno = error;
    return -1;
}

static int fat_result(FRESULT result) {
    switch (result) {
        case FR_OK: return 0;
        case FR_NO_FILE: case FR_NO_PATH: return fail(ENOENT);
        case FR_EXIST: return fail(EEXIST);
        case FR_DENIED: return fail(EACCES);
        case FR_WRITE_PROTECTED: return fail(EROFS);
        case FR_INVALID_NAME: return fail(EINVAL);
        case FR_NO_FILESYSTEM: return fail(ENOTSUP);
        case FR_NOT_ENOUGH_CORE: return fail(ENOMEM);
        default: return fail(EIO);
    }
}

static int valid_path(const char *path, int root_allowed) {
    if (!path || *path != '/' || strlen(path) >= 4096) return fail(EINVAL);
    if (!path[1]) return root_allowed ? 0 : fail(EINVAL);
    for (const char *part = path + 1; *part;) {
        const char *end = strchr(part, '/');
        size_t length = end ? (size_t)(end - part) : strlen(part);
        if (!length || (length == 1 && part[0] == '.') ||
            (length == 2 && !memcmp(part, "..", 2))) return fail(EINVAL);
        for (size_t index = 0; index < length; index++)
            if ((unsigned char)part[index] < 32 || strchr("\\:*?\"<>|", part[index]))
                return fail(EINVAL);
        if (!end) break;
        part = end + 1;
        if (!*part) return fail(EINVAL);
    }
    return 0;
}

static s64 image_io(DiskFiles *disk, void *buffer, s64 count, s64 offset, int writing) {
    if (offset < 0 || count < 0 || offset > disk->length || count > disk->length - offset)
        return fail(EIO);
    if (writing && !disk->writable) return fail(EROFS);
    s64 done = 0;
    while (done < count) {
        ssize_t result = writing ?
            pwrite(disk->descriptor, (char *)buffer + done, (size_t)(count - done), disk->offset + offset + done) :
            pread(disk->descriptor, (char *)buffer + done, (size_t)(count - done), disk->offset + offset + done);
        if (result < 0 && errno == EINTR) continue;
        if (result <= 0) return result < 0 ? -1 : fail(EIO);
        done += result;
    }
    return done;
}

static int ntfs_open_device(struct ntfs_device *device, int flags) {
    DiskFiles *disk = device->d_private;
    if ((flags & O_ACCMODE) != O_RDONLY && !disk->writable) return fail(EROFS);
    NDevSetOpen(device);
    if (!disk->writable) NDevSetReadOnly(device);
    return 0;
}

static int ntfs_close_device(struct ntfs_device *device) {
    NDevClearOpen(device);
    return 0;
}

static s64 ntfs_seek_device(struct ntfs_device *device, s64 offset, int origin) {
    DiskFiles *disk = device->d_private;
    s64 base = origin == SEEK_SET ? 0 : origin == SEEK_CUR ? disk->position :
        origin == SEEK_END ? disk->length : -1;
    if (base < 0 || offset < -base || offset > INT64_MAX - base) return fail(EINVAL);
    disk->position = base + offset;
    return disk->position;
}

static s64 ntfs_pread_device(struct ntfs_device *device, void *buffer, s64 count, s64 offset) {
    return image_io(device->d_private, buffer, count, offset, 0);
}

static s64 ntfs_pwrite_device(struct ntfs_device *device, const void *buffer, s64 count, s64 offset) {
    return image_io(device->d_private, (void *)buffer, count, offset, 1);
}

static s64 ntfs_read_device(struct ntfs_device *device, void *buffer, s64 count) {
    DiskFiles *disk = device->d_private;
    s64 result = ntfs_pread_device(device, buffer, count, disk->position);
    if (result > 0) disk->position += result;
    return result;
}

static s64 ntfs_write_device(struct ntfs_device *device, const void *buffer, s64 count) {
    DiskFiles *disk = device->d_private;
    s64 result = ntfs_pwrite_device(device, buffer, count, disk->position);
    if (result > 0) disk->position += result;
    return result;
}

static int ntfs_sync_device(struct ntfs_device *device) {
    DiskFiles *disk = device->d_private;
    return disk->writable ? fsync(disk->descriptor) : 0;
}

static int ntfs_stat_device(struct ntfs_device *device, struct stat *status) {
    DiskFiles *disk = device->d_private;
    if (fstat(disk->descriptor, status)) return -1;
    status->st_size = disk->length;
    return 0;
}

static int ntfs_ioctl_device(struct ntfs_device *device, unsigned long request, void *argument) {
    (void)device; (void)request; (void)argument;
    return fail(ENOTTY);
}

static struct ntfs_device_operations ntfs_operations = {
    ntfs_open_device, ntfs_close_device, ntfs_seek_device, ntfs_read_device,
    ntfs_write_device, ntfs_pread_device, ntfs_pwrite_device, ntfs_sync_device,
    ntfs_stat_device, ntfs_ioctl_device
};

DSTATUS disk_initialize(BYTE drive) { return disk_status(drive); }
DSTATUS disk_status(BYTE drive) {
    if (drive || !fat_disk) return STA_NOINIT;
    return fat_disk->writable ? 0 : STA_PROTECT;
}
DRESULT disk_read(BYTE drive, BYTE *buffer, LBA_t sector, UINT count) {
    if (drive || !fat_disk || sector > INT64_MAX / fat_disk->sector_size) return RES_PARERR;
    return image_io(fat_disk, buffer, (s64)count * fat_disk->sector_size,
        (s64)sector * fat_disk->sector_size, 0) < 0 ? RES_ERROR : RES_OK;
}
DRESULT disk_write(BYTE drive, const BYTE *buffer, LBA_t sector, UINT count) {
    if (drive || !fat_disk || sector > INT64_MAX / fat_disk->sector_size) return RES_PARERR;
    if (!fat_disk->writable) return RES_WRPRT;
    return image_io(fat_disk, (void *)buffer, (s64)count * fat_disk->sector_size,
        (s64)sector * fat_disk->sector_size, 1) < 0 ? RES_ERROR : RES_OK;
}
DRESULT disk_ioctl(BYTE drive, BYTE command, void *buffer) {
    if (drive || !fat_disk) return RES_NOTRDY;
    switch (command) {
        case CTRL_SYNC: return fsync(fat_disk->descriptor) ? RES_ERROR : RES_OK;
        case GET_SECTOR_SIZE: *(WORD *)buffer = (WORD)fat_disk->sector_size; return RES_OK;
        case GET_SECTOR_COUNT: *(LBA_t *)buffer = fat_disk->length / fat_disk->sector_size; return RES_OK;
        case GET_BLOCK_SIZE: *(DWORD *)buffer = 1; return RES_OK;
        default: return RES_PARERR;
    }
}
DWORD get_fattime(void) {
    time_t now = time(NULL);
    struct tm calendar;
    if (!localtime_r(&now, &calendar) || calendar.tm_year < 80) return 0;
    return (DWORD)(calendar.tm_year - 80) << 25 | (DWORD)(calendar.tm_mon + 1) << 21 |
        (DWORD)calendar.tm_mday << 16 | (DWORD)calendar.tm_hour << 11 |
        (DWORD)calendar.tm_min << 5 | (DWORD)calendar.tm_sec >> 1;
}

static int unmount_partition(DiskFiles *disk) {
    int result = 0;
    if (disk->ntfs) {
        result = ntfs_umount(disk->ntfs, FALSE);
        disk->ntfs = NULL;
    }
    if (disk->fat_mounted) {
        if (fat_result(f_mount(NULL, "", 0))) result = -1;
        disk->fat_mounted = 0;
        fat_disk = NULL;
    }
    return result;
}

DiskFiles *disk_files_open(const char *image, int writable, const char *pause_file) {
    int lock = disk_lock_acquire(image);
    if (lock < 0) return NULL;
    if (writable && pause_file && (access(pause_file, F_OK) == 0 || errno != ENOENT)) {
        close(lock);
        errno = EPERM;
        return NULL;
    }
    char pending[4096];
    int length = snprintf(pending, sizeof pending, "%s.snapshot-restore", image);
    if (length < 0 || (size_t)length >= sizeof pending || access(pending, F_OK) == 0) {
        close(lock);
        errno = EBUSY;
        return NULL;
    }
    int descriptor = open(image, (writable ? O_RDWR : O_RDONLY) | O_CLOEXEC);
    struct stat status;
    if (descriptor < 0 || fstat(descriptor, &status) || !S_ISREG(status.st_mode)) {
        int error = descriptor < 0 ? errno : EINVAL;
        if (descriptor >= 0) close(descriptor);
        close(lock);
        errno = error;
        return NULL;
    }
    DiskFiles *disk = calloc(1, sizeof *disk);
    if (!disk) {
        close(descriptor);
        close(lock);
        return NULL;
    }
    disk->descriptor = descriptor;
    disk->lock = lock;
    disk->writable = writable;
    disk->image_size = status.st_size;
    return disk;
}

int disk_files_select(DiskFiles *disk, int64_t offset, int64_t length) {
    if (unmount_partition(disk)) return -1;
    if (offset < 0 || length < 512 || offset > disk->image_size ||
        length > disk->image_size - offset) return fail(EINVAL);
    disk->offset = offset;
    disk->length = length;
    disk->position = 0;
    unsigned char boot[512];
    if (image_io(disk, boot, sizeof boot, 0, 0) < 0) return -1;
    if (!memcmp(boot + 3, "-FVE-FS-", 8)) return fail(ENOKEY);
    if (!memcmp(boot + 3, "NTFS    ", 8)) {
        ntfs_set_char_encoding("UTF-8");
        struct ntfs_device *device = ntfs_device_alloc("WindowsiOS partition", 0, &ntfs_operations, disk);
        if (!device) return -1;
        // Leave Windows' journal and shutdown markers alone during offline mounts.
        disk->ntfs = ntfs_device_mount(device,
            NTFS_MNT_FORENSIC | (disk->writable ? NTFS_MNT_NONE : NTFS_MNT_RDONLY));
        if (!disk->ntfs) {
            int error = errno;
            ntfs_device_free(device);
            return fail(error);
        }
        NVolSetShowSysFiles(disk->ntfs);
        NVolSetShowHidFiles(disk->ntfs);
        return 0;
    }
    if (fat_disk) return fail(EBUSY);
    disk->sector_size = !memcmp(boot + 3, "EXFAT   ", 8) ?
        (boot[108] >= 9 && boot[108] <= 12 ? 1u << boot[108] : 0) :
        (unsigned)boot[11] | (unsigned)boot[12] << 8;
    if (disk->sector_size < 512 || disk->sector_size > 4096 ||
        (disk->sector_size & (disk->sector_size - 1))) return fail(ENOTSUP);
    fat_disk = disk;
    if (fat_result(f_mount(&disk->fat, "", 1))) {
        f_mount(NULL, "", 0);
        fat_disk = NULL;
        return -1;
    }
    disk->fat_mounted = 1;
    return 0;
}

struct DirectoryContext {
    DiskFiles *disk;
    DiskFileEntry entry;
    void *context;
};

static int ntfs_directory_entry(void *opaque, const ntfschar *name, int length,
    int name_type, s64 position, MFT_REF reference, unsigned type) {
    (void)position;
    struct DirectoryContext *directory = opaque;
    if (name_type == FILE_NAME_DOS) return 0;
    char *text = NULL;
    if (ntfs_ucstombs(name, length, &text, 0) < 0) return -1;
    if (!strcmp(text, ".") || !strcmp(text, "..")) { free(text); return 0; }
    int is_directory = type == NTFS_DT_DIR;
    int64_t size = -1;
    ntfs_inode *inode = ntfs_inode_open(directory->disk->ntfs, reference);
    if (inode) {
        is_directory = !!(inode->mrec->flags & MFT_RECORD_IS_DIRECTORY);
        size = inode->data_size;
        ntfs_inode_close(inode);
    }
    int result = directory->entry(directory->context, text, is_directory, size);
    free(text);
    return result;
}

int disk_files_list(DiskFiles *disk, const char *path, DiskFileEntry entry, void *context) {
    if (valid_path(path, 1)) return -1;
    if (disk->ntfs) {
        ntfs_inode *inode = ntfs_pathname_to_inode(disk->ntfs, NULL, path);
        if (!inode) return -1;
        if (!(inode->mrec->flags & MFT_RECORD_IS_DIRECTORY)) {
            ntfs_inode_close(inode);
            return fail(ENOTDIR);
        }
        struct DirectoryContext directory = {disk, entry, context};
        s64 position = 0;
        int result = ntfs_readdir(inode, &position, &directory, ntfs_directory_entry);
        int error = errno;
        if (ntfs_inode_close(inode) && !result) return -1;
        errno = error;
        return result;
    }
    if (!disk->fat_mounted) return fail(ENODEV);
    DIR directory;
    if (fat_result(f_opendir(&directory, path))) return -1;
    int result = 0;
    FILINFO information;
    for (;;) {
        if (fat_result(f_readdir(&directory, &information))) { result = -1; break; }
        if (!information.fname[0]) break;
        if (!strcmp(information.fname, ".") || !strcmp(information.fname, "..")) continue;
        if (entry(context, information.fname, !!(information.fattrib & AM_DIR), information.fsize)) {
            result = fail(ECANCELED);
            break;
        }
    }
    int error = errno;
    FRESULT closed = f_closedir(&directory);
    if (!result) return fat_result(closed);
    return fail(error);
}

static ntfs_inode *ntfs_parent(DiskFiles *disk, const char *path, ntfschar **name, int *length) {
    char parent[4096];
    strcpy(parent, path);
    char *leaf = strrchr(parent, '/');
    *length = ntfs_mbstoucs(leaf + 1, name);
    if (*length <= 0 || *length > 255) { free(*name); *name = NULL; errno = EINVAL; return NULL; }
    if (leaf == parent) leaf[1] = 0;
    else *leaf = 0;
    ntfs_inode *inode = ntfs_pathname_to_inode(disk->ntfs, NULL, parent);
    if (!inode) { free(*name); *name = NULL; }
    return inode;
}

static int writable_path(DiskFiles *disk, const char *path) {
    if (!disk->writable) return fail(EROFS);
    if (!disk->ntfs && !disk->fat_mounted) return fail(ENODEV);
    return valid_path(path, 0);
}

static int sync_partition(DiskFiles *disk) {
    int64_t offset = disk->offset, length = disk->length;
    if (unmount_partition(disk) || fsync(disk->descriptor)) return -1;
    return disk_files_select(disk, offset, length);
}

static int create_ntfs(DiskFiles *disk, const char *path, int directory, ntfs_inode **created) {
    ntfschar *name = NULL;
    int length;
    ntfs_inode *parent = ntfs_parent(disk, path, &name, &length);
    if (!parent) return -1;
    ntfs_inode *existing = ntfs_pathname_to_inode(disk->ntfs, NULL, path);
    if (existing) {
        ntfs_inode_close(existing);
        ntfs_inode_close(parent);
        free(name);
        return fail(EEXIST);
    }
    if (errno != ENOENT) {
        int error = errno;
        ntfs_inode_close(parent);
        free(name);
        return fail(error);
    }
    *created = ntfs_create(parent, parent->security_id, name, (u8)length, directory ? S_IFDIR : S_IFREG);
    int error = errno;
    int closed = ntfs_inode_close(parent);
    free(name);
    if (!*created) return fail(error);
    if (closed) { ntfs_inode_close(*created); *created = NULL; return -1; }
    return 0;
}

int disk_files_mkdir(DiskFiles *disk, const char *path) {
    if (writable_path(disk, path)) return -1;
    if (disk->ntfs) {
        ntfs_inode *inode = NULL;
        if (create_ntfs(disk, path, 1, &inode) || ntfs_inode_close(inode)) return -1;
    } else if (fat_result(f_mkdir(path))) return -1;
    return sync_partition(disk);
}

static int remove_file(DiskFiles *disk, const char *path) {
    if (!disk->ntfs) return fat_result(f_unlink(path));
    ntfschar *name = NULL;
    int length;
    ntfs_inode *parent = ntfs_parent(disk, path, &name, &length);
    if (!parent) return -1;
    ntfs_inode *inode = ntfs_pathname_to_inode(disk->ntfs, NULL, path);
    if (!inode) {
        int error = errno;
        ntfs_inode_close(parent);
        free(name);
        return fail(error);
    }
    int result = ntfs_delete(disk->ntfs, path, inode, parent, name, (u8)length);
    free(name);
    return result;
}

int disk_files_delete(DiskFiles *disk, const char *path) {
    if (writable_path(disk, path) || remove_file(disk, path)) return -1;
    return sync_partition(disk);
}

static int rename_file(DiskFiles *disk, const char *path, const char *destination) {
    if (!disk->ntfs) return fat_result(f_rename(path, destination));
    ntfs_inode *existing = ntfs_pathname_to_inode(disk->ntfs, NULL, destination);
    if (existing) { ntfs_inode_close(existing); return fail(EEXIST); }
    if (errno != ENOENT) return -1;
    ntfschar *name = NULL;
    int length;
    ntfs_inode *parent = ntfs_parent(disk, destination, &name, &length);
    if (!parent) return -1;
    ntfs_inode *inode = ntfs_pathname_to_inode(disk->ntfs, NULL, path);
    int result = inode ? ntfs_link(inode, parent, name, (u8)length) : -1;
    int error = errno;
    if (inode && ntfs_inode_close(inode) && !result) { result = -1; error = errno; }
    if (ntfs_inode_close(parent) && !result) { result = -1; error = errno; }
    free(name);
    if (result) return fail(error);
    if (remove_file(disk, path)) {
        return -1;
    }
    return 0;
}

int disk_files_rename(DiskFiles *disk, const char *path, const char *destination) {
    if (writable_path(disk, path) || valid_path(destination, 0)) return -1;
    const char *old_leaf = strrchr(path, '/'), *new_leaf = strrchr(destination, '/');
    if (old_leaf - path != new_leaf - destination ||
        memcmp(path, destination, (size_t)(old_leaf - path))) return fail(EINVAL);
    if (rename_file(disk, path, destination)) return -1;
    return sync_partition(disk);
}

static int write_output(int descriptor, const void *buffer, size_t length) {
    size_t done = 0;
    while (done < length) {
        ssize_t count = write(descriptor, (const char *)buffer + done, length - done);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) return count < 0 ? -1 : fail(EIO);
        done += (size_t)count;
    }
    return 0;
}

static int transfer_file(DiskFiles *disk, const char *path, int descriptor, int importing,
    DiskFileProgress progress, void *context, int *created) {
    ntfs_inode *inode = NULL;
    ntfs_attr *attribute = NULL;
    FIL fat_file;
    if (disk->ntfs) {
        if (importing) {
            if (create_ntfs(disk, path, 0, &inode)) return -1;
            if (created) *created = 1;
        } else {
            inode = ntfs_pathname_to_inode(disk->ntfs, NULL, path);
            if (!inode) return -1;
            if (inode->mrec->flags & MFT_RECORD_IS_DIRECTORY) {
                ntfs_inode_close(inode);
                return fail(EISDIR);
            }
        }
        attribute = ntfs_attr_open(inode, AT_DATA, AT_UNNAMED, 0);
        if (!attribute) { int error = errno; ntfs_inode_close(inode); return fail(error); }
    } else {
        if (fat_result(f_open(&fat_file, path, importing ? FA_WRITE | FA_CREATE_NEW : FA_READ))) return -1;
        if (created && importing) *created = 1;
    }
    unsigned char *buffer = malloc(1 << 20);
    int result = buffer ? 0 : fail(ENOMEM);
    int64_t done = 0;
    while (!result) {
        if (progress && progress(context, done)) { result = fail(ECANCELED); break; }
        ssize_t count;
        if (importing) {
            do { count = read(descriptor, buffer, 1 << 20); } while (count < 0 && errno == EINTR);
        } else if (attribute) {
            count = ntfs_attr_pread(attribute, done, 1 << 20, buffer);
        } else {
            UINT received = 0;
            if (fat_result(f_read(&fat_file, buffer, 1 << 20, &received))) count = -1;
            else count = received;
        }
        if (count < 0) { result = -1; break; }
        if (!count) break;
        if (!importing) {
            result = write_output(descriptor, buffer, (size_t)count);
        } else if (attribute) {
            s64 written = 0;
            while (written < count) {
                s64 amount = ntfs_attr_pwrite(attribute, done + written, count - written, buffer + written);
                if (amount <= 0) { result = amount < 0 ? -1 : fail(ENOSPC); break; }
                written += amount;
            }
        } else {
            UINT written = 0;
            result = fat_result(f_write(&fat_file, buffer, (UINT)count, &written));
            if (!result && written != (UINT)count) result = fail(ENOSPC);
        }
        done += count;
    }
    int error = errno;
    free(buffer);
    if (attribute) {
        ntfs_attr_close(attribute);
        if (ntfs_inode_close(inode) && !result) return -1;
    } else {
        FRESULT closed = f_close(&fat_file);
        if (!result && fat_result(closed)) return -1;
    }
    if (!result && progress && progress(context, done)) return fail(ECANCELED);
    errno = error;
    return result;
}

int disk_files_export(DiskFiles *disk, const char *path, int output, DiskFileProgress progress, void *context) {
    if (valid_path(path, 0)) return -1;
    if (!disk->ntfs && !disk->fat_mounted) return fail(ENODEV);
    return transfer_file(disk, path, output, 0, progress, context, NULL);
}

int disk_files_import(DiskFiles *disk, const char *path, int input, DiskFileProgress progress, void *context) {
    if (writable_path(disk, path)) return -1;
    if (disk->ntfs) {
        ntfs_inode *existing = ntfs_pathname_to_inode(disk->ntfs, NULL, path);
        if (existing) { ntfs_inode_close(existing); return fail(EEXIST); }
        if (errno != ENOENT) return -1;
    } else {
        FILINFO information;
        FRESULT result = f_stat(path, &information);
        if (result == FR_OK) return fail(EEXIST);
        if (result != FR_NO_FILE) return fat_result(result);
    }
    char temporary[4096];
    const char *leaf = strrchr(path, '/');
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    int length = snprintf(temporary, sizeof temporary, "%.*s/.windowsios-%ld-%ld.part",
        (int)(leaf - path), path, (long)getpid(), now.tv_nsec);
    if (length < 0 || (size_t)length >= sizeof temporary) return fail(ENAMETOOLONG);
    int created = 0;
    int result = transfer_file(disk, temporary, input, 1, progress, context, &created);
    if (!result) result = rename_file(disk, temporary, path);
    int error = errno;
    if (result && created) remove_file(disk, temporary);
    int synced = sync_partition(disk);
    if (result) return fail(error);
    return synced;
}

int disk_files_close(DiskFiles *disk) {
    if (!disk) return 0;
    int result = unmount_partition(disk);
    int error = errno;
    if (disk->writable && fsync(disk->descriptor) && !result) { result = -1; error = errno; }
    close(disk->descriptor);
    close(disk->lock);
    free(disk);
    errno = error;
    return result;
}
