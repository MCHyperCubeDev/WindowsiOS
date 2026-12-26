#include "desktop_log.h"
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <stdarg.h>
#include <string.h>

#define HV_LOG_BYTES (256u * 1024u)
static CRITICAL_SECTION log_lock;
static INIT_ONCE log_once = INIT_ONCE_STATIC_INIT;
static char log_data[HV_LOG_BYTES];
static size_t log_length;
static unsigned long long log_sequence;
static FILE *log_file;

static BOOL CALLBACK init_log(PINIT_ONCE once, PVOID parameter, PVOID *context) {
    (void)once; (void)parameter; (void)context;
    InitializeCriticalSection(&log_lock);
    return TRUE;
}

void hv_desktop_log(const char *source, const char *format, ...) {
    InitOnceExecuteOnce(&log_once, init_log, NULL, NULL);
    char message[2048];
    va_list args;
    va_start(args, format);
    _vsnprintf_s(message, sizeof message, _TRUNCATE, format, args);
    va_end(args);
    EnterCriticalSection(&log_lock);
    char line[2200];
    int length = _snprintf_s(line, sizeof line, _TRUNCATE, "[%s] %s\r\n",
                             source && *source ? source : "VM", message);
    if (length > 0) {
        size_t count = (size_t)length;
        if (count >= sizeof log_data) count = sizeof log_data - 1;
        if (log_length + count >= sizeof log_data) {
            size_t drop = log_length + count - sizeof log_data + 1;
            memmove(log_data, log_data + drop, log_length - drop);
            log_length -= drop;
        }
        memcpy(log_data + log_length, line, count);
        log_length += count;
        log_data[log_length] = 0;
        log_sequence++;
        if (log_file) {
            fwrite(line, 1, count, log_file);
            fflush(log_file);
        }
    }
    LeaveCriticalSection(&log_lock);
}

size_t hv_desktop_log_read(char *buffer, size_t capacity, unsigned long long *sequence) {
    if (!buffer || !capacity) return 0;
    InitOnceExecuteOnce(&log_once, init_log, NULL, NULL);
    EnterCriticalSection(&log_lock);
    size_t count = log_length < capacity - 1 ? log_length : capacity - 1;
    memcpy(buffer, log_data + log_length - count, count);
    buffer[count] = 0;
    if (sequence) *sequence = log_sequence;
    LeaveCriticalSection(&log_lock);
    return count;
}

void hv_desktop_log_clear(void) {
    InitOnceExecuteOnce(&log_once, init_log, NULL, NULL);
    EnterCriticalSection(&log_lock);
    log_length = 0;
    log_data[0] = 0;
    log_sequence++;
    LeaveCriticalSection(&log_lock);
}

int hv_desktop_log_set_file(const char *path) {
    InitOnceExecuteOnce(&log_once, init_log, NULL, NULL);
    EnterCriticalSection(&log_lock);
    if (log_file) { fclose(log_file); log_file = NULL; }
    if (path && *path) log_file = fopen(path, "ab");
    int result = path && *path && !log_file ? -1 : 0;
    LeaveCriticalSection(&log_lock);
    return result;
}
