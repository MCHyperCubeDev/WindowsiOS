#include "fb_display.h"
#include "framebuffer.h"
#include "gpu_buffer.h"
#include "gpu_trace.h"
#include "gpu_present.h"

#include <android/native_window.h>
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef struct {
    GLuint texture;
    EGLImageKHR image;
    AHardwareBuffer *buffer;
    GLsync released;
} HvGpuPresentFrame;

/* Called under Android's display lock. Release the current context after each
 * draw so surface replacement can also run on the UI thread. */
static struct {
    EGLDisplay display;
    EGLContext context;
    EGLSurface surface;
    ANativeWindow *window;
    GLuint program, upload, shared;
    GLint convert;
    EGLImageKHR image;
    PFNEGLCREATEIMAGEKHRPROC import_image;
    PFNEGLDESTROYIMAGEKHRPROC destroy_image;
    PFNEGLGETNATIVECLIENTBUFFERANDROIDPROC get_native_buffer;
    void (*bind_image)(GLenum, EGLImageKHR);
    uint64_t generation;
    const HvFbDisplay *framebuffer;
    uint32_t upload_width, upload_height, upload_fourcc;
    HvFrameCache ramfb;
    HvGpuPresentFrame frames[HV_GPU_BUFFER_COUNT];
    unsigned next_frame;
    int failed, dmabuf_supported, reported_bridge;
} gpu;

static void use_texture(GLuint texture);

static int extension(const char *list, const char *name) {
    size_t length = strlen(name);
    for (const char *p = list; p && (p = strstr(p, name)); p += length)
        if ((p == list || p[-1] == ' ') && (p[length] == ' ' || !p[length]))
            return 1;
    return 0;
}

static GLuint shader(GLenum type, const char *source) {
    GLuint id = glCreateShader(type);
    glShaderSource(id, 1, &source, NULL);
    glCompileShader(id);
    GLint okay = GL_FALSE;
    glGetShaderiv(id, GL_COMPILE_STATUS, &okay);
    if (!okay) {
        glDeleteShader(id);
        return 0;
    }
    return id;
}

static int setup(void) {
    static const char *vertex =
        "#version 300 es\nout vec2 uv;\n"
        "void main(){vec2 p=vec2((gl_VertexID<<1)&2,gl_VertexID&2);"
        "uv=vec2(p.x,1.0-p.y);gl_Position=vec4(2.0*p-1.0,0,1);}";
    static const char *fragment =
        "#version 300 es\nprecision mediump float;\n"
        "in vec2 uv;out vec4 outColor;uniform sampler2D pixels;uniform bool convert;\n"
        "void main(){vec4 c=texture(pixels,uv);outColor=vec4(convert?c.bgr:c.rgb,1.0);}";
    GLuint vs = shader(GL_VERTEX_SHADER, vertex);
    GLuint fs = shader(GL_FRAGMENT_SHADER, fragment);
    GLint linked = GL_FALSE;
    if (vs && fs) {
        gpu.program = glCreateProgram();
        glAttachShader(gpu.program, vs);
        glAttachShader(gpu.program, fs);
        glLinkProgram(gpu.program);
        glGetProgramiv(gpu.program, GL_LINK_STATUS, &linked);
    }
    glDeleteShader(vs);
    glDeleteShader(fs);
    if (!linked) return -1;
    gpu.convert = glGetUniformLocation(gpu.program, "convert");
    glGenTextures(1, &gpu.upload);
    glGenTextures(1, &gpu.shared);
    use_texture(gpu.upload);
    const char *extensions = eglQueryString(gpu.display, EGL_EXTENSIONS);
    if (extension((const char *)glGetString(GL_EXTENSIONS), "GL_OES_EGL_image")) {
        gpu.dmabuf_supported = extension(extensions, "EGL_EXT_image_dma_buf_import");
        gpu.import_image = (PFNEGLCREATEIMAGEKHRPROC)eglGetProcAddress("eglCreateImageKHR");
        gpu.destroy_image = (PFNEGLDESTROYIMAGEKHRPROC)eglGetProcAddress("eglDestroyImageKHR");
        gpu.bind_image = (void (*)(GLenum, EGLImageKHR))eglGetProcAddress("glEGLImageTargetTexture2DOES");
        if (extension(extensions, "EGL_ANDROID_image_native_buffer") &&
            extension(extensions, "EGL_ANDROID_get_native_client_buffer"))
            gpu.get_native_buffer = (PFNEGLGETNATIVECLIENTBUFFERANDROIDPROC)
                eglGetProcAddress("eglGetNativeClientBufferANDROID");
    }
    return 0;
}

void hv_android_gpu_surface_changed(void) {
    /* Only teardown drains the context. Normal draws retire individual slots. */
    int current = gpu.context && gpu.surface &&
        eglMakeCurrent(gpu.display, gpu.surface, gpu.surface, gpu.context);
    if (current) glFinish();
    for (unsigned index = 0; index < HV_GPU_BUFFER_COUNT; index++) {
        HvGpuPresentFrame *frame = &gpu.frames[index];
        if (current && frame->released) glDeleteSync(frame->released);
        if (current && frame->texture) glDeleteTextures(1, &frame->texture);
        if (frame->image) gpu.destroy_image(gpu.display, frame->image);
        if (frame->buffer) AHardwareBuffer_release(frame->buffer);
    }
    if (gpu.image) gpu.destroy_image(gpu.display, gpu.image);
    if (current) eglMakeCurrent(gpu.display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    if (gpu.surface) eglDestroySurface(gpu.display, gpu.surface);
    if (gpu.context) eglDestroyContext(gpu.display, gpu.context);
    hv_gpu_buffer_reset();
    hv_frame_cache_clear(&gpu.ramfb);
    /* virglrenderer can share EGL_DEFAULT_DISPLAY. */
    memset(&gpu, 0, sizeof gpu);
}

static int start(ANativeWindow *window) {
    const EGLint attributes[] = {EGL_SURFACE_TYPE, EGL_WINDOW_BIT, EGL_RENDERABLE_TYPE,
        EGL_OPENGL_ES3_BIT_KHR, EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_NONE};
    const EGLint context_attributes[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
    EGLConfig config;
    EGLint count;
    gpu.display = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    if (!gpu.display || !eglInitialize(gpu.display, NULL, NULL) ||
        !eglBindAPI(EGL_OPENGL_ES_API) ||
        !eglChooseConfig(gpu.display, attributes, &config, 1, &count) || !count)
        return -1;
    gpu.context = eglCreateContext(gpu.display, config, EGL_NO_CONTEXT, context_attributes);
    if (!gpu.context) return -1;
    gpu.surface = eglCreateWindowSurface(gpu.display, config, window, NULL);
    if (!gpu.surface || !eglMakeCurrent(gpu.display, gpu.surface, gpu.surface, gpu.context))
        return -1;
    int result = setup();
    eglMakeCurrent(gpu.display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    return result;
}

static void use_texture(GLuint texture) {
    glBindTexture(GL_TEXTURE_2D, texture);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
}

static void clear_image(void) {
    if (gpu.image) {
        glDeleteTextures(1, &gpu.shared);
        glGenTextures(1, &gpu.shared);
        gpu.destroy_image(gpu.display, gpu.image);
        gpu.image = EGL_NO_IMAGE_KHR;
    }
}

static int import_frame(const HvFbDisplay *fb, AHardwareBuffer *buffer) {
    if (!gpu.import_image || !gpu.destroy_image || !gpu.bind_image) return 0;
    if (buffer) {
        EGLClientBuffer native = gpu.get_native_buffer(buffer);
        if (!native) return 0;
        gpu.image = gpu.import_image(gpu.display, EGL_NO_CONTEXT, EGL_NATIVE_BUFFER_ANDROID, native, NULL);
    } else {
        const EGLint attributes[] = {
            EGL_WIDTH, fb->width, EGL_HEIGHT, fb->height, EGL_LINUX_DRM_FOURCC_EXT, fb->fourcc,
            EGL_DMA_BUF_PLANE0_FD_EXT, fb->dma_fd, EGL_DMA_BUF_PLANE0_OFFSET_EXT, fb->dma_offset,
            EGL_DMA_BUF_PLANE0_PITCH_EXT, fb->stride, EGL_NONE
        };
        gpu.image = gpu.import_image(gpu.display, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, NULL, attributes);
    }
    if (!gpu.image) {
        GPU_TRACE(EGL_ERROR, 3, eglGetError(), fb->generation, 0, 0, 0);
        return 0;
    }
    use_texture(gpu.shared);
    gpu.bind_image(GL_TEXTURE_2D, gpu.image);
    GLenum error = glGetError();
    if (error != GL_NO_ERROR) {
        GPU_TRACE(GL_ERROR, error, fb->generation, 1, 0, 0, 0);
        clear_image();
        return 0;
    }
    return 1;
}

/* Return a slot only after GLES has stopped sampling it. Never wait on the CPU. */
static int available_frame(void) {
    for (unsigned offset = 0; offset < HV_GPU_BUFFER_COUNT; offset++) {
        unsigned index = (gpu.next_frame + offset) % HV_GPU_BUFFER_COUNT;
        HvGpuPresentFrame *frame = &gpu.frames[index];
        if (frame->released) {
            GLenum result = glClientWaitSync(frame->released, 0, 0);
            if (result == GL_TIMEOUT_EXPIRED) continue;
            if (result == GL_WAIT_FAILED) return -1;
            glDeleteSync(frame->released);
            frame->released = NULL;
        }
        return (int)index;
    }
    return -2;
}

static int import_buffer(HvGpuPresentFrame *frame, AHardwareBuffer *buffer) {
    if (frame->buffer == buffer) return 1;
    if (frame->texture) glDeleteTextures(1, &frame->texture);
    frame->texture = 0;
    if (frame->image) gpu.destroy_image(gpu.display, frame->image);
    frame->image = EGL_NO_IMAGE_KHR;
    if (frame->buffer) AHardwareBuffer_release(frame->buffer);
    frame->buffer = NULL;
    EGLClientBuffer native = gpu.get_native_buffer(buffer);
    if (!native) return 0;
    frame->image = gpu.import_image(gpu.display, EGL_NO_CONTEXT, EGL_NATIVE_BUFFER_ANDROID, native, NULL);
    if (!frame->image) return 0;
    glGenTextures(1, &frame->texture);
    use_texture(frame->texture);
    gpu.bind_image(GL_TEXTURE_2D, frame->image);
    if (glGetError() != GL_NO_ERROR) return 0;
    frame->buffer = buffer;
    AHardwareBuffer_acquire(buffer);
    return 1;
}

/* Returns -2 to skip this draw, -1 for CPU fallback, otherwise the presentation path. */
int hv_android_gpu_draw(ANativeWindow *window, const HvFbDisplay *fb, HvGpuDraw *draw) {
    uint64_t generation = fb->generation;
    uint32_t fourcc = fb->fourcc;
    if (gpu.window != window) {
        hv_android_gpu_surface_changed();
        gpu.window = window;
        gpu.failed = start(window) != 0;
        if (gpu.failed) goto egl_failed;
    }
    if (gpu.failed) return -1;
    if (!eglMakeCurrent(gpu.display, gpu.surface, gpu.surface, gpu.context)) goto egl_failed;
    if (gpu.framebuffer != fb || gpu.generation != fb->generation) {
        hv_frame_cache_clear(&gpu.ramfb);
        gpu.framebuffer = fb;
        gpu.generation = fb->generation;
        clear_image();
        if (fb->dma_fd >= 0 && gpu.dmabuf_supported) import_frame(fb, NULL);
    }
    int path = gpu.image ? 1 : 0;
    int frame_index = -1;
    HvGpuBufferFrame copied_frame = {0};
    if (!path && fb->dma_fd >= 0 && gpu.get_native_buffer && gpu.import_image &&
        gpu.destroy_image && gpu.bind_image) {
        frame_index = available_frame();
        if (frame_index == -2) { draw->busy = 1; goto skip_frame; }
        if (frame_index < 0) goto release_context;
        int copied_result = hv_gpu_buffer_copy(fb, (unsigned)frame_index, &copied_frame);
        draw->copy_ticks = copied_frame.copy_ticks;
        draw->copy_wait_ticks = copied_frame.wait_ticks;
        if (copied_result == 0) { draw->busy = 2; goto skip_frame; }
        if (copied_result < 0) goto upload_frame;
        /* Vulkan has finished reading the source. Only slot-owned AHB is used below. */
        if (draw->release_source) draw->release_source(draw->opaque);
        if (!copied_frame.buffer ||
            !import_buffer(&gpu.frames[frame_index], copied_frame.buffer)) goto release_context;
        path = 2;
        gpu.next_frame = ((unsigned)frame_index + 1) % HV_GPU_BUFFER_COUNT;
        if (!gpu.reported_bridge) {
            fprintf(stderr, "display: VirtIO DMA-BUF copied by Vulkan and imported by EGL as Android buffer\n");
            gpu.reported_bridge = 1;
        }
    }
upload_frame:
    if (path) {
        glBindTexture(GL_TEXTURE_2D, path == 2 ? gpu.frames[frame_index].texture : gpu.shared);
    } else {
        uint32_t first = 0, end = fb->height;
        const uint8_t *pixels = fb->fb_host;
        uint32_t stride = fb->stride;
        if (!fb->virtio_scanout) {
            int changed = hv_frame_cache_update(&gpu.ramfb, pixels, fb->width, fb->height,
                stride, fb->fourcc, &first, &end);
            if (changed < 0) goto release_context;
            if (!changed) goto skip_frame;
            pixels = gpu.ramfb.pixels;
            stride = fb->width * 4;
        } else hv_frame_cache_clear(&gpu.ramfb);
        if (hv_frame_dma_read_sync(fb->dma_fd, 0) != 0) goto skip_frame;
        glBindTexture(GL_TEXTURE_2D, gpu.upload);
        glPixelStorei(GL_UNPACK_ROW_LENGTH, stride / 4);
        GLenum type = fb->fourcc == HV_FB_AB30 ? GL_UNSIGNED_INT_2_10_10_10_REV : GL_UNSIGNED_BYTE;
        if (gpu.upload_width != fb->width || gpu.upload_height != fb->height ||
            gpu.upload_fourcc != fb->fourcc) {
            GLint internal = fb->fourcc == HV_FB_AB30 ? GL_RGB10_A2 : GL_RGBA8;
            glTexImage2D(GL_TEXTURE_2D, 0, internal, fb->width, fb->height, 0,
                         GL_RGBA, type, pixels);
            gpu.upload_width = fb->width;
            gpu.upload_height = fb->height;
            gpu.upload_fourcc = fb->fourcc;
        } else {
            glTexSubImage2D(GL_TEXTURE_2D, 0, 0, first, fb->width, end - first,
                            GL_RGBA, type, pixels + (size_t)first * stride);
        }
        glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
        if (hv_frame_dma_read_sync(fb->dma_fd, 1) != 0) goto skip_frame;
        if (draw->release_source) draw->release_source(draw->opaque);
    }
    EGLint width = 0, height = 0;
    eglQuerySurface(gpu.display, gpu.surface, EGL_WIDTH, &width);
    eglQuerySurface(gpu.display, gpu.surface, EGL_HEIGHT, &height);
    glViewport(0, 0, width, height);
    glUseProgram(gpu.program);
    glUniform1i(gpu.convert, path != 1 && (fourcc == HV_FB_AR24 || fourcc == HV_FB_XR24));
    glDrawArrays(GL_TRIANGLES, 0, 3);
    if (path == 2) {
        gpu.frames[frame_index].released = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
        if (!gpu.frames[frame_index].released) goto release_context;
        glFlush();
    }
    GLenum error = glGetError();
    if (error == GL_NO_ERROR) return path;
    GPU_TRACE(GL_ERROR, error, generation, 0, 0, 0, 0);
    goto release_context;
skip_frame:
    eglMakeCurrent(gpu.display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    return -2;
release_context:
    eglMakeCurrent(gpu.display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    goto failed;
egl_failed:
    GPU_TRACE(EGL_ERROR, 1, eglGetError(), generation, 0, 0, 0);
failed:
    hv_android_gpu_surface_changed();
    gpu.window = window;
    gpu.failed = 1;
    return -1;
}

int hv_android_gpu_swap(void) {
    int okay = eglSwapBuffers(gpu.display, gpu.surface);
    if (!okay) GPU_TRACE(EGL_ERROR, 2, eglGetError(), gpu.generation, 0, 0, 0);
    eglMakeCurrent(gpu.display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    if (!okay) {
        ANativeWindow *window = gpu.window;
        hv_android_gpu_surface_changed();
        gpu.window = window;
        gpu.failed = 1;
    }
    return okay;
}
