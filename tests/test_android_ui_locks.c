/* Exercise the real JNI entry points with renderer/device locks already held. */
#include "../android/native/android_vm.c"
#include <assert.h>
#include <signal.h>

static jint screen_values[HV_DISPLAY_SOURCES * 3];
static jsize screen_count;

static jintArray new_int_array(JNIEnv *env, jsize length) {
    (void)env;
    assert(length >= 0 && length <= (jsize)(sizeof screen_values / sizeof *screen_values));
    screen_count = length;
    return (jintArray)screen_values;
}

static void set_int_array(JNIEnv *env, jintArray array, jsize start, jsize length, const jint *values) {
    (void)env;
    assert(array == (jintArray)screen_values && start >= 0 && start + length <= screen_count);
    memcpy(screen_values + start, values, length * sizeof *values);
}

int main(void) {
    alarm(5); /* A regression must fail instead of hanging the test runner. */
    const struct JNINativeInterface functions = {
        .NewIntArray = new_int_array, .SetIntArrayRegion = set_int_array
    };
    JNIEnv env = &functions;
    static HvVirtioGpu gpu;
    static HvFbDisplay fb;
    static uint8_t pixel[4];
    pthread_mutex_init(&machine.dev_mu, NULL);
    pthread_mutex_init(&fb.mu, NULL);
    gpu.fb = &fb;
    gpu.vio.m = &machine;
    board.gpu = &gpu;
    fb.active = 1;
    fb.virtio_scanout = 1;
    fb.fb_host = pixel;
    fb.width = 1024;
    fb.height = 768;
    atomic_store(&ready, 1);
    atomic_store(&selected_output, 0);

    pthread_mutex_lock(&media_mutex);
    assert(!Java_org_windowsios_android_VmNative_screens(&env, NULL));
    assert(!Java_org_windowsios_android_VmNative_dimensions(&env, NULL));
    pthread_mutex_unlock(&media_mutex);
    pthread_mutex_lock(&fb.mu);
    assert(!Java_org_windowsios_android_VmNative_screens(&env, NULL));
    assert(!Java_org_windowsios_android_VmNative_dimensions(&env, NULL));
    pthread_mutex_unlock(&fb.mu);
    assert(Java_org_windowsios_android_VmNative_screens(&env, NULL));
    assert(screen_count == 3 && screen_values[0] == 0 &&
           screen_values[1] == 1024 && screen_values[2] == 768);
    assert(Java_org_windowsios_android_VmNative_dimensions(&env, NULL) == ((jlong)1024 << 32 | 768));
    fb.active = 0;
    assert(Java_org_windowsios_android_VmNative_screens(&env, NULL) && screen_count == 0);
    assert(!Java_org_windowsios_android_VmNative_dimensions(&env, NULL));

    pthread_mutex_lock(&machine.dev_mu);
    Java_org_windowsios_android_VmNative_preferredResolution(&env, NULL, 0, 1280, 720);
    assert(gpu.preferred_width[0] == 0);
    assert(pthread_mutex_trylock(&snapshot_mutex) == 0);
    pthread_mutex_unlock(&snapshot_mutex);
    pthread_mutex_unlock(&machine.dev_mu);
    Java_org_windowsios_android_VmNative_preferredResolution(&env, NULL, 0, 1280, 720);
    assert(gpu.preferred_width[0] == 1280 && gpu.preferred_height[0] == 720);
    Java_org_windowsios_android_VmNative_preferredResolution(&env, NULL, HV_DISPLAY_RAMFB, 1920, 1080);
    assert(gpu.preferred_width[0] == 1280 && gpu.preferred_height[0] == 720);
    atomic_store(&paused, 1);
    Java_org_windowsios_android_VmNative_preferredResolution(&env, NULL, 0, 1920, 1080);
    assert(gpu.preferred_width[0] == 1280);
    atomic_store(&paused, 0);

    atomic_store(&selected_output, 42);
    pthread_mutex_lock(&display_mutex);
    Java_org_windowsios_android_VmNative_selectScreen(&env, NULL, 0);
    Java_org_windowsios_android_VmNative_selectScreen(&env, NULL, HV_DISPLAY_SOURCES);
    assert(atomic_load(&selected_output) == 0);
    Java_org_windowsios_android_VmNative_selectScreen(&env, NULL, HV_DISPLAY_RAMFB);
    assert(atomic_load(&selected_output) == HV_DISPLAY_RAMFB);
    pthread_mutex_unlock(&display_mutex);
    pthread_mutex_destroy(&fb.mu);
    pthread_mutex_destroy(&machine.dev_mu);
    alarm(0);
    puts("Android UI lock contention: PASS");
    return 0;
}
