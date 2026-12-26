#ifndef HV_TEST_ANDROID_HARDWARE_BUFFER_H
#define HV_TEST_ANDROID_HARDWARE_BUFFER_H

typedef struct AHardwareBuffer AHardwareBuffer;
void AHardwareBuffer_acquire(AHardwareBuffer *buffer);
void AHardwareBuffer_release(AHardwareBuffer *buffer);

#endif
