#ifndef HV_DESKTOP_PRESENT_H
#define HV_DESKTOP_PRESENT_H
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
#ifdef _WIN32
#define HV_PRESENT_API __declspec(dllexport)
#else
#define HV_PRESENT_API
#endif

typedef struct HvDesktopPresenter HvDesktopPresenter;
typedef struct HvDesktopSharedImage HvDesktopSharedImage;
typedef struct HvDesktopPresentStats {
    uint64_t presents, uploads, shared_frames, adapter_luid;
    uint32_t output_hz_numerator, output_hz_denominator;
    int32_t last_error;
    uint32_t hardware, shared_fences;
} HvDesktopPresentStats;

/* Return HRESULT; create/destroy and attach/detach are called on the XAML UI thread.
 * All draw calls belong to ONE render thread. No CPU waits for GPU completion. */
HV_PRESENT_API int32_t hv_desktop_present_create(HvDesktopPresenter **out, void **swapchain);
HV_PRESENT_API void hv_desktop_present_destroy(HvDesktopPresenter *presenter);
HV_PRESENT_API int32_t hv_desktop_present_attach(void *panel_unknown, void *swapchain);
HV_PRESENT_API void *hv_desktop_present_wait_handle(HvDesktopPresenter *presenter);
/* Render-thread wait: DXGI backpressure + fractional 120 Hz deadline, cancellable
 * by a manual-reset Win32 event. Returns S_FALSE when cancellation wins. */
HV_PRESENT_API int32_t hv_desktop_present_wait(HvDesktopPresenter *presenter, void *cancel_event);
HV_PRESENT_API int32_t hv_desktop_present_output(HvDesktopPresenter *presenter, void *window);
/* Pixel dimensions and XAML CompositionScaleX/Y from the same layout update. */
HV_PRESENT_API int32_t hv_desktop_present_resize(HvDesktopPresenter *presenter, uint32_t width, uint32_t height,
                                               float scale_x, float scale_y);
HV_PRESENT_API int32_t hv_desktop_present_ram(HvDesktopPresenter *presenter, const void *pixels,
                                             uint32_t width, uint32_t height, uint32_t stride, uint32_t fourcc);
/* Reuse the last RAM upload, including after a resize, without another CPU copy. */
HV_PRESENT_API int32_t hv_desktop_present_redraw(HvDesktopPresenter *presenter);
/* Import NT handles from the renderer running on adapter_luid. The renderer keeps
 * the texture immutable until release_fence reaches release_value. Both fence
 * timelines must be monotonic and independent. Handles stay caller-owned. */
/* Import once per buffer, outside the frame loop. Release images before presenter. */
HV_PRESENT_API int32_t hv_desktop_present_import(HvDesktopPresenter *presenter,
    void *texture_handle, void *ready_fence, void *release_fence, HvDesktopSharedImage **image);
HV_PRESENT_API void hv_desktop_present_release_image(HvDesktopSharedImage *image);
HV_PRESENT_API int32_t hv_desktop_present_shared(HvDesktopPresenter *presenter,
    HvDesktopSharedImage *image, uint64_t ready_value, uint64_t release_value);
HV_PRESENT_API int32_t hv_desktop_present_stats(HvDesktopPresenter *presenter, HvDesktopPresentStats *stats);
#ifdef __cplusplus
}
#endif
#endif
