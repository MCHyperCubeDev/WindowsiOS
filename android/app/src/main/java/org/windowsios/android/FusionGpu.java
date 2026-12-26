package org.windowsios.android;

import android.view.Surface;

/** Private GPU presenter. This interface accepts allocation descriptors, never pixel arrays. */
final class FusionGpu {
    static { System.loadLibrary("fusiongpu"); }
    static native long attach(Surface surface);
    static native boolean draw(long presenter, int fd, int width, int height, int stride, int fourcc, int offset);
    static native void detach(long presenter);
}
