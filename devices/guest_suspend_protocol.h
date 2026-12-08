#ifndef HV_GUEST_SUSPEND_PROTOCOL_H
#define HV_GUEST_SUSPEND_PROTOCOL_H

#include <stdint.h>

#define HV_SUSPEND_MAGIC 0x31535648u

enum {
    HV_SUSPEND_HELLO = 1,
    HV_SUSPEND_PREPARE,
    HV_SUSPEND_READY,
    HV_SUSPEND_CONTINUE,
    HV_SUSPEND_RUNNING,
    HV_SUSPEND_ERROR
};

typedef struct {
    uint32_t magic, operation, request, error;
} HvSuspendMessage;

_Static_assert(sizeof(HvSuspendMessage) == 16, "suspend wire message");

#endif
