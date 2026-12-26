#ifndef HV_ANDROID_CPU_H
#define HV_ANDROID_CPU_H

#include <stddef.h>
#include <stdint.h>

/* Host capability, initialized by pthread_once before workers start. Restore
   changes machine.counter_bias with all vCPUs stopped, never this frequency. */
extern uint64_t hv_android_counter_hz;

int hv_android_cpu_check(char *error, size_t capacity);
/* Best effort: keeps vCPUs on the fastest cluster, leaving the little cores to I/O and the
   UI. Call from the vCPU thread itself (it sets that thread's affinity). */
void hv_android_prepare_cpu_thread(int count, unsigned index);
uint64_t hv_android_isar0(void);
uint64_t hv_android_isar1(void);

#endif
