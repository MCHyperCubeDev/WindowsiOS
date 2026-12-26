#!/bin/sh
set -eu
cd "$(dirname "$0")/.."
mkdir -p build/host-io
cc -std=c11 -D_GNU_SOURCE -D__ANDROID__ -Dpthread_cond_timedwait_monotonic_np=pthread_cond_timedwait \
    -Wall -Wextra -Werror -Icore -Ihost -Idevices \
    tests/test_pl031.c devices/pl031.c -Wl,--wrap=time -pthread -o build/host-io/test_pl031
build/host-io/test_pl031
cc -std=c11 -D_GNU_SOURCE -Dpthread_cond_timedwait_monotonic_np=pthread_cond_timedwait \
    -DHV_TEST_VIRTIO_SERIAL -O1 -g -Wall -Wextra -Werror -ffunction-sections -fdata-sections \
    -Icore -Ihost -Idevices tests/host_io_harness.c tests/test_virtio_serial.c \
    devices/virtio_serial.c devices/virtio.c devices/pcie.c core/window.c \
    -Wl,--gc-sections -pthread -o build/host-io/test_virtio_serial
build/host-io/test_virtio_serial
cc -std=c11 -D_GNU_SOURCE -Dpthread_cond_timedwait_monotonic_np=pthread_cond_timedwait \
    -O1 -g -Wall -Wextra -ffunction-sections -fdata-sections \
    -Icore -Ihost -Idevices -Iandroid/native tests/host_io_harness.c tests/test_mapped_windows.c core/window.c tests/test_virtio_gpu.c tests/test_input_audio.c tests/test_host_display_snapshot.c tests/test_android_memory.c android/native/android_memory.c tests/test_guest_suspend.c android/native/guest_suspend.c \
    devices/virtio_gpu.c devices/virtio_gpu_backend.c devices/virtio.c devices/pcie.c \
    devices/fw_cfg.c devices/fb_display.c devices/hda.c devices/xhci.c devices/usb_cdrom.c devices/nvme.c host/disk.c \
    -Wl,--gc-sections -pthread -lm -lz -o build/host-io/test_io
build/host-io/test_io
cc -std=c11 -D_GNU_SOURCE -Dpthread_cond_timedwait_monotonic_np=pthread_cond_timedwait -DHV_TEST_DMA_SYNC \
    -O3 -Wall -Wextra -Icore -Ihost -Idevices -Iandroid/native \
    tests/test_framebuffer.c android/native/framebuffer.c -Wl,--wrap=ioctl -o build/host-io/test_framebuffer
build/host-io/test_framebuffer
cc -std=c11 -D_GNU_SOURCE -D__ANDROID__ -Dpthread_cond_timedwait_monotonic_np=pthread_cond_timedwait \
    -O2 -Wall -Wextra -ffunction-sections -fdata-sections \
    -Icore -Ihost -Idevices -Iandroid/native \
    tests/test_display_sources.c android/native/display_sources.c devices/fb_display.c android/native/framebuffer.c \
    -Wl,--gc-sections -pthread -o build/host-io/test_display_sources
build/host-io/test_display_sources
