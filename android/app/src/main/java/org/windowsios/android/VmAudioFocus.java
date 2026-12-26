package org.windowsios.android;

import android.content.Context;
import android.media.AudioAttributes;
import android.media.AudioFocusRequest;
import android.media.AudioManager;

final class VmAudioFocus implements AutoCloseable {
    private final AudioManager manager;
    private final AudioFocusRequest request;

    VmAudioFocus(Context context) {
        manager = (AudioManager)context.getSystemService(Context.AUDIO_SERVICE);
        request = new AudioFocusRequest.Builder(AudioManager.AUDIOFOCUS_GAIN)
            .setAudioAttributes(new AudioAttributes.Builder().setUsage(AudioAttributes.USAGE_MEDIA)
                .setContentType(AudioAttributes.CONTENT_TYPE_MUSIC).build())
            .setOnAudioFocusChangeListener(change -> VmNative.audioFocus(change == AudioManager.AUDIOFOCUS_GAIN))
            .build();
        VmNative.audioFocus(manager.requestAudioFocus(request) == AudioManager.AUDIOFOCUS_REQUEST_GRANTED);
    }

    @Override public void close() {
        VmNative.audioFocus(false);
        manager.abandonAudioFocusRequest(request);
    }
}
