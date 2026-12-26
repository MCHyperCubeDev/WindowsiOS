#include "disk_files.h"
#include "disk_maintenance.h"
#include "disk_lock.h"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int cancel_copy(void *context, int64_t done) {
    (void)context;
    return done >= (1 << 20);
}

int main(int argc, char **argv) {
    if (argc == 4 && (!strcmp(argv[1], "copy") || !strcmp(argv[1], "copy-cancel"))) {
        int result = disk_image_copy(argv[2], argv[3], !strcmp(argv[1], "copy-cancel") ? cancel_copy : NULL, NULL);
        if (result) perror("copy");
        return result ? 1 : 0;
    }
    if (argc == 9 && !strcmp(argv[1], "resize")) {
        int lock = disk_lock_acquire(argv[3]);
        if (lock < 0) return 1;
        int result = disk_ntfs_resize(argv[2], argv[3], strtoll(argv[4], NULL, 10),
            strtoll(argv[5], NULL, 10), strtoll(argv[6], NULL, 10), !strcmp(argv[7], "check"), lock, argv[8]);
        close(lock);
        return result < 0 ? 1 : result;
    }
    if (argc != 7 || (strcmp(argv[1], "import") && strcmp(argv[1], "export"))) return 2;
    int importing = !strcmp(argv[1], "import");
    DiskFiles *disk = disk_files_open(argv[2], importing, NULL);
    if (!disk) { perror("open"); return 1; }
    int result = disk_files_select(disk, strtoll(argv[3], NULL, 10), strtoll(argv[4], NULL, 10));
    int descriptor = -1;
    if (!result) {
        descriptor = open(argv[6], importing ? O_RDONLY : O_WRONLY | O_CREAT | O_TRUNC, 0600);
        if (descriptor < 0) result = -1;
        else result = importing ? disk_files_import(disk, argv[5], descriptor, NULL, NULL) :
            disk_files_export(disk, argv[5], descriptor, NULL, NULL);
    }
    if (result) perror("transfer");
    if (descriptor >= 0) close(descriptor);
    if (disk_files_close(disk)) { perror("close"); result = -1; }
    return result ? 1 : 0;
}
