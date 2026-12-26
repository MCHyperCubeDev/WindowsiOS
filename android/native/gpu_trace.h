#ifndef HV_ANDROID_GPU_TRACE_H
#define HV_ANDROID_GPU_TRACE_H

#include <stdatomic.h>
#include <stdint.h>

enum HvGpuTraceEvent {
    GPU_TRACE_COMMAND, GPU_TRACE_SUBMIT_3D, GPU_TRACE_FENCE_BEGIN, GPU_TRACE_FENCE_END,
    GPU_TRACE_SCANOUT, GPU_TRACE_FLUSH, GPU_TRACE_CLEAR, GPU_TRACE_PRESENT,
    GPU_TRACE_IMPORT, GPU_TRACE_EGL_ERROR, GPU_TRACE_GL_ERROR, GPU_TRACE_ATTACH, GPU_TRACE_DROPPED,
    GPU_TRACE_PRESENT_STAGES
};

extern _Atomic int hv_gpu_trace_active;
void hv_gpu_trace_record(enum HvGpuTraceEvent type, uint64_t arg1, uint64_t arg2,
                         uint64_t arg3, uint64_t arg4, uint64_t arg5, uint64_t arg6);

#define GPU_TRACE(type, ...) do { \
    if (atomic_load_explicit(&hv_gpu_trace_active, memory_order_relaxed)) \
        hv_gpu_trace_record(GPU_TRACE_##type, __VA_ARGS__); \
} while (0)

#endif
