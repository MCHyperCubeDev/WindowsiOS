#include "android_audio.h"
#include <aaudio/AAudio.h>
#include <android/log.h>
#include <pthread.h>
#include <stdatomic.h>
#include <string.h>
#include <time.h>

static struct {
    HvHda *hda;
    pthread_t worker;
    int attached;
    _Atomic int running, stopping, suspended, disconnected;
} audio;
static _Atomic int focused = 1;

static aaudio_data_callback_result_t render(AAudioStream *stream, void *opaque,
                                            void *buffer, int32_t frames) {
    (void)stream;
    HvHda *hda = opaque;
    uint32_t bytes = (uint32_t)frames * 4;
    if (atomic_load(&audio.suspended) || !atomic_load(&focused)) memset(buffer, 0, bytes);
    else hv_hda_pull_playback(hda, buffer, bytes);
    return AAUDIO_CALLBACK_RESULT_CONTINUE;
}

static void disconnected(AAudioStream *stream, void *opaque, aaudio_result_t error) {
    (void)stream; (void)opaque; (void)error;
    /* Closing a stream inside its error callback can deadlock. */
    atomic_store(&audio.disconnected, 1);
}

static int start_output(void *opaque, unsigned channels, unsigned rate) {
    (void)opaque;
    if (channels != 2 || (rate != 44100 && rate != 48000)) return -1;
    atomic_store(&audio.running, 1);
    return 0;
}

static void stop_output(void *opaque) {
    (void)opaque;
    atomic_store(&audio.running, 0);
}

static void *playback(void *opaque) {
    HvHda *hda = opaque;
    AAudioStream *stream = NULL;
    unsigned rate = 0;
    int retry = 0;
    while (!atomic_load(&audio.stopping)) {
        unsigned requested_rate = atomic_load(&hda->out_rate_hz);
        int play = atomic_load(&audio.running) && !atomic_load(&audio.suspended) && atomic_load(&focused);
        if (stream && (!play || requested_rate != rate || atomic_exchange(&audio.disconnected, 0))) {
            AAudioStream_requestStop(stream);
            AAudioStream_close(stream);
            stream = NULL;
            atomic_store(&hda->tx_consumed, atomic_load(&hda->tx_written));
        }
        if (!stream && play && !retry) {
            AAudioStreamBuilder *builder = NULL;
            aaudio_result_t result = AAudio_createStreamBuilder(&builder);
            if (result == AAUDIO_OK) {
                AAudioStreamBuilder_setDirection(builder, AAUDIO_DIRECTION_OUTPUT);
                AAudioStreamBuilder_setSharingMode(builder, AAUDIO_SHARING_MODE_SHARED);
                AAudioStreamBuilder_setPerformanceMode(builder, AAUDIO_PERFORMANCE_MODE_LOW_LATENCY);
                AAudioStreamBuilder_setUsage(builder, AAUDIO_USAGE_MEDIA);
                AAudioStreamBuilder_setContentType(builder, AAUDIO_CONTENT_TYPE_MUSIC);
                AAudioStreamBuilder_setFormat(builder, AAUDIO_FORMAT_PCM_I16);
                AAudioStreamBuilder_setChannelCount(builder, 2);
                AAudioStreamBuilder_setSampleRate(builder, requested_rate);
                AAudioStreamBuilder_setDataCallback(builder, render, hda);
                AAudioStreamBuilder_setErrorCallback(builder, disconnected, NULL);
                atomic_store(&audio.disconnected, 0);
                result = AAudioStreamBuilder_openStream(builder, &stream);
                AAudioStreamBuilder_delete(builder);
                if (result == AAUDIO_OK) {
                    rate = requested_rate;
                    int32_t burst = AAudioStream_getFramesPerBurst(stream);
                    if (burst > 0) AAudioStream_setBufferSizeInFrames(stream, burst * 3);
                    atomic_store(&hda->tx_consumed, atomic_load(&hda->tx_written));
                    result = AAudioStream_requestStart(stream);
                }
            }
            if (result != AAUDIO_OK) {
                __android_log_print(ANDROID_LOG_WARN, "WindowsARM64", "Stereo audio: %s", AAudio_convertResultToText(result));
                if (stream) AAudioStream_close(stream);
                stream = NULL;
                retry = 100;
            }
        }
        if (!stream) atomic_store(&hda->tx_consumed, atomic_load(&hda->tx_written));
        if (retry) retry--;
        struct timespec delay = {0, 10000000};
        nanosleep(&delay, NULL);
    }
    if (stream) {
        AAudioStream_requestStop(stream);
        AAudioStream_close(stream);
    }
    return NULL;
}

int hv_android_audio_attach(HvHda *hda) {
    if (!hda || audio.attached) return -1;
    audio.hda = hda;
    atomic_store(&audio.stopping, 0);
    atomic_store(&audio.running, 0);
    atomic_store(&audio.suspended, 0);
    for (int i = HV_HDA_ISS; i < HV_HDA_NSTREAMS; i++)
        if (hda->st[i].running) {
            uint16_t format = hda->st[i].fmt;
            unsigned rate = ((format & (1u << 14)) ? 44100u : 48000u) *
                (((format >> 11) & 7u) + 1u) / (((format >> 8) & 7u) + 1u);
            atomic_store(&hda->out_rate_hz, rate);
            atomic_store(&hda->out_channels, (format & 15u) + 1u);
            start_output(hda, (format & 15u) + 1u, rate);
        }
    if (pthread_create(&audio.worker, NULL, playback, hda)) return -1;
    audio.attached = 1;
    hda->backend = (HvHdaBackend){.start_out = start_output, .stop_out = stop_output, .opaque = hda};
    return 0;
}

void hv_android_audio_suspend(int suspended) { atomic_store(&audio.suspended, suspended); }
void hv_android_audio_focus(int value) { atomic_store(&focused, value); }

void hv_android_audio_shutdown(void) {
    if (!audio.attached) return;
    atomic_store(&audio.stopping, 1);
    pthread_join(audio.worker, NULL);
    audio.hda->backend = (HvHdaBackend){0};
    audio.hda = NULL;
    audio.attached = 0;
}
