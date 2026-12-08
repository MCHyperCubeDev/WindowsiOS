#include "gpu_trace.h"

#include <inttypes.h>
#include <jni.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

typedef struct {
    uint64_t time_us;
    enum HvGpuTraceEvent type;
    uint64_t args[6];
} TraceEvent;

static const char *const names[] = {
    [GPU_TRACE_COMMAND] = "virtio_response",
    [GPU_TRACE_SUBMIT_3D] = "submit_3d",
    [GPU_TRACE_FENCE_BEGIN] = "fence_begin",
    [GPU_TRACE_FENCE_END] = "fence_end",
    [GPU_TRACE_SCANOUT] = "scanout",
    [GPU_TRACE_FLUSH] = "blob_flush",
    [GPU_TRACE_CLEAR] = "scanout_clear",
    [GPU_TRACE_PRESENT] = "present",
    [GPU_TRACE_PRESENT_STAGES] = "present_stages",
    [GPU_TRACE_IMPORT] = "dmabuf_import",
    [GPU_TRACE_EGL_ERROR] = "egl_error",
    [GPU_TRACE_GL_ERROR] = "gl_error",
    [GPU_TRACE_ATTACH] = "attach_backing",
    [GPU_TRACE_DROPPED] = "dropped",
};

_Atomic int hv_gpu_trace_active;
static pthread_mutex_t mutex = PTHREAD_MUTEX_INITIALIZER;
static TraceEvent events[4096];
static size_t used;
static uint64_t dropped, start_us;

static uint64_t now_us(void) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (uint64_t)now.tv_sec * 1000000 + (uint64_t)now.tv_nsec / 1000;
}

void hv_gpu_trace_record(enum HvGpuTraceEvent type, uint64_t arg1, uint64_t arg2,
                         uint64_t arg3, uint64_t arg4, uint64_t arg5, uint64_t arg6) {
    pthread_mutex_lock(&mutex);
    if (atomic_load_explicit(&hv_gpu_trace_active, memory_order_relaxed)) {
        if (used == sizeof events / sizeof events[0]) dropped++;
        else events[used++] = (TraceEvent){now_us() - start_us, type, {arg1, arg2, arg3, arg4, arg5, arg6}};
    }
    pthread_mutex_unlock(&mutex);
}

JNIEXPORT jboolean JNICALL Java_org_windowsios_android_VmNative_gpuTraceStart(
    JNIEnv *env, jclass type) {
    (void)env;
    (void)type;
    pthread_mutex_lock(&mutex);
    int busy = atomic_load_explicit(&hv_gpu_trace_active, memory_order_relaxed);
    if (!busy) {
        used = dropped = 0;
        start_us = now_us();
        atomic_store_explicit(&hv_gpu_trace_active, 1, memory_order_relaxed);
    }
    pthread_mutex_unlock(&mutex);
    return !busy;
}

JNIEXPORT jstring JNICALL Java_org_windowsios_android_VmNative_gpuTraceRead(
    JNIEnv *env, jclass type, jboolean stop) {
    (void)type;
    TraceEvent *batch = malloc(sizeof events + sizeof *batch);
    pthread_mutex_lock(&mutex);
    if (stop) atomic_store_explicit(&hv_gpu_trace_active, 0, memory_order_relaxed);
    size_t count = used;
    if (batch) {
        memcpy(batch, events, count * sizeof *batch);
        if (dropped)
            batch[count++] = (TraceEvent){now_us() - start_us, GPU_TRACE_DROPPED, {dropped}};
        used = dropped = 0;
    }
    pthread_mutex_unlock(&mutex);
    if (!batch) return NULL;

    size_t capacity = count * 176 + 1;
    char *text = malloc(capacity);
    if (!text) {
        free(batch);
        return NULL;
    }
    size_t length = 0;
    for (size_t index = 0; index < count; index++) {
        const TraceEvent *event = &batch[index];
        int written = snprintf(text + length, capacity - length,
            "%" PRIu64 "\t%s\t%" PRIu64 "\t%" PRIu64 "\t%" PRIu64 "\t%" PRIu64 "\t%" PRIu64 "\t%" PRIu64 "\n",
            event->time_us, names[event->type], event->args[0], event->args[1], event->args[2],
            event->args[3], event->args[4], event->args[5]);
        if (written < 0 || (size_t)written >= capacity - length) {
            free(batch);
            free(text);
            return NULL;
        }
        length += (size_t)written;
    }
    text[length] = '\0';
    jstring rows = (*env)->NewStringUTF(env, text);
    free(text);
    free(batch);
    return rows;
}
