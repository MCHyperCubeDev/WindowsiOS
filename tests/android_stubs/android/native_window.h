#ifndef HV_TEST_ANDROID_NATIVE_WINDOW_H
#define HV_TEST_ANDROID_NATIVE_WINDOW_H

/* Host EGL tests replace only the Android window with a real EGL pbuffer. */
typedef struct ANativeWindow {
    int width, height;
} ANativeWindow;

#endif
