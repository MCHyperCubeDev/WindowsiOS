package org.windowsios.android;

import android.media.AudioAttributes;
import android.media.AudioFormat;
import android.media.AudioTrack;

final class SilentAudio implements AutoCloseable {
    private final AudioTrack track;

    SilentAudio() {
        byte[] silence = new byte[32000];
        track = new AudioTrack.Builder()
            .setAudioAttributes(new AudioAttributes.Builder()
                .setUsage(AudioAttributes.USAGE_MEDIA)
                .setContentType(AudioAttributes.CONTENT_TYPE_MUSIC).build())
            .setAudioFormat(new AudioFormat.Builder().setSampleRate(16000)
                .setEncoding(AudioFormat.ENCODING_PCM_16BIT)
                .setChannelMask(AudioFormat.CHANNEL_OUT_MONO).build())
            .setTransferMode(AudioTrack.MODE_STATIC)
            .setBufferSizeInBytes(silence.length).build();
        try {
            if (track.write(silence, 0, silence.length) != silence.length ||
                track.setLoopPoints(0, silence.length / 2, -1) != AudioTrack.SUCCESS)
                throw new IllegalStateException("Cannot start silent audio loop");
            track.play();
        } catch (RuntimeException exception) {
            track.release();
            throw exception;
        }
    }

    @Override public void close() {
        track.release();
    }
}
