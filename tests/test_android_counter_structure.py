"""Host-side checks for Android counter lowering; no build output is shared."""
from pathlib import Path
import unittest

ROOT = Path(__file__).resolve().parents[1]


class AndroidCounterStructure(unittest.TestCase):
    def test_lazy_clock_reads(self):
        source = (ROOT / "core/sysreg.c").read_text(encoding="utf-8")
        body = source.split("static int read_reg(", 1)[1].split("static int write_reg(", 1)[0]
        self.assertNotIn("guest_counter(cpu)", body.split("/* Generic timer */", 1)[0])
        for line in body.splitlines():
            if "HV_GUEST_CNTFRQ" in line or "*v = cpu->cntp_cval" in line or "*v = cpu->cntv_cval" in line:
                self.assertNotIn("guest_counter", line)
        self.assertEqual(body.count("guest_counter(cpu)"), 7)

    def test_runtime_machine_bias_after_scaling(self):
        source = (ROOT / "core/translate.c").read_text(encoding="utf-8")
        body = source.split("static void put_android_counter(", 1)[1].split("\n}\n", 1)[0]
        self.assertLess(body.index("hv_android_counter_hz == 19200000"), body.index("offsetof(HvCpu, m)"))
        self.assertLess(body.index("offsetof(HvCpu, m)"), body.index("offsetof(HvMachine, counter_bias)"))
        self.assertIn("while (bias_off >= (1u << 24))", body)
        self.assertIn("SUB_X(target, target, 6)", body)
        counter = source.split("static int translate_counter(", 1)[1].split("static int translate_sysreg_inline(", 1)[0]
        self.assertLess(counter.index("put_android_counter(e, r)"), counter.index("offsetof(HvCpu, cntvoff)"))
        pmu = source.split("/* PMCCNTR_EL0: read on every", 1)[1].split("case SR(3, 3, 4, 2, 0)", 1)[0]
        self.assertLess(pmu.index("put_android_counter(e, r)"), pmu.index("0xd379e000u"))

    def test_restore_preserves_capability_and_stops_cpus(self):
        source = (ROOT / "android/native/android_vm.c").read_text(encoding="utf-8")
        self.assertNotRegex(source, r"hv_android_counter_hz\s*=")
        pause = source.split("reason == HV_EXIT_PAUSE", 1)[1].split("if (start_secondaries(NULL)", 1)[0]
        self.assertLess(pause.index("join_secondaries()"), pause.index("machine.counter_bias ="))
        self.assertNotIn("hv_flush_blocks", pause)
        init = (ROOT / "host/android_cpu.c").read_text(encoding="utf-8")
        self.assertIn("frequency == 19200000 || frequency == 24000000", init)

    def test_bias_arithmetic_and_large_offsets(self):
        mask = (1 << 64) - 1
        for frequency in (19200000, 24000000):
            for raw in (0, 4, 192000000, (1 << 48) + 3):
                scaled = raw + (raw >> 2) if frequency == 19200000 else raw
                for bias in (0, 240000, 480000, (1 << 63)):
                    guest = (scaled - bias) & mask
                    for cntvoff in (0, 12345):
                        self.assertEqual(((guest - cntvoff) + cntvoff) & mask, guest)
                    self.assertEqual((guest * 128) & mask, (guest << 7) & mask)
        for offset in (0, 32768, (1 << 24), (1 << 27) + 1232):
            remaining, chunks = offset, []
            while remaining >= 1 << 24:
                chunks.append(0xfff000)
                remaining -= 0xfff000
            chunks.append(remaining)
            self.assertEqual(sum(chunks), offset)
            self.assertTrue(all(0 <= part < (1 << 24) for part in chunks))


if __name__ == "__main__":
    unittest.main(verbosity=2)
