#ifndef HV_DESKTOP_LOG_H
#define HV_DESKTOP_LOG_H
#include <stddef.h>
#ifdef __cplusplus
extern "C" {
#endif
void hv_desktop_log(const char *source, const char *format, ...);
__declspec(dllexport) size_t hv_desktop_log_read(char *buffer, size_t capacity, unsigned long long *sequence);
__declspec(dllexport) void hv_desktop_log_clear(void);
__declspec(dllexport) int hv_desktop_log_set_file(const char *path);
#ifdef __cplusplus
}
#endif
#endif
