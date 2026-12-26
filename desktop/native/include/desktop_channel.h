#ifndef HV_DESKTOP_CHANNEL_H
#define HV_DESKTOP_CHANNEL_H
#include <stdint.h>
#include <stddef.h>

#define HV_CHANNEL_MAGIC 0x4d564957u
#define HV_CHANNEL_VERSION 1
#define HV_CHANNEL_LOG_BYTES (256u * 1024u)
#define HV_CHANNEL_FRAME_BYTES (4096u * 4096u * 4u)
#define HV_CHANNEL_COMMANDS 256u
enum { HV_VM_STARTING, HV_VM_RUNNING, HV_VM_STOPPED, HV_VM_FAILED };
enum { HV_INPUT_KEY = 1, HV_INPUT_TABLET, HV_INPUT_RELEASE, HV_INPUT_ESCAPE };
typedef struct {
    uint32_t type, a, b, c, d;
} HvDesktopCommand;
/* All fields and payloads are protected by the session's named Win32 mutex. */
typedef struct {
    uint32_t magic, version, state, exit_code;
    uint64_t pc, uptime_ms, frames, log_sequence;
    uint32_t width, height, stride, fourcc;
    uint32_t log_length, command_head, command_tail, stop;
    uint32_t menu, reserved[11];
    HvDesktopCommand commands[HV_CHANNEL_COMMANDS];
    char log[HV_CHANNEL_LOG_BYTES];
    uint8_t pixels[HV_CHANNEL_FRAME_BYTES];
} HvDesktopChannel;
_Static_assert(offsetof(HvDesktopChannel, commands) == 128, "IPC header ABI");
_Static_assert(offsetof(HvDesktopChannel, pixels) == 267392, "IPC framebuffer ABI");
#endif
