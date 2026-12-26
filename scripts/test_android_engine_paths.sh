#!/bin/sh
set -eu
cd "$(dirname "$0")/.."
out=build/android/engine-paths-20261128
mkdir -p "$out/objects"
mkdir -p .cache/android/tmp-engine
export TMPDIR="$PWD/.cache/android/tmp-engine"
cc=aarch64-linux-gnu-gcc
flags='-std=gnu11 -D_GNU_SOURCE -O2 -g -Wall -Wextra -ffixed-x18 -D__ANDROID__ -Dpthread_cond_timedwait_monotonic_np=pthread_cond_timedwait -Icore -Ihost -Idevices -Iandroid/native -Ibuild/nvme-async-validation/include'
objects=
for file in core/classify.c core/operands.c core/translate.c core/dispatch.c core/memop.c core/mem_profile.c core/exception.c core/sysreg.c core/machine.c core/window.c host/jit_region.c host/enter.S host/android_cpu.c; do
    object="$out/objects/$(basename "$file").o"
    objects="$objects $object"
    case "$file" in
        core/exception.c|core/window.c) "$cc" $flags -mgeneral-regs-only -c "$file" -o "$object" ;;
        *) "$cc" $flags -c "$file" -o "$object" ;;
    esac
done
"$cc" $flags -mgeneral-regs-only -c core/mmu.c -o "$out/objects/mmu.c.o"
for test in ${*:-test_fill_compaction test_stash_restore test_window_refill test_alignment test_memory_runs test_native_mapping test_jit_fastpaths test_mmu test_mmu_geometry test_android_smp test_group_replay test_memory_profile}; do
    "$cc" $flags "tests/$test.c" $objects "$out/objects/mmu.c.o" -pthread -ldl -lm -latomic -o "$out/$test"
    limit=240
    if test "$test" = test_memory_runs; then limit=720; fi
    set +e
    timeout "$limit" build/host-io/qemu-user/runtime/usr/bin/qemu-aarch64 -L /usr/aarch64-linux-gnu "$out/$test" > "$out/$test.log" 2>&1
    status=$?
    set -e
    tail -n 14 "$out/$test.log"
    if test "$status" -ne 0; then exit "$status"; fi
done
