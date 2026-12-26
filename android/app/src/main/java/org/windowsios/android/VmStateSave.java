package org.windowsios.android;

import java.util.function.IntSupplier;
import java.util.function.Supplier;

final class VmStateSave {
    final String error;
    final int state;

    private VmStateSave(String error, int state) {
        this.error = error;
        this.state = state;
    }

    static VmStateSave capture(IntSupplier pauseState, Supplier<String> saveState) {
        if (pauseState.getAsInt() == 2) return new VmStateSave("", 2);
        String error = saveState.get();
        return new VmStateSave(error, pauseState.getAsInt());
    }

    boolean saved() {
        return error != null && error.isEmpty() && state == 2;
    }
}
