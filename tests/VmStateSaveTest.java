package org.windowsios.android;

public final class VmStateSaveTest {
    private static final class Backend {
        int state;
        int calls;
        int finalState;
        String error = "";

        Backend(int state, int finalState) {
            this.state = state;
            this.finalState = finalState;
        }

        String save() {
            calls++;
            state = finalState;
            return error;
        }

        VmStateSave capture() {
            return VmStateSave.capture(() -> state, this::save);
        }
    }

    public static void main(String[] arguments) {
        for (int initialState : new int[]{0, 1}) {
            Backend success = new Backend(initialState, 2);
            assert success.capture().saved();
            assert success.calls == 1;
            assert success.state == 2;

            Backend failed = new Backend(initialState, 1);
            failed.error = "3D resources cannot be serialized";
            VmStateSave failure = failed.capture();
            assert !failure.saved();
            assert failure.state == 1;
            assert failure.error.equals(failed.error);
            assert failed.calls == 1;
            assert failed.state == 1;

            for (String error : new String[]{"", null}) {
                Backend falseSuccess = new Backend(initialState, 1);
                falseSuccess.error = error;
                assert !falseSuccess.capture().saved();
                assert falseSuccess.state == 1;
            }
        }
        Backend saved = new Backend(2, 0);
        assert saved.capture().saved();
        assert saved.calls == 0;
        assert saved.state == 2;

        for (String error : new String[]{"disk write failed", null}) {
            Backend inconsistent = new Backend(0, 2);
            inconsistent.error = error;
            assert !inconsistent.capture().saved();
        }
        System.out.println("VmStateSave: PASS (running, suspended, already saved, failure and false success)");
    }
}
