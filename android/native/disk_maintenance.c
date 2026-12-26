#define _GNU_SOURCE 1
#include "disk_maintenance.h"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

int disk_image_copy(const char *source, const char *destination, DiskFileProgress progress, void *context) {
    int input = open(source, O_RDONLY | O_CLOEXEC);
    int output = -1, result = -1;
    struct stat status;
    unsigned char *buffer = NULL;
    if (input < 0 || fstat(input, &status)) goto finish;
    if (!S_ISREG(status.st_mode)) { errno = EINVAL; goto finish; }
    output = open(destination, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (output < 0) goto finish;
    if (ftruncate(output, status.st_size)) goto finish;
    buffer = malloc(1 << 20);
    if (!buffer) goto finish;
    int64_t done = 0;
    while (done < status.st_size) {
        if (progress && progress(context, done)) { errno = ECANCELED; goto finish; }
#if defined(SEEK_DATA)
        off_t data_offset = lseek(input, done, SEEK_DATA);
        if (data_offset < 0 && errno == ENXIO) { done = status.st_size; break; }
        if (data_offset > done) done = data_offset;
#endif
        ssize_t count = pread(input, buffer, status.st_size - done < (1 << 20) ?
            (size_t)(status.st_size - done) : 1 << 20, done);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) { if (!count) errno = EIO; goto finish; }
        size_t index = 0;
        for (; index < (size_t)count && !buffer[index]; index++) { }
        if (index < (size_t)count) {
            ssize_t written = 0;
            while (written < count) {
                ssize_t amount = pwrite(output, buffer + written, (size_t)(count - written), done + written);
                if (amount < 0 && errno == EINTR) continue;
                if (amount <= 0) { if (!amount) errno = EIO; goto finish; }
                written += amount;
            }
        }
        done += count;
    }
    result = fsync(output);
finish: ;
    int error = errno;
    free(buffer);
    if (input >= 0) close(input);
    if (output >= 0) {
        if (close(output) && !result) { result = -1; error = errno; }
        if (result) unlink(destination);
    }
    errno = error;
    return result;
}

int disk_ntfs_resize(const char *program, const char *image, int64_t offset, int64_t length,
    int64_t target, int check, int lock, const char *log_path) {
    char offset_text[32], length_text[32], target_text[32], lock_text[32];
    snprintf(offset_text, sizeof offset_text, "%lld", (long long)offset);
    snprintf(length_text, sizeof length_text, "%lld", (long long)length);
    snprintf(target_text, sizeof target_text, "%lld", (long long)target);
    snprintf(lock_text, sizeof lock_text, "%d", lock);
    int log_descriptor = open(log_path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    char confirmation_path[4096];
    int confirmation = -1;
    if (snprintf(confirmation_path, sizeof confirmation_path, "%s.confirmXXXXXX", log_path) < (int)sizeof confirmation_path)
        confirmation = mkstemp(confirmation_path);
    if (confirmation >= 0) unlink(confirmation_path);
    if (log_descriptor < 0 || confirmation < 0 || write(confirmation, "y\n", 2) != 2 ||
        lseek(confirmation, 0, SEEK_SET) != 0) {
        int error = errno;
        if (log_descriptor >= 0) close(log_descriptor);
        if (confirmation >= 0) close(confirmation);
        errno = error;
        return -1;
    }
    char *arguments[] = {(char *)program, (char *)image, offset_text, length_text, target_text,
        check ? "check" : "resize", lock_text, NULL};
    pid_t child = fork();
    if (child == 0) {
        if (dup2(confirmation, STDIN_FILENO) < 0 || dup2(log_descriptor, STDOUT_FILENO) < 0 ||
            dup2(log_descriptor, STDERR_FILENO) < 0 || fcntl(lock, F_SETFD, 0) < 0) _exit(126);
        close(confirmation);
        close(log_descriptor);
        execv(program, arguments);
        _exit(127);
    }
    close(confirmation);
    close(log_descriptor);
    if (child < 0) return -1;
    int status = 0;
    pid_t waited;
    do { waited = waitpid(child, &status, 0); } while (waited < 0 && errno == EINTR);
    if (waited < 0) return -1;
    return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
}
