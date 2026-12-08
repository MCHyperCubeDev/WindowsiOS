#!/bin/sh
set -eu
cd "$(dirname "$0")/.."
mkdir -p build/host-io
cc -std=c11 -D_GNU_SOURCE -D__ANDROID__ -DEGL_NO_PLATFORM_SPECIFIC_TYPES \
    -Dpthread_cond_timedwait_monotonic_np=pthread_cond_timedwait \
    -O2 -Wall -Wextra -Werror -UNDEBUG \
    -Itests/android_stubs -Icore -Ihost -Idevices -Iandroid/native \
    tests/test_gpu_present.c android/native/framebuffer.c \
    $(pkg-config --cflags --libs egl glesv2) -pthread -o build/host-io/test_gpu_present
build/host-io/test_gpu_present
