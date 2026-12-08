package org.windowsios.android;

public final class GunyahCompatibilityTest {
    public static void main(String[] args) {
        assert GunyahCompatibility.isSm8650("sm8650");
        assert GunyahCompatibility.isSm8650(" SM8650-AB ");
        assert !GunyahCompatibility.isSm8650("SM8750");
        assert !GunyahCompatibility.isSm8650("SM86500");
        assert !GunyahCompatibility.isSm8650(null);
        assert GunyahCompatibility.advice("SM8650", "memory", 12).contains("kvcalloc");
        assert !GunyahCompatibility.advice("SM8650", "create", 12).contains("kvcalloc");
        assert !GunyahCompatibility.advice("SM8750", "memory", 12).contains("kvcalloc");
        assert GunyahCompatibility.advice("SM8650", "start", 22).contains("VMID");
        assert !GunyahCompatibility.advice("SM8650", "start", 13).contains("kvcalloc");
        assert GunyahCompatibility.advice("SM8650", "start", 25).contains("ABI");
        assert GunyahCompatibility.deviceNotice("SM8650").contains("空 VM");
        System.out.println("PASS: SM8650 matching and stage-specific non-diagnostic hints");
    }
}
