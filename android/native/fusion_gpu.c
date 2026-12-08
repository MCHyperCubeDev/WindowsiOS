#include "gpu_buffer.h"
#include <jni.h>
#include <android/native_window_jni.h>
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>
#include <stdlib.h>
#include <stdint.h>
#include <pthread.h>

typedef struct {
    ANativeWindow *window;
    EGLSurface surface;
} FusionPresenter;

static pthread_mutex_t mutex = PTHREAD_MUTEX_INITIALIZER;
static EGLDisplay display;
static EGLContext context;
static EGLConfig config;
static GLuint program, texture;
static GLint convert;
static PFNEGLCREATEIMAGEKHRPROC create_image;
static PFNEGLDESTROYIMAGEKHRPROC destroy_image;
static PFNEGLGETNATIVECLIENTBUFFERANDROIDPROC native_buffer;
static void (*bind_image)(GLenum, EGLImageKHR);

static GLuint shader(GLenum type, const char *text) {
    GLuint result = glCreateShader(type);
    glShaderSource(result, 1, &text, NULL); glCompileShader(result);
    GLint okay = 0; glGetShaderiv(result, GL_COMPILE_STATUS, &okay);
    if (!okay) { glDeleteShader(result); return 0; }
    return result;
}

JNIEXPORT jlong JNICALL
Java_org_windowsios_android_FusionGpu_attach(JNIEnv *env, jclass type, jobject surface) {
    (void)type;
    if (!surface) return 0;
    pthread_mutex_lock(&mutex);
    FusionPresenter *presenter = calloc(1, sizeof(*presenter));
    if (!presenter) goto done;
    presenter->window = ANativeWindow_fromSurface(env, surface);
    if (!presenter->window) goto fail;
    if (!display) {
        display = eglGetDisplay(EGL_DEFAULT_DISPLAY);
        EGLint attrs[] = {EGL_SURFACE_TYPE, EGL_WINDOW_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT_KHR,
            EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_NONE};
        EGLint count = 0, ctx_attrs[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
        if (!display || !eglInitialize(display, NULL, NULL) || !eglBindAPI(EGL_OPENGL_ES_API) ||
            !eglChooseConfig(display, attrs, &config, 1, &count) || !count) goto fail;
        context = eglCreateContext(display, config, EGL_NO_CONTEXT, ctx_attrs);
        if (!context) goto fail;
    }
    presenter->surface = eglCreateWindowSurface(display, config, presenter->window, NULL);
    if (!presenter->surface) goto fail;
    if (!program) {
        if (!eglMakeCurrent(display, presenter->surface, presenter->surface, context)) goto fail;
        const char *vs = "#version 300 es\nout vec2 uv;void main(){vec2 p=vec2((gl_VertexID<<1)&2,gl_VertexID&2);"
            "uv=vec2(p.x,1.0-p.y);gl_Position=vec4(2.0*p-1.0,0,1);}";
        const char *fs = "#version 300 es\nprecision mediump float;in vec2 uv;out vec4 outColor;"
            "uniform sampler2D pixels;uniform bool convert;void main(){vec4 c=texture(pixels,uv);"
            "outColor=vec4(convert?c.bgr:c.rgb,1.0);}";
        GLuint vertex = shader(GL_VERTEX_SHADER, vs), fragment = shader(GL_FRAGMENT_SHADER, fs);
        if (!vertex || !fragment) goto fail;
        program = glCreateProgram(); glAttachShader(program, vertex); glAttachShader(program, fragment);
        glLinkProgram(program); glDeleteShader(vertex); glDeleteShader(fragment);
        GLint linked = 0; glGetProgramiv(program, GL_LINK_STATUS, &linked);
        if (!linked) goto fail;
        convert = glGetUniformLocation(program, "convert");
        glGenTextures(1, &texture);
        create_image = (PFNEGLCREATEIMAGEKHRPROC)eglGetProcAddress("eglCreateImageKHR");
        destroy_image = (PFNEGLDESTROYIMAGEKHRPROC)eglGetProcAddress("eglDestroyImageKHR");
        native_buffer = (PFNEGLGETNATIVECLIENTBUFFERANDROIDPROC)eglGetProcAddress("eglGetNativeClientBufferANDROID");
        bind_image = (void (*)(GLenum, EGLImageKHR))eglGetProcAddress("glEGLImageTargetTexture2DOES");
        eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        if (!create_image || !destroy_image || !native_buffer || !bind_image) goto fail;
    }
    goto done;
fail:
    eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    if (presenter->surface) eglDestroySurface(display, presenter->surface);
    if (presenter->window) ANativeWindow_release(presenter->window);
    free(presenter); presenter = NULL;
done:
    pthread_mutex_unlock(&mutex);
    return (jlong)(uintptr_t)presenter;
}

JNIEXPORT jboolean JNICALL
Java_org_windowsios_android_FusionGpu_draw(JNIEnv *env, jclass type, jlong handle, jint fd,
    jint width, jint height, jint stride, jint fourcc, jint offset) {
    (void)env; (void)type;
    if (!handle || fd < 0 || width <= 0 || height <= 0 || width > 4096 || height > 4096 ||
        stride < width * 4 || offset < 0 || (fourcc != HV_FB_AR24 && fourcc != HV_FB_AB24)) return JNI_FALSE;
    pthread_mutex_lock(&mutex);
    FusionPresenter *presenter = (FusionPresenter *)(uintptr_t)handle;
    int okay = 0;
    HvFbDisplay source = {.width = (uint32_t)width, .height = (uint32_t)height, .stride = (uint32_t)stride,
        .fourcc = (uint32_t)fourcc, .dma_fd = fd, .dma_offset = (uint32_t)offset};
    HvGpuBufferFrame frame;
    if (hv_gpu_buffer_copy(&source, 0, &frame) != 1 || !frame.buffer ||
        !eglMakeCurrent(display, presenter->surface, presenter->surface, context)) goto done;
    EGLClientBuffer native = native_buffer(frame.buffer);
    EGLImageKHR image = create_image(display, EGL_NO_CONTEXT, EGL_NATIVE_BUFFER_ANDROID, native, NULL);
    if (!image) goto done;
    glBindTexture(GL_TEXTURE_2D, texture);
    bind_image(GL_TEXTURE_2D, image);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glViewport(0, 0, ANativeWindow_getWidth(presenter->window), ANativeWindow_getHeight(presenter->window));
    glUseProgram(program); glUniform1i(convert, fourcc == HV_FB_AR24);
    glDrawArrays(GL_TRIANGLES, 0, 3);
    okay = glGetError() == GL_NO_ERROR && eglSwapBuffers(display, presenter->surface);
    /* The producer receives an ACK only after all GPU readers have finished. */
    glFinish(); destroy_image(display, image);
done:
    eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    pthread_mutex_unlock(&mutex);
    return okay ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT void JNICALL
Java_org_windowsios_android_FusionGpu_detach(JNIEnv *env, jclass type, jlong handle) {
    (void)env; (void)type;
    if (!handle) return;
    pthread_mutex_lock(&mutex);
    FusionPresenter *presenter = (FusionPresenter *)(uintptr_t)handle;
    eglDestroySurface(display, presenter->surface);
    ANativeWindow_release(presenter->window); free(presenter);
    pthread_mutex_unlock(&mutex);
}
