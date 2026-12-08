#pragma once
#include <windows.h>

#ifdef __cplusplus
extern "C" {
#endif

#define FUSION_REPORT_MAX (256 * 1024)
typedef struct {
    DWORD action;
    DWORD window_id;
    LONG x, y;
    DWORD buttons;
    DWORD key;
    DWORD frame;
} FUSION_COMMAND;
/* Live commands are fixed-size local IPC; the worker never receives backend credentials. */
int fusion_window_live(HANDLE pipe);
/* Returned storage belongs to this module, including across the C ABI. */
int fusion_window_report(char **json, DWORD *bytes, BOOL probe);
void fusion_window_free(char *json);
int fusion_window_session(const WCHAR *pipe_name, DWORD server_pid);
int fusion_window_self_test(void);

#ifdef __cplusplus
}
#endif
