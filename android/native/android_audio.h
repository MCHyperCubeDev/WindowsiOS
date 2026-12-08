#ifndef HV_ANDROID_AUDIO_H
#define HV_ANDROID_AUDIO_H
#include "hda.h"
int hv_android_audio_attach(HvHda *hda);
void hv_android_audio_suspend(int suspended);
void hv_android_audio_focus(int focused);
void hv_android_audio_shutdown(void);
#endif
