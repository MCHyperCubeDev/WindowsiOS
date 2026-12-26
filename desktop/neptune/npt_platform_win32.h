#pragma once
#include <windows.h>
#include <stdint.h>
#include <stdbool.h>
#include <io.h>
#include <fcntl.h>
#include "mman_win32.h"

int npt_win32_event_create(void);
int npt_win32_event_dup(int fd);
void npt_win32_event_close(int fd);
void *npt_win32_event_handle(int fd);
int npt_win32_event_wait(int fd, int timeout_ms);
bool npt_win32_event_drain(int fd);
int npt_win32_fd_dup(int fd);
void npt_win32_fd_close(int fd);
int npt_win32_shared_register(void *handle, void *owner, bool nt_handle);
void *npt_win32_shared_handle(int fd, bool *nt_handle);
unsigned npt_win32_descriptor_count(void);
void *npt_win32_mmap(void *address, size_t length, int protection, int flags, int fd, intptr_t offset);
