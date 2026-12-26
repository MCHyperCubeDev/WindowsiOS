package org.windowsios.android;

import android.view.Surface;

final class VmNative {
    static {
        System.loadLibrary("windowsandroid");
    }

    static native String run(String directory, long memoryMb, int cores, int jitMiB, boolean firmwareOnly,
                             String snapshotDirectory, String restoreSnapshot,
                             String gpuProtocol, int refreshHz,
                             String manufacturer, String model, String board, String soc,
                             String processor, String socManufacturer);
    static native void stop();
    static native String status();
    static native String debugState();
    static native String perfSample();
    /** [tid, runEpoch] pairs for active JIT vCPU threads; zero tid means inactive. */
    static native long[] vcpuAffinityThreads();
    static native boolean gpuTraceStart();
    static native String gpuTraceRead(boolean stop);
    static native int[][] videoOutputs();
    static native long dimensions();
    static native void surface(Surface surface);
    static native boolean draw();
    static native void waitForFrame();
    static native void pointer(double x, double y, int buttons, int wheel);
    static native void multitouch(int[] ids, int[] xs, int[] ys, int count);
    static native void key(int usage, boolean down);
    static native void releaseKeys();
    static native boolean inputReady();
    static native int keyboardLeds();
    static native int[] screens();
    static native void selectScreen(int id);
    static native void preferredResolution(int id, int width, int height);
    static native void audioFocus(boolean focused);
    static native int typeKey(int usage, boolean shifted);
    static native void power();
    static native String mountDrivers(String path);
    static native int pauseState();
    static native String setPaused(boolean pause);
    static native String saveState();
    static native void dnsPort(int port);
    static native String portForwards(int[] rules);
    static native int[] portForwardStates();
    static native String usbHostAttach(byte[] deviceDescriptor, byte[] configurationDescriptor,
                                       int interfaceNumber, int bulkIn, int bulkOut, int speed,
                                       UsbPrinterSession session);
    static native void usbHostDetach();
    static native boolean usbHostData(byte[] data);
}
