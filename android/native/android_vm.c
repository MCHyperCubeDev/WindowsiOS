#include "android_audio.h"
#include <android/log.h>
#include <android/native_window_jni.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <jni.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <unistd.h>

#include "android_cpu.h"
#include "android_net.h"
#include "android_memory.h"
#include "disk_lock.h"
#include "disk_overlay.h"
#include "dispatch.h"
#include "framebuffer.h"
#include "display_sources.h"
#include "gpu_trace.h"
#include "gpu_present.h"
#include "guest_suspend.h"
#include "live_snapshot.h"
#include "platform.h"
#include "sysreg.h"
#include "translate.h"
#include "jit_profile.h"
#include "winvirt.h"

static HvMachine machine;
static HvCpu cpus[HV_MAX_CPUS];
static HvWinVirt board;
static HvDisk disk = {.fd = -1};
static int storage_lock = -1;
static HvDisk installer = {.fd = -1};
static HvDisk drivers = {.fd = -1};
static pthread_mutex_t media_mutex = PTHREAD_MUTEX_INITIALIZER;
static int disk_boot;
static _Atomic int stopping;
static _Atomic int ready;
static _Atomic unsigned selected_output = HV_DISPLAY_RAMFB;
static HvFbDisplay ramfb_output = {.mu = PTHREAD_MUTEX_INITIALIZER, .dma_fd = -1};
static int started;
static _Atomic int gpu_protocol_venus;
static int ncpus = 4;
static pthread_t secondary_threads[HV_MAX_CPUS];
static pthread_mutex_t display_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t display_stats_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t status_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t snapshot_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t snapshot_finished = PTHREAD_COND_INITIALIZER;
static pthread_cond_t pause_continue = PTHREAD_COND_INITIALIZER;
enum { SNAPSHOT_SUSPEND = 1, SNAPSHOT_RESUME = 2, SNAPSHOT_SAVE = 3 };
static int snapshot_request;
static int snapshot_busy;
static _Atomic int paused; /* 1: in memory, 2: also saved to disk */
static HvGuestSuspend guest_suspend;
static char snapshot_error[1024];
static ANativeWindow *window;
static uint64_t presented_frames;
static uint64_t last_presented_update, last_presented_generation, skipped_frames;
static const HvFbDisplay *last_presented_fb;
static uint64_t draw_ticks, swap_ticks, draw_attempts, submit_failures;
static uint64_t display_lock_wait_ticks, display_lock_hold_ticks, display_lock_hold_max_ticks;
static uint64_t display_copy_ticks, display_copy_wait_ticks, display_copy_wait_max_ticks;
static uint64_t display_slot_busy, display_producer_busy;
static uint64_t display_waits, display_event_wakes, display_wait_timeouts, display_wait_ticks;
static uint64_t display_observed_sequence;
static _Atomic clockid_t vcpu_clocks[HV_MAX_CPUS];
/* Published only while a thread is inside hv_run. Epoch changes on resume as
 * well as thread recreation, so a Root affinity controller can reapply once. */
static _Atomic int vcpu_tids[HV_MAX_CPUS];
static _Atomic uint64_t vcpu_affinity_epochs[HV_MAX_CPUS];
static int presented_update_valid;
static const char *present_path = "none";
static char status_text[512] = "正在准备虚拟机…";
static FILE *serial_file;
static char serial_line[1024];
static size_t serial_length;
static void status_set(const char *message);
static pthread_mutex_t usb_jni_mutex = PTHREAD_MUTEX_INITIALIZER;
static JavaVM *usb_java_vm;
static jobject usb_java_session;
static jmethodID usb_java_control;
static jmethodID usb_java_bulk;
static uint64_t usb_control_calls;
static uint64_t usb_bulk_calls;
static uint64_t usb_bulk_bytes;
static uint64_t usb_bulk_failures;

#define USB_CONTROL_TIMEOUT_MS 5000
#define USB_BULK_TIMEOUT_MS 15000

static void snapshot_progress(const char *stage, uint64_t done, uint64_t total) {
    if (done != total && (done & ((64ull << 20) - 1))) return;
    char text[256];
    snprintf(text, sizeof text, "%s… %llu / %llu MiB", stage,
        (unsigned long long)(done >> 20), (unsigned long long)(total >> 20));
    status_set(text);
}

static void poll_guest(void) {
    hv_android_net_poll();
    int previous = guest_suspend.state;
    hv_guest_suspend_poll(&guest_suspend, hv_counter());
    if (guest_suspend.state == HV_GUEST_IDLE && board.gpu_resume_required) {
        board.gpu_resume_required = 0;
        __android_log_write(ANDROID_LOG_INFO, "WindowsARM64", "Guest GPU enabled; Windows redraw requested");
    }
    if (guest_suspend.state == HV_GUEST_RESUME_FAILED && previous != HV_GUEST_RESUME_FAILED) {
        char message[200];
        snprintf(message, sizeof message, "Windows 已继续，但显卡重新启用失败（%u）。请检查客体暂停助手。", guest_suspend.error);
        status_set(message);
    }
}

static int run_vcpu(HvCpu *cpu) {
    clockid_t clock;
    if (!pthread_getcpuclockid(pthread_self(), &clock))
        atomic_store(&vcpu_clocks[cpu->index], clock);
    char thread_name[16];
    snprintf(thread_name, sizeof thread_name, "win-vcpu-%u", cpu->index);
    prctl(PR_SET_NAME, thread_name, 0, 0, 0);
    atomic_fetch_add_explicit(&vcpu_affinity_epochs[cpu->index], 1, memory_order_relaxed);
    atomic_store_explicit(&vcpu_tids[cpu->index], (int)syscall(__NR_gettid), memory_order_release);
    int reason = hv_run(cpu);
    atomic_store_explicit(&vcpu_tids[cpu->index], 0, memory_order_release);
    atomic_store(&vcpu_clocks[cpu->index], 0);
    return reason;
}

JNIEXPORT jlongArray JNICALL Java_org_windowsios_android_VmNative_vcpuAffinityThreads(
    JNIEnv *env, jclass type) {
    (void)type;
    jlong data[HV_MAX_CPUS * 2] = {0};
    for (unsigned index = 0; index < HV_MAX_CPUS; index++) {
        int tid = atomic_load_explicit(&vcpu_tids[index], memory_order_acquire);
        uint64_t epoch = atomic_load_explicit(&vcpu_affinity_epochs[index], memory_order_relaxed);
        /* A racing exit publishes 0; never pair a new epoch with an old tid. */
        int confirm = atomic_load_explicit(&vcpu_tids[index], memory_order_acquire);
        if (tid > 0 && tid == confirm) {
            data[index * 2] = tid;
            data[index * 2 + 1] = (jlong)epoch;
        }
    }
    jlongArray result = (*env)->NewLongArray(env, HV_MAX_CPUS * 2);
    if (result) (*env)->SetLongArrayRegion(env, result, 0, HV_MAX_CPUS * 2, data);
    return result;
}

static void serial_output(void *opaque, uint8_t character) {
    (void)opaque;
    if (serial_file) fputc(character, serial_file);
    if (character == '\r') return;
    if (character != '\n') serial_line[serial_length++] = (char)character;
    if (character == '\n' || serial_length == sizeof serial_line - 1) {
        serial_line[serial_length] = '\0';
        __android_log_write(ANDROID_LOG_INFO, "WindowsUEFI", serial_line);
        if (strstr(serial_line, "Synchronous Exception"))
            status_set("UEFI 在初始化画面前发生异常，请查看 uefi-debug.log");
        serial_length = 0;
    }
}

static void status_set(const char *message) {
    pthread_mutex_lock(&status_mutex);
    snprintf(status_text, sizeof status_text, "%s", message);
    pthread_mutex_unlock(&status_mutex);
    __android_log_write(ANDROID_LOG_INFO, "WindowsARM64", message);
}

static JNIEnv *usb_java_env(int *detach) {
    JNIEnv *env = NULL;
    *detach = 0;
    if (!usb_java_vm) return NULL;
    jint status = (*usb_java_vm)->GetEnv(usb_java_vm, (void **)&env, JNI_VERSION_1_6);
    if (status == JNI_EDETACHED) {
        if ((*usb_java_vm)->AttachCurrentThread(usb_java_vm, &env, NULL) != JNI_OK) return NULL;
        *detach = 1;
    } else if (status != JNI_OK) {
        return NULL;
    }
    return env;
}

static void usb_java_exception(JNIEnv *env, const char *operation) {
    if (!(*env)->ExceptionCheck(env)) return;
    (*env)->ExceptionDescribe(env);
    (*env)->ExceptionClear(env);
    __android_log_print(ANDROID_LOG_WARN, "WindowsARM64", "Android USB %s failed", operation);
}

static int android_usb_control(void *opaque, uint8_t request_type, uint8_t request,
                               uint16_t value, uint16_t index, uint8_t *data, uint16_t length) {
    (void)opaque;
    pthread_mutex_lock(&usb_jni_mutex);
    if (!usb_java_session || !usb_java_control) {
        pthread_mutex_unlock(&usb_jni_mutex);
        return -1;
    }
    int should_detach;
    JNIEnv *env = usb_java_env(&should_detach);
    if (!env) {
        pthread_mutex_unlock(&usb_jni_mutex);
        return -1;
    }
    int result = -1;
    jbyteArray input = (*env)->NewByteArray(env, length);
    if (input && length && !(request_type & 0x80))
        (*env)->SetByteArrayRegion(env, input, 0, length, (const jbyte *)data);
    if (input && !(*env)->ExceptionCheck(env)) {
        jobject output = (*env)->CallObjectMethod(env, usb_java_session, usb_java_control,
            (jint)request_type, (jint)request, (jint)value, (jint)index, input,
            (jint)length, (jint)USB_CONTROL_TIMEOUT_MS);
        if (output) {
            jsize actual = (*env)->GetArrayLength(env, output);
            if (actual <= length && (request_type & 0x80) && actual)
                (*env)->GetByteArrayRegion(env, output, 0, actual, (jbyte *)data);
            if (!(*env)->ExceptionCheck(env) && actual <= length) result = (int)actual;
            (*env)->DeleteLocalRef(env, output);
        }
    }
    usb_java_exception(env, "control transfer");
    uint64_t call = ++usb_control_calls;
    if (result < 0 || call <= 24) {
        __android_log_print(result < 0 ? ANDROID_LOG_WARN : ANDROID_LOG_INFO, "WindowsARM64",
            "USB control%s: type=0x%02x request=0x%02x value=0x%04x index=0x%04x "
            "length=%u result=%d call=%llu",
            result < 0 ? " failed" : "", request_type, request, value, index, length, result,
            (unsigned long long)call);
    }
    if (input) (*env)->DeleteLocalRef(env, input);
    if (should_detach) (*usb_java_vm)->DetachCurrentThread(usb_java_vm);
    pthread_mutex_unlock(&usb_jni_mutex);
    return result;
}

static int android_usb_bulk(void *opaque, uint8_t endpoint, const uint8_t *data, uint16_t length) {
    (void)opaque;
    pthread_mutex_lock(&usb_jni_mutex);
    if (!usb_java_session || !usb_java_bulk) {
        pthread_mutex_unlock(&usb_jni_mutex);
        return -1;
    }
    int should_detach;
    JNIEnv *env = usb_java_env(&should_detach);
    if (!env) {
        pthread_mutex_unlock(&usb_jni_mutex);
        return -1;
    }
    jbyteArray input = (*env)->NewByteArray(env, length);
    if (input && length)
        (*env)->SetByteArrayRegion(env, input, 0, length, (const jbyte *)data);
    int result = -1;
    if (input && !(*env)->ExceptionCheck(env)) {
        jint sent = (*env)->CallIntMethod(env, usb_java_session, usb_java_bulk,
            (jint)endpoint, input, (jint)length, (jint)USB_BULK_TIMEOUT_MS);
        if (!(*env)->ExceptionCheck(env) && sent > 0 && sent <= length) result = sent;
    }
    usb_java_exception(env, "bulk OUT transfer");
    uint64_t call = ++usb_bulk_calls;
    if (result > 0) usb_bulk_bytes += (uint64_t)result;
    else usb_bulk_failures++;
    if (result <= 0 || call <= 8 || (call & 1023u) == 0) {
        __android_log_print(result <= 0 ? ANDROID_LOG_WARN : ANDROID_LOG_INFO, "WindowsARM64",
            "USB bulk%s: endpoint=0x%02x length=%u result=%d call=%llu total=%llu failed=%llu",
            result <= 0 ? " OUT failed" : " OUT", endpoint, length, result,
            (unsigned long long)call, (unsigned long long)usb_bulk_bytes,
            (unsigned long long)usb_bulk_failures);
    }
    if (input) (*env)->DeleteLocalRef(env, input);
    if (should_detach) (*usb_java_vm)->DetachCurrentThread(usb_java_vm);
    pthread_mutex_unlock(&usb_jni_mutex);
    return result;
}

static void *kick_thread(void *unused) {
    (void)unused;
    while (!atomic_load(&stopping)) {
        if (!atomic_load(&paused)) hv_cpu_wake(&cpus[0]);
        usleep(4000);
    }
    return NULL;
}

static void *secondary_thread(void *opaque) {
    HvCpu *cpu = opaque;
    pthread_mutex_lock(&snapshot_mutex);
    pthread_mutex_unlock(&snapshot_mutex);
    if (__atomic_load_n(&cpu->halted, __ATOMIC_ACQUIRE) || atomic_load(&stopping)) return NULL;
    hv_android_prepare_cpu_thread(ncpus, cpu->index);
    int reason = run_vcpu(cpu);
    if (reason == HV_EXIT_PAUSE) return NULL;
    if (!__atomic_load_n(&cpu->halted, __ATOMIC_ACQUIRE)) {
        __android_log_print(ANDROID_LOG_ERROR, "WindowsARM64", "vCPU %u stopped: reason=%d pc=%llx",
            cpu->index, reason, (unsigned long long)cpu->pc);
        atomic_store(&stopping, 1);
        __atomic_store_n(&cpus[0].halted, 3, __ATOMIC_RELEASE);
        hv_cpu_wake(&cpus[0]);
    }
    return NULL;
}

static int start_secondaries(const char *pause_directory) {
    pthread_attr_t attributes;
    pthread_attr_init(&attributes);
    pthread_attr_setstacksize(&attributes, 8u << 20);
    int last = 0;
    pthread_mutex_lock(&snapshot_mutex);
    for (int index = 1; index < ncpus; index++) {
        if (pthread_create(&secondary_threads[index], &attributes, secondary_thread, &cpus[index]) != 0) break;
        last = index;
    }
    pthread_attr_destroy(&attributes);
    int result = last == ncpus - 1 ? 0 : -1;
    if (!result && pause_directory &&
        (atomic_load(&stopping) || hv_live_snapshot_consume_pause(pause_directory))) result = -1;
    if (!result) {
        pthread_mutex_unlock(&snapshot_mutex);
        return 0;
    }
    for (int index = 1; index <= last; index++) {
        __atomic_store_n(&cpus[index].halted, 1, __ATOMIC_RELEASE);
    }
    pthread_mutex_unlock(&snapshot_mutex);
    for (int index = 1; index <= last; index++) {
        pthread_join(secondary_threads[index], NULL);
        secondary_threads[index] = 0;
    }
    return -1;
}

static void join_secondaries(void) {
    for (int index = 1; index < ncpus; index++) {
        if (secondary_threads[index]) {
            pthread_join(secondary_threads[index], NULL);
            secondary_threads[index] = 0;
        }
    }
}

static void stop_secondaries(void) {
    for (int index = 1; index < ncpus; index++) {
        __atomic_store_n(&cpus[index].halted, 1, __ATOMIC_RELEASE);
        hv_cpu_wake(&cpus[index]);
    }
    hv_machine_kick_all(&machine);
    join_secondaries();
}

static void finish_snapshot(const char *message) {
    pthread_mutex_lock(&snapshot_mutex);
    if (snapshot_request) {
        snprintf(snapshot_error, sizeof snapshot_error, "%s", message);
        __atomic_store_n(&machine.pause_requested, 0, __ATOMIC_RELEASE);
        snapshot_request = 0;
        pthread_cond_signal(&snapshot_finished);
    }
    pthread_mutex_unlock(&snapshot_mutex);
}

/* An accepted snapshot waits for any input already being delivered. */
static int begin_input(void) {
    pthread_mutex_lock(&snapshot_mutex);
    if (atomic_load_explicit(&ready, memory_order_acquire) &&
        !snapshot_request && !atomic_load(&paused) && !atomic_load(&stopping)) return 1;
    pthread_mutex_unlock(&snapshot_mutex);
    return 0;
}

static uint64_t media_identity(uint64_t seed, const struct stat *st) {
    uint64_t words[] = {st->st_ino, st->st_size, st->st_mtim.tv_sec, st->st_mtim.tv_nsec,
                        st->st_ctim.tv_sec, st->st_ctim.tv_nsec};
    for (unsigned i = 0; i < sizeof words / sizeof *words; i++)
        seed = (seed ^ words[i]) * 1099511628211ull;
    return seed;
}

static int pause_media_id(uint64_t firmware_id, const char *vars_path, uint64_t *id) {
    struct stat st;
    if (fstat(disk.fd, &st)) return -1;
    *id = media_identity(firmware_id, &st);
    if (stat(vars_path, &st)) return -1;
    *id = media_identity(*id, &st);
    if (installer.fd >= 0) {
        if (fstat(installer.fd, &st)) return -1;
        *id = media_identity(*id, &st);
    }
    return 0;
}

/* Called with every vCPU stopped and the image lock held. */
static int set_disk_access(const char *path, int readonly) {
    if (disk.readonly == readonly) return 0;
    int fd = open(path, (readonly ? O_RDONLY : O_RDWR) | O_CLOEXEC);
    if (fd < 0) return -1;
    struct stat current, replacement;
    if (fstat(disk.fd, &current) || fstat(fd, &replacement) ||
        current.st_dev != replacement.st_dev ||
        media_identity(0, &current) != media_identity(0, &replacement)) {
        close(fd);
        errno = ESTALE;
        return -1;
    }
    close(disk.fd);
    disk.fd = fd;
    disk.readonly = readonly;
    return 0;
}

static int valid_raw_disk(HvDisk *image) {
    uint8_t header[8];
    if (image->size < 512 || hv_disk_read(image, 0, header, sizeof header) != 0) return 0;
    return memcmp(header, "HVSPARSE", 8) && memcmp(header, "QFI\xfb", 4) &&
        memcmp(header, "vhdxfile", 8) && memcmp(header, "KDMV", 4);
}

static int open_image(HvDisk *image, const char *path, int readonly, char *error, size_t length) {
    if (hv_disk_open(image, path, 0, readonly) != 0) {
        snprintf(error, length, "无法打开磁盘镜像：%s", strerror(errno));
        return -1;
    }
    if (!valid_raw_disk(image)) {
        snprintf(error, length, "请使用已解包的 RAW 磁盘或 ISO；暂不支持直接读取 HVSPARSE、QCOW2、VHDX 和 VMDK。");
        hv_disk_close(image);
        return -1;
    }
    return 0;
}

static void save_paused_state(const char *directory, const char *vars_path,
                              uint64_t firmware_id, uint64_t ticks, int protected_session,
                              uint64_t *media_id, char *failure, size_t failure_size) {
    if (hv_virtio_gpu_snapshot_check(board.gpu) && errno == EBUSY) {
        hv_virtio_gpu_pause_worker(board.gpu, 0);
        uint64_t deadline = hv_counter() + 2400000;
        while (hv_virtio_gpu_poll(board.gpu) && hv_counter() < deadline &&
               !atomic_load(&stopping)) usleep(1000);
        hv_virtio_gpu_pause_worker(board.gpu, 1);
    }
    const char *reason = NULL;
    if (atomic_load(&stopping)) reason = "虚拟机正在停止，保存已取消";
    else if (protected_session) reason = "旧版保护快照会话不支持持久保存";
    else if (hv_virtio_gpu_snapshot_check(board.gpu))
        reason = errno == EBUSY ? "GPU 命令或同步操作尚未完成，请稍后重试" :
            "当前 3D 后端不能导出并重建完整 GPU 状态；不会丢弃 3D 资源或伪报保存成功";
    else if (drivers.fd >= 0) reason = "驱动光盘仍挂载，暂不支持保存该介质状态";
    else if (!board.its || !directory[0]) reason = "当前设备配置不支持持久保存";
    else {
        machine.counter_bias = hv_counter() - ticks;
        if (pause_media_id(firmware_id, vars_path, media_id) ||
            hv_live_snapshot(&board, &disk, directory, HV_PAUSE_SLOT, *media_id, 1, snapshot_progress))
            reason = strerror(errno);
    }
    if (reason) {
        snprintf(failure, failure_size, "保存失败：%s。当前仅挂起，退出将丢失运行状态；可重试或继续运行。", reason);
        status_set(failure);
    } else {
        atomic_store(&paused, 2);
        failure[0] = 0;
        status_set("内存与设备状态已保存 · 可退出并从首页恢复");
    }
}

JNIEXPORT jstring JNICALL Java_org_windowsios_android_VmNative_run(
    JNIEnv *env, jclass type, jstring directory, jlong requested_mb, jint cores, jint jit_mb, jboolean firmware_only,
    jstring snapshot_directory_arg, jstring restore_arg, jstring gpu_protocol_arg, jint refresh_hz,
    jstring manufacturer_arg, jstring model_arg, jstring board_arg, jstring soc_arg,
    jstring processor_arg, jstring soc_manufacturer_arg) {
    (void)type;
    char error[512] = "";
    void *guest_ram = MAP_FAILED;
    AndroidMemoryPlan plan;
    int use_venus = 0;
    if (gpu_protocol_arg) {
        const char *value = (*env)->GetStringUTFChars(env, gpu_protocol_arg, NULL);
        if (!value) return NULL;
        use_venus = !strcmp(value, "venus");
        int valid = use_venus || !strcmp(value, "neptune");
        (*env)->ReleaseStringUTFChars(env, gpu_protocol_arg, value);
        if (!valid) return (*env)->NewStringUTF(env, "GPU 协议必须为 venus 或 neptune。");
    }
    const char *gpu_protocol = use_venus ? "venus" : "neptune";
    if (__atomic_exchange_n(&started, 1, __ATOMIC_SEQ_CST))
        return (*env)->NewStringUTF(env, "请关闭当前虚拟机页面，然后重新启动。");
    if (setenv("HV_GPU_PROTOCOL", gpu_protocol, 1))
        return (*env)->NewStringUTF(env, "无法设置 GPU 协议，虚拟机未启动。");
    atomic_store(&gpu_protocol_venus, use_venus);
    char snapshot_directory[4096] = "", restore[37] = "";
    jstring extra[] = {snapshot_directory_arg, restore_arg};
    char *destinations[] = {snapshot_directory, restore};
    size_t sizes[] = {sizeof snapshot_directory, sizeof restore};
    for (unsigned i = 0; i < 2; i++) {
        if (!extra[i]) continue;
        const char *text = (*env)->GetStringUTFChars(env, extra[i], NULL);
        if (!text) return NULL;
        size_t length = strlen(text);
        if (length < sizes[i]) memcpy(destinations[i], text, length + 1);
        (*env)->ReleaseStringUTFChars(env, extra[i], text);
        if (length >= sizes[i]) return (*env)->NewStringUTF(env, "快照路径无效。");
    }
    uint64_t memory_mb = requested_mb > 0 ? (uint64_t)requested_mb : 0;
    uint32_t restored_gpu_flags = 0;
    int resume = snapshot_directory[0] && !firmware_only && restore[0];
    int resume_pause = resume && !strcmp(restore, HV_PAUSE_SLOT);
    int protected_session = resume && !resume_pause;
    if (resume && hv_live_snapshot_settings(snapshot_directory, restore, &memory_mb, &cores, &restored_gpu_flags) != 0)
        return (*env)->NewStringUTF(env, "无法读取暂停状态：文件不完整、来自旧版或与当前内核不兼容。原文件已保留。");
    if (resume && !!(restored_gpu_flags & HV_SNAPSHOT_GPU_VENUS) != use_venus)
        return (*env)->NewStringUTF(env, "保存状态的 GPU 协议与当前设置不同。请切回保存时的 Neptune/Venus 协议后重试，原文件已保留。");
    if (memory_mb < 1024 || memory_mb > (UINT64_MAX >> 20))
        return (*env)->NewStringUTF(env, "虚拟机内存至少为 1024 MiB，容量不能溢出。");
    if (!hv_winvirt_ram_layout_valid(memory_mb << 20))
        return (*env)->NewStringUTF(env, "该容量超出当前虚拟主板的连续 RAM 地址范围，无法安全映射。");
    if (cores < 4 || cores > HV_MAX_CPUS)
        return (*env)->NewStringUTF(env, "虚拟 CPU 核心数必须在 4 到 8 之间。");
    if (sysconf(_SC_NPROCESSORS_ONLN) < cores)
        return (*env)->NewStringUTF(env, "填写的虚拟核心数超过设备当前在线 CPU 核心数。");
    uint64_t total_memory = 0, available_memory = 0;
    hv_android_memory_info(&total_memory, &available_memory);
    if (hv_android_memory_plan(total_memory, available_memory, memory_mb, &plan) != 0)
        return (*env)->NewStringUTF(env, "虚拟机内存容量无效或超出当前地址映射范围。");
    if (hv_android_jit_size((uint64_t)jit_mb, &plan.jit_bytes) != 0)
        return (*env)->NewStringUTF(env, "JIT 缓存容量必须为 256–2048 MiB。");
    ncpus = (int)cores;
    disk_boot = !firmware_only;
    if (hv_android_cpu_check(error, sizeof error) != 0) return (*env)->NewStringUTF(env, error);
    const char *folder = (*env)->GetStringUTFChars(env, directory, NULL);
    if (!folder) return NULL;
    char firmware_path[4096], vars_path[4096], disk_path[4096], installer_path[4096], serial_path[4096], debug_path[4096];
    int path_length = snprintf(firmware_path, sizeof firmware_path, "%s/code.fd", folder);
    snprintf(vars_path, sizeof vars_path, "%s/%s", folder, firmware_only ? "uefi-vars.fd" : "vars.fd");
    snprintf(disk_path, sizeof disk_path, "%s/windows.img", folder);
    snprintf(installer_path, sizeof installer_path, "%s/installer.iso", folder);
    snprintf(serial_path, sizeof serial_path, "%s/%s", folder, firmware_only ? "uefi-serial.log" : "serial.log");
    snprintf(debug_path, sizeof debug_path, "%s/%s", folder, firmware_only ? "uefi-debug.log" : "vm-debug.log");
    (*env)->ReleaseStringUTFChars(env, directory, folder);
    if (path_length < 0 || (size_t)path_length >= sizeof firmware_path - 16)
        return (*env)->NewStringUTF(env, "虚拟机存储目录的路径过长。");

    struct stat firmware;
    if (stat(firmware_path, &firmware) || firmware.st_size < 4096 || firmware.st_size > (off_t)HV_PFLASH_SIZE)
        return (*env)->NewStringUTF(env, "请导入 AArch64 EDK2 ArmVirtQemu 固件（4 KiB–64 MiB）。");
    storage_lock = disk_lock_acquire(disk_path);
    if (storage_lock < 0)
        return (*env)->NewStringUTF(env, "系统盘正在被使用，请先关闭硬盘浏览或快照页面，等待文件操作完成。");
    if (!firmware_only && !resume_pause && snapshot_directory[0]) {
        char slot[sizeof snapshot_directory + sizeof "/" HV_PAUSE_SLOT ".hvs"];
        snprintf(slot, sizeof slot, "%s/" HV_PAUSE_SLOT ".hvs", snapshot_directory);
        if (access(slot, F_OK) == 0 || errno != ENOENT) {
            snprintf(error, sizeof error, "虚拟机已有暂停状态。请先继续或放弃暂停。");
            goto finish;
        }
    }
    char snapshot_pending[4096];
    snprintf(snapshot_pending, sizeof snapshot_pending, "%s.snapshot-restore", disk_path);
    if (access(snapshot_pending, F_OK) == 0) {
        snprintf(error, sizeof error, "上次快照恢复被中断，请先打开“系统快照”完成恢复保护。");
        goto finish;
    }
    int vars_fd = open(vars_path, O_RDWR | O_CREAT | O_EXCL, 0600);
    if (vars_fd >= 0) {
        int result = fsync(vars_fd);
        if (close(vars_fd) != 0 || result != 0) {
            unlink(vars_path);
            snprintf(error, sizeof error, "无法创建持久化 UEFI NVRAM。");
            goto finish;
        }
    } else if (errno != EEXIST) {
        snprintf(error, sizeof error, "无法打开持久化 UEFI NVRAM。");
        goto finish;
    }
    if (!firmware_only) {
        char pending_path[4096];
        snprintf(pending_path, sizeof pending_path, "%s.resize-pending", disk_path);
        if (access(pending_path, F_OK) == 0) {
            close(storage_lock);
            storage_lock = -1;
            return (*env)->NewStringUTF(env, "上次分区调整被中断。请先打开“浏览硬盘”恢复备份，再启动 Windows。");
        }
        if (open_image(&disk, disk_path, resume, error, sizeof error) != 0) {
            close(storage_lock);
            storage_lock = -1;
            return (*env)->NewStringUTF(env, error);
        }
    }
    HvDisk *installer_pointer = NULL;
    if (!firmware_only && access(installer_path, F_OK) == 0) {
        if (open_image(&installer, installer_path, 1, error, sizeof error) != 0) goto finish;
        installer_pointer = &installer;
    }
    /* Keep legacy Neptune IDs; every Venus checkpoint uses a different media identity. */
    uint64_t firmware_seed = 14695981039346656037ull;
    if (use_venus) firmware_seed ^= 0x76656e7573ull;
    const uint64_t firmware_id = media_identity(firmware_seed, &firmware);
    uint64_t media_id = firmware_id;
    if (snapshot_directory[0]) hv_live_snapshot_cleanup(snapshot_directory);
    if (resume_pause && pause_media_id(firmware_id, vars_path, &media_id)) {
        snprintf(error, sizeof error, "无法检查暂停时使用的磁盘和固件。");
        goto finish;
    }
    if (protected_session) {
        struct stat base;
        if (fstat(disk.fd, &base) || !(disk.overlay = hv_disk_overlay_open(&disk, snapshot_directory))) {
            snprintf(error, sizeof error, "无法创建临时磁盘差分：%s", strerror(errno));
            goto finish;
        }
        media_id = media_identity(media_id, &base);
        if (installer_pointer) {
            if (fstat(installer.fd, &base)) {
                snprintf(error, sizeof error, "无法读取安装光盘标识：%s", strerror(errno));
                goto finish;
            }
            media_id = media_identity(media_id, &base);
        }
    }
    serial_file = fopen(serial_path, "w");
    if (!serial_file) {
        snprintf(error, sizeof error, "无法创建虚拟机串口日志：%s", strerror(errno));
        goto finish;
    }
    setvbuf(serial_file, NULL, _IOLBF, 0);
    if (!freopen(debug_path, "w", stderr)) {
        snprintf(error, sizeof error, "无法创建虚拟机调试日志：%s", strerror(errno));
        goto finish;
    }
    setvbuf(stderr, NULL, _IOLBF, 0);
    __android_log_print(ANDROID_LOG_INFO, "WindowsARM64",
        "Memory plan: preflight=disabled available=%llu MiB requestedRAM=%llu MiB RAM=%llu MiB JIT=%zu MiB",
        (unsigned long long)(available_memory >> 20),
        (unsigned long long)memory_mb, (unsigned long long)(plan.ram_bytes >> 20), plan.jit_bytes >> 20);
    status_set("正在分配虚拟机内存与 JIT 缓存…");
    HvJitRegion jit;
    if (hv_jit_region_open(&jit, plan.jit_bytes) != 0) {
        snprintf(error, sizeof error, "无法创建 %zu MiB 的可执行 JIT 映射：%s", plan.jit_bytes >> 20, strerror(errno));
        goto finish;
    }
    hv_sysreg_hot_reset();
    if (hv_machine_init_jit(&machine, jit.base, (uint8_t *)jit.base + jit.rw_diff, plan.jit_bytes) != 0) {
        hv_jit_region_close(&jit);
        snprintf(error, sizeof error, "无法分配 JIT 缓存，可能是设备限制可执行内存或可用内存不足：%s", strerror(errno));
        goto finish;
    }
    machine.jit.owned = 1;
    machine.smc_stub = 1;
    machine.protected_session = protected_session ? 1 : resume_pause ? 2 : 0;
    machine.restore_gpu_backend = resume_pause && (restored_gpu_flags & HV_SNAPSHOT_GPU_BACKEND);
    guest_ram = hv_android_ram_open(plan.ram_bytes);
    if (guest_ram == MAP_FAILED) {
        snprintf(error, sizeof error, "无法创建 Guest RAM 的 memfd 映射：%s", strerror(errno));
        goto finish;
    }
    status_set("正在预触碰 Guest RAM…");
    if (hv_android_ram_prefault(guest_ram, plan.ram_bytes, &stopping) != 0) {
        snprintf(error, sizeof error, "内存准备已取消：%s", strerror(errno));
        munmap(guest_ram, plan.ram_bytes);
        guest_ram = MAP_FAILED;
        goto finish;
    }
    if (firmware_only) machine.log = 2;
    char manufacturer[96] = "Android";
    char product[96] = "Generic ARM64 Device";
    char board_name[96] = "Generic ARM64 Board";
    char soc[96] = "ARM64 Processor";
    char processor[96] = "ARM64 Processor";
    char soc_manufacturer[96] = "ARM";
    jstring platform_args[6] = {
        manufacturer_arg, model_arg, board_arg, soc_arg, processor_arg, soc_manufacturer_arg
    };
    char *platform_values[6] = {
        manufacturer, product, board_name, soc, processor, soc_manufacturer
    };
    size_t platform_sizes[6] = {
        sizeof manufacturer, sizeof product, sizeof board_name,
        sizeof soc, sizeof processor, sizeof soc_manufacturer
    };
    for (size_t index = 0; index < 6; index++) {
        if (!platform_args[index]) continue;
        const char *value = (*env)->GetStringUTFChars(env, platform_args[index], NULL);
        if (!value) {
            snprintf(error, sizeof error, "无法读取设备硬件信息。");
            goto finish;
        }
        if (*value) snprintf(platform_values[index], platform_sizes[index], "%s", value);
        (*env)->ReleaseStringUTFChars(env, platform_args[index], value);
    }
    HvPlatformInfo platform = {
        .manufacturer = manufacturer,
        .product = product,
        .board = board_name,
        .soc = soc,
        .processor = processor,
        .soc_manufacturer = soc_manufacturer,
    };
    __android_log_print(ANDROID_LOG_INFO, "WindowsARM64",
        "Guest identity: %s %s, board=%s, SoC=%s %s, processor=%s",
        manufacturer, product, board_name, soc_manufacturer, soc, processor);
    if (hv_winvirt_create(&board, &machine, cpus, ncpus, plan.ram_bytes,
        guest_ram, firmware_path, vars_path, firmware_only ? NULL : &disk, installer_pointer, NULL, 0, &platform) != 0) {
        snprintf(error, sizeof error, "无法创建虚拟硬件，请检查固件、NVRAM 写入权限和可用内存。");
        goto finish;
    }
    if (board.gpu) board.gpu->preferred_refresh_hz = refresh_hz == 60 ? 60 : 120;
    if (installer_pointer && hv_xhci_mount_cdrom(board.usb, 3, installer_pointer) != 0) {
        snprintf(error, sizeof error, "无法把安装 ISO 挂载为第二个只读光驱。");
        goto finish;
    }
    if (hv_android_net_attach(&machine, board.net) != 0) {
        snprintf(error, sizeof error, "无法启动虚拟网络 NAT。");
        goto finish;
    }
    hv_guest_suspend_init(&guest_suspend, board.serial);
    board.poll = poll_guest;
    board.uart->output = serial_output;
    hv_winvirt_reset_cpu(&board);
    if (resume) hv_virtio_gpu_pause_worker(board.gpu, 1);
    if (resume && (!board.nvme0 || !board.usb || !board.its ||
        hv_live_snapshot(&board, &disk, snapshot_directory, restore, media_id, 0, snapshot_progress) != 0)) {
        snprintf(error, sizeof error, "无法恢复虚拟机。当前 GPU 协议为 %s，请切回保存时的协议，并检查暂停文件、原始磁盘和固件是否匹配。", gpu_protocol);
        goto finish;
    }
    if (resume) hv_virtio_gpu_pause_worker(board.gpu, 0);
    if (board.gpu_resume_required) hv_guest_suspend_continue(&guest_suspend, hv_counter());
    if (resume_pause && (atomic_load(&stopping) || set_disk_access(disk_path, 0))) {
        snprintf(error, sizeof error, "无法结束暂停保护，虚拟机未继续运行。");
        goto finish;
    }
    unsigned pretranslated = resume ? 0 : hv_pretranslate_reset(&cpus[0]);
    __android_log_print(ANDROID_LOG_INFO, "WindowsARM64", "Pretranslated %u UEFI reset blocks", pretranslated);
    pthread_t kicker;
    if (pthread_create(&kicker, NULL, kick_thread, NULL) != 0) {
        snprintf(error, sizeof error, "无法启动虚拟定时器线程。");
        goto finish;
    }
    if (hv_android_audio_attach(board.hda))
        __android_log_print(ANDROID_LOG_WARN, "WindowsARM64", "Cannot start stereo audio backend");
    if (start_secondaries(resume_pause ? snapshot_directory : NULL) != 0) {
        atomic_store(&stopping, 1);
        pthread_join(kicker, NULL);
        snprintf(error, sizeof error, resume_pause ?
            "无法完成暂停恢复，虚拟机未继续运行。" : "无法启动辅助虚拟 CPU 线程。");
        goto finish;
    }
    atomic_store_explicit(&ready, 1, memory_order_release);
    char running[200];
    snprintf(running, sizeof running, "%s · %d 核 · RAM %llu MiB · JIT %zu MiB · %s",
        firmware_only ? "UEFI 正在运行" : protected_session ? "磁盘保护模式" : "正在运行",
        ncpus, (unsigned long long)(plan.ram_bytes >> 20), plan.jit_bytes >> 20,
        use_venus ? "DroidVM / Venus" : "UTM / Neptune");
    status_set(running);
    if (atomic_load(&stopping)) {
        for (int index = 0; index < ncpus; index++) {
            __atomic_store_n(&cpus[index].halted, 3, __ATOMIC_RELEASE);
            hv_cpu_wake(&cpus[index]);
        }
    }
    hv_android_prepare_cpu_thread(ncpus, 0);
    int reason = HV_EXIT_HALT;
    for (;;) {
        if (atomic_load(&stopping)) break;
        reason = run_vcpu(&cpus[0]);
        if (reason == HV_EXIT_PAUSE && !atomic_load(&stopping)) {
            atomic_store_explicit(&ready, 0, memory_order_release);
            join_secondaries();
            hv_android_audio_suspend(1);
            hv_xhci_release_keys(board.usb);
            const uint64_t ticks = hv_counter() - machine.counter_bias;
            status_set("正在挂起虚拟机…");
            char pause_error[1024] = "";
            pthread_mutex_lock(&media_mutex);
            int result = hv_nvme_drain(board.nvme0);
            if (!result) result = hv_nvme_drain(board.nvme1);
            if (!result) result = hv_disk_sync(&disk);
            if (!result && board.flash1->fd >= 0) result = fsync(board.flash1->fd);
            if (!result) result = set_disk_access(disk_path, 1);
            if (!result) {
                /* Leave slow fences attached to the live renderer for the next poll after resume. */
                uint64_t deadline = hv_counter() + 2400000;
                while (hv_virtio_gpu_poll(board.gpu) && hv_counter() < deadline &&
                       !atomic_load(&stopping))
                    usleep(1000);
                hv_virtio_gpu_pause_worker(board.gpu, 1);
                atomic_store(&paused, 1);
                if (snapshot_request == SNAPSHOT_SAVE)
                    save_paused_state(snapshot_directory, vars_path, firmware_id, ticks,
                                      protected_session, &media_id, pause_error, sizeof pause_error);
                else status_set("已挂起 · 未保存到磁盘 · 请保留虚拟机进程");
            }
            pthread_mutex_unlock(&media_mutex);
            if (!result) {
                atomic_store_explicit(&ready, 1, memory_order_release);
                finish_snapshot(pause_error);
                for (;;) {
                    pthread_mutex_lock(&snapshot_mutex);
                    while (!snapshot_request && !atomic_load(&stopping))
                        pthread_cond_wait(&pause_continue, &snapshot_mutex);
                    pthread_mutex_unlock(&snapshot_mutex);
                    if (atomic_load(&stopping)) break;
                    atomic_store_explicit(&ready, 0, memory_order_release);
                    pthread_mutex_lock(&media_mutex);
                    if (snapshot_request == SNAPSHOT_SAVE) {
                        save_paused_state(snapshot_directory, vars_path, firmware_id, ticks,
                                          protected_session, &media_id, pause_error, sizeof pause_error);
                        pthread_mutex_unlock(&media_mutex);
                        atomic_store_explicit(&ready, 1, memory_order_release);
                        finish_snapshot(pause_error);
                        continue;
                    }
                    int access = protected_session ? 0 : set_disk_access(disk_path, 0);
                    int consumed = access || atomic_load(&paused) != 2 ? 0 :
                        hv_live_snapshot_consume_pause(snapshot_directory);
                    if (consumed && set_disk_access(disk_path, 1))
                        snprintf(error, sizeof error, "无法恢复磁盘保护，虚拟机已停止。");
                    pthread_mutex_unlock(&media_mutex);
                    if (!access && !consumed) {
                        atomic_store(&paused, 0);
                        break;
                    }
                    if (*error) break;
                    atomic_store_explicit(&ready, 1, memory_order_release);
                    finish_snapshot("无法解除磁盘保护或清理暂停文件。虚拟机仍处于暂停状态。");
                }
                if (*error || atomic_load(&stopping)) break;
                /* CPU 0 left hv_run and join_secondaries completed above.
                   Publish the new time base before restarting any vCPU. */
                machine.counter_bias = hv_counter() - ticks;
            }
            hv_virtio_gpu_pause_worker(board.gpu, 0);
            __atomic_store_n(&machine.pause_requested, 0, __ATOMIC_RELEASE);
            if (start_secondaries(NULL) != 0) {
                snprintf(error, sizeof error, "快照操作后无法重启辅助虚拟 CPU。");
                break;
            }
            hv_dev_lock(&machine);
            if (board.gpu_resume_required || guest_suspend.state == HV_GUEST_FAILED)
                hv_guest_suspend_continue(&guest_suspend, hv_counter());
            hv_dev_unlock(&machine);
            if (board.hda) {
                struct timespec audio_time;
                clock_gettime(CLOCK_MONOTONIC, &audio_time);
                uint64_t ns = (uint64_t)audio_time.tv_sec * 1000000000ull + audio_time.tv_nsec;
                for (int i = 0; i < HV_HDA_NSTREAMS; i++) board.hda->st[i].last_ns = ns;
            }
            hv_android_audio_suspend(0);
            status_set(running);
            atomic_store_explicit(&ready, 1, memory_order_release);
            finish_snapshot(result ? "无法同步磁盘或切换到只读，虚拟机已继续运行。" : "");
            continue;
        }
        if (cpus[0].halted != 2 || atomic_load(&stopping)) break;
        status_set("虚拟机正在重新启动…");
        atomic_store_explicit(&ready, 0, memory_order_release);
        stop_secondaries();
        hv_virtio_gpu_pause_worker(board.gpu, 1);
        finish_snapshot("Windows 正在重新启动，请启动后重试快照。");
        pthread_mutex_lock(&media_mutex);
        (void)hv_nvme_drain(board.nvme0);
        (void)hv_nvme_drain(board.nvme1);
        if (hv_disk_sync(&disk) != 0 ||
            (board.flash1 && board.flash1->fd >= 0 && fsync(board.flash1->fd) != 0)) {
            snprintf(error, sizeof error, "重启前保存磁盘或 NVRAM 失败：%s", strerror(errno));
            pthread_mutex_unlock(&media_mutex);
            break;
        }
        hv_winvirt_reset_devices(&board);
        hv_winvirt_reset_cpu(&board);
        hv_virtio_gpu_pause_worker(board.gpu, 0);
        machine.flush_pending = 1;
        pthread_mutex_unlock(&media_mutex);
        if (atomic_load(&stopping)) break;
        if (start_secondaries(NULL) != 0) {
            snprintf(error, sizeof error, "重启时无法启动辅助虚拟 CPU 线程。");
            break;
        }
        atomic_store_explicit(&ready, 1, memory_order_release);
        status_set(running);
    }
    atomic_store(&stopping, 1);
    pthread_join(kicker, NULL);
    stop_secondaries();
    if (!*error && !__atomic_load_n(&cpus[0].halted, __ATOMIC_ACQUIRE)) {
        snprintf(error, sizeof error, "虚拟机已停止：原因=%d，PC=0x%llx，EL%u。", reason,
            (unsigned long long)cpus[0].pc, cpus[0].el);
    }
finish:
    atomic_store_explicit(&ready, 0, memory_order_release);
    hv_android_audio_shutdown();
    finish_snapshot("虚拟机已停止，快照操作未完成。");
    hv_android_net_stop();
    pthread_mutex_lock(&media_mutex);
    atomic_store_explicit(&ready, 0, memory_order_release);
    hv_virtio_gpu_stop(board.gpu);
    hv_nvme_stop(board.nvme0);
    hv_nvme_stop(board.nvme1);
    if (hv_disk_sync(&disk) != 0) snprintf(error, sizeof error, "磁盘数据保存失败：%s", strerror(errno));
    if (board.flash1 && board.flash1->fd >= 0 && fsync(board.flash1->fd) != 0)
        snprintf(error, sizeof error, "NVRAM 数据保存失败：%s", strerror(errno));
    hv_disk_close(&disk);
    if (storage_lock >= 0) close(storage_lock);
    storage_lock = -1;
    hv_disk_close(&installer);
    hv_disk_close(&drivers);
    pthread_mutex_unlock(&media_mutex);
    if (serial_file) {
        fclose(serial_file);
        serial_file = NULL;
    }
    status_set(*error ? error : atomic_load(&paused) == 2 ? "虚拟机已停止，暂停状态已保留" :
        protected_session ? "虚拟机已停止，旧快照未修改" :
        "虚拟机已停止，磁盘数据已保存");
    return (*env)->NewStringUTF(env, error);
}

JNIEXPORT jstring JNICALL Java_org_windowsios_android_VmNative_mountDrivers(
    JNIEnv *env, jclass type, jstring path) {
    (void)type;
    const char *filename = (*env)->GetStringUTFChars(env, path, NULL);
    if (!filename) return NULL;
    const char *error = NULL;
    pthread_mutex_lock(&media_mutex);
    if (machine.protected_session == 1 || atomic_load(&paused) ||
        __atomic_load_n(&machine.pause_requested, __ATOMIC_ACQUIRE))
        error = "暂停或旧快照的磁盘保护期间不能更换光盘。";
    else if (!atomic_load_explicit(&ready, memory_order_acquire) || atomic_load(&stopping) || !disk_boot)
        error = "请等待 Windows 虚拟机启动后再挂载驱动光盘。";
    else if (drivers.fd >= 0)
        error = "ARM64 驱动光盘已经挂载。";
    else if (hv_disk_open(&drivers, filename, 0, 1) != 0) {
        drivers.fd = -1;
        error = "无法打开 ARM64 驱动镜像。";
    } else {
        uint8_t descriptor[3][7];
        int valid = 1;
        for (int index = 0; index < 3; index++)
            valid &= hv_disk_read(&drivers, (16 + index) * 2048, descriptor[index], sizeof descriptor[index]) == 0;
        int iso9660 = valid && descriptor[0][0] == 1 && !memcmp(descriptor[0] + 1, "CD001", 5) &&
            descriptor[0][6] == 1;
        int udf = valid && descriptor[0][0] == 0 && !memcmp(descriptor[0] + 1, "BEA01", 5) &&
            descriptor[1][0] == 0 &&
            (!memcmp(descriptor[1] + 1, "NSR02", 5) || !memcmp(descriptor[1] + 1, "NSR03", 5)) &&
            descriptor[2][0] == 0 && !memcmp(descriptor[2] + 1, "TEA01", 5);
        if (!valid ||
            (!iso9660 && !udf) ||
            hv_xhci_mount_cdrom(board.usb, 4, &drivers) != 0) {
            hv_disk_close(&drivers);
            error = "驱动光盘挂载失败，镜像无效或 USB 光驱不可用。";
        } else {
            __android_log_write(ANDROID_LOG_INFO, "WindowsARM64", "ARM64 driver ISO attached to USB CD-ROM port 4 (read-only)");
        }
    }
    pthread_mutex_unlock(&media_mutex);
    (*env)->ReleaseStringUTFChars(env, path, filename);
    return error ? (*env)->NewStringUTF(env, error) : NULL;
}

JNIEXPORT jint JNICALL Java_org_windowsios_android_VmNative_pauseState(JNIEnv *env, jclass type) {
    (void)env;
    (void)type;
    return atomic_load(&paused);
}

static jstring request_pause_action(JNIEnv *env, int action) {
    char result[1024] = "";
    pthread_mutex_lock(&snapshot_mutex);
    int state = atomic_load(&paused);
    if (snapshot_busy || atomic_load(&stopping) || !disk_boot ||
        !atomic_load_explicit(&ready, memory_order_acquire)) {
        snprintf(result, sizeof result, "虚拟机暂不能挂起、保存或继续，请稍后重试。");
    } else if ((action == SNAPSHOT_SAVE && state != 2) ||
               (action == SNAPSHOT_SUSPEND && !state) ||
               (action == SNAPSHOT_RESUME && state)) {
        snapshot_busy = 1;
        snapshot_request = action;
        if (!state) {
            __atomic_store_n(&machine.pause_requested, 1, __ATOMIC_RELEASE);
            for (int index = 0; index < ncpus; index++) hv_cpu_wake(&cpus[index]);
        } else pthread_cond_signal(&pause_continue);
        while (snapshot_request) pthread_cond_wait(&snapshot_finished, &snapshot_mutex);
        snprintf(result, sizeof result, "%s", snapshot_error);
        snapshot_busy = 0;
    }
    pthread_mutex_unlock(&snapshot_mutex);
    return (*env)->NewStringUTF(env, result);
}

JNIEXPORT jstring JNICALL Java_org_windowsios_android_VmNative_setPaused(
    JNIEnv *env, jclass type, jboolean pause) {
    (void)type;
    return request_pause_action(env, pause ? SNAPSHOT_SUSPEND : SNAPSHOT_RESUME);
}

JNIEXPORT jstring JNICALL Java_org_windowsios_android_VmNative_saveState(JNIEnv *env, jclass type) {
    (void)type;
    return request_pause_action(env, SNAPSHOT_SAVE);
}

JNIEXPORT void JNICALL Java_org_windowsios_android_VmNative_stop(JNIEnv *env, jclass type) {
    (void)env;
    (void)type;
    atomic_store(&stopping, 1);
    pthread_mutex_lock(&snapshot_mutex);
    pthread_cond_signal(&pause_continue);
    if (!snapshot_request && !atomic_load(&paused) && atomic_load_explicit(&ready, memory_order_acquire)) {
        for (int index = 0; index < ncpus; index++) {
            __atomic_store_n(&cpus[index].halted, 3, __ATOMIC_RELEASE);
            hv_cpu_wake(&cpus[index]);
        }
        hv_machine_kick_all(&machine);
    }
    pthread_mutex_unlock(&snapshot_mutex);
}

JNIEXPORT jstring JNICALL Java_org_windowsios_android_VmNative_usbHostAttach(
    JNIEnv *env, jclass type, jbyteArray device_descriptor, jbyteArray configuration_descriptor,
    jint interface_number, jint bulk_in, jint bulk_out, jint speed, jobject session) {
    (void)type;
    if (!atomic_load_explicit(&ready, memory_order_acquire) || !board.usb)
        return (*env)->NewStringUTF(env, "虚拟机尚未就绪，USB 打印机将在启动后自动接入。");
    if (!device_descriptor || !configuration_descriptor || !session)
        return (*env)->NewStringUTF(env, "USB 设备描述符不完整。");
    jsize device_length = (*env)->GetArrayLength(env, device_descriptor);
    jsize configuration_length = (*env)->GetArrayLength(env, configuration_descriptor);
    if (device_length < 18 || configuration_length < 9 ||
        configuration_length > HV_USB_HOST_DESCRIPTOR_MAX)
        return (*env)->NewStringUTF(env, "USB 设备描述符长度无效。");
    if (interface_number < 0 || interface_number > 255 ||
        bulk_in < 0x81 || bulk_in > 0x8f || bulk_out < 1 || bulk_out > 0x0f ||
        speed < 1 || speed > 4)
        return (*env)->NewStringUTF(env, "USB 打印机接口或端点无效。");

    pthread_mutex_lock(&usb_jni_mutex);
    if (usb_java_session) {
        pthread_mutex_unlock(&usb_jni_mutex);
        return (*env)->NewStringUTF(env, "已经有一个 USB 设备接入虚拟机。");
    }
    usb_control_calls = 0;
    usb_bulk_calls = 0;
    usb_bulk_bytes = 0;
    usb_bulk_failures = 0;
    if ((*env)->GetJavaVM(env, &usb_java_vm) != JNI_OK) {
        pthread_mutex_unlock(&usb_jni_mutex);
        return (*env)->NewStringUTF(env, "无法读取 Java 虚拟机环境。");
    }
    jclass session_class = (*env)->GetObjectClass(env, session);
    usb_java_control = session_class ? (*env)->GetMethodID(env, session_class, "nativeControl",
        "(IIII[BII)[B") : NULL;
    usb_java_bulk = session_class ? (*env)->GetMethodID(env, session_class, "nativeBulkOut",
        "(I[BII)I") : NULL;
    if (session_class) (*env)->DeleteLocalRef(env, session_class);
    if (!usb_java_control || !usb_java_bulk || (*env)->ExceptionCheck(env)) {
        (*env)->ExceptionClear(env);
        usb_java_control = usb_java_bulk = NULL;
        pthread_mutex_unlock(&usb_jni_mutex);
        return (*env)->NewStringUTF(env, "USB 后端接口不兼容。");
    }
    usb_java_session = (*env)->NewGlobalRef(env, session);
    if (!usb_java_session) {
        usb_java_control = usb_java_bulk = NULL;
        pthread_mutex_unlock(&usb_jni_mutex);
        return (*env)->NewStringUTF(env, "无法保存 USB 会话。");
    }
    pthread_mutex_unlock(&usb_jni_mutex);

    HvUsbHostDevice host = {0};
    (*env)->GetByteArrayRegion(env, device_descriptor, 0, 18, (jbyte *)host.device_descriptor);
    (*env)->GetByteArrayRegion(env, configuration_descriptor, 0, configuration_length,
        (jbyte *)host.configuration_descriptor);
    if ((*env)->ExceptionCheck(env)) {
        (*env)->ExceptionClear(env);
        pthread_mutex_lock(&usb_jni_mutex);
        (*env)->DeleteGlobalRef(env, usb_java_session);
        usb_java_session = NULL;
        usb_java_control = usb_java_bulk = NULL;
        pthread_mutex_unlock(&usb_jni_mutex);
        return (*env)->NewStringUTF(env, "无法读取 USB 设备描述符。");
    }
    host.configuration_length = (uint32_t)configuration_length;
    host.interface_number = (uint8_t)interface_number;
    host.bulk_in_endpoint = (uint8_t)bulk_in;
    host.bulk_out_endpoint = (uint8_t)bulk_out;
    host.speed = (uint8_t)speed;
    host.control = android_usb_control;
    host.bulk = android_usb_bulk;
    if (hv_xhci_attach_host_device(board.usb, &host) != 0) {
        pthread_mutex_lock(&usb_jni_mutex);
        (*env)->DeleteGlobalRef(env, usb_java_session);
        usb_java_session = NULL;
        usb_java_control = usb_java_bulk = NULL;
        pthread_mutex_unlock(&usb_jni_mutex);
        return (*env)->NewStringUTF(env, board.usb->host_connected ?
            "已经有一个 USB 设备接入虚拟机。" : "USB 打印机描述符校验失败。");
    }
    __android_log_print(ANDROID_LOG_INFO, "WindowsARM64",
        "USB host device attached: interface=%d bulk_in=0x%02x bulk_out=0x%02x speed=%d",
        interface_number, bulk_in, bulk_out, speed);
    return NULL;
}

JNIEXPORT void JNICALL Java_org_windowsios_android_VmNative_usbHostDetach(
    JNIEnv *env, jclass type) {
    (void)type;
    if (board.usb) hv_xhci_detach_host_device(board.usb);
    pthread_mutex_lock(&usb_jni_mutex);
    if (usb_java_session) (*env)->DeleteGlobalRef(env, usb_java_session);
    usb_java_session = NULL;
    usb_java_control = usb_java_bulk = NULL;
    usb_java_vm = NULL;
    pthread_mutex_unlock(&usb_jni_mutex);
}

JNIEXPORT jboolean JNICALL Java_org_windowsios_android_VmNative_usbHostData(
    JNIEnv *env, jclass type, jbyteArray input) {
    (void)type;
    if (!input || !atomic_load_explicit(&ready, memory_order_acquire) || !board.usb)
        return JNI_FALSE;
    jsize length = (*env)->GetArrayLength(env, input);
    if (length <= 0 || (uint32_t)length > HV_USB_HOST_IN_MAX) return JNI_FALSE;
    uint8_t *data = malloc((size_t)length);
    if (!data) return JNI_FALSE;
    (*env)->GetByteArrayRegion(env, input, 0, length, (jbyte *)data);
    int result = 0;
    if (!(*env)->ExceptionCheck(env))
        result = hv_xhci_host_usb_data(board.usb, data, (uint32_t)length);
    if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
    free(data);
    return result == 0 ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT void JNICALL Java_org_windowsios_android_VmNative_dnsPort(JNIEnv *env, jclass type, jint port) {
    (void)env;
    (void)type;
    hv_android_net_set_dns_port(port);
}

JNIEXPORT jstring JNICALL Java_org_windowsios_android_VmNative_portForwards(JNIEnv *env, jclass type, jintArray input) {
    (void)type;
    if (!input) return (*env)->NewStringUTF(env, "端口配置不能为空。");
    jsize length = (*env)->GetArrayLength(env, input);
    if (length % 4 || length > HV_ANDROID_NET_MAX_FORWARDS * 4)
        return (*env)->NewStringUTF(env, "端口配置无效，最多支持 32 条映射。");
    jint data[HV_ANDROID_NET_MAX_FORWARDS * 4];
    if (length) (*env)->GetIntArrayRegion(env, input, 0, length, data);
    if ((*env)->ExceptionCheck(env)) return NULL;
    AndroidPortForward rules[HV_ANDROID_NET_MAX_FORWARDS];
    for (int i = 0; i < length / 4; i++)
        rules[i] = (AndroidPortForward){data[4*i], data[4*i+1], data[4*i+2], data[4*i+3]};
    return (*env)->NewStringUTF(env, hv_android_net_forwards(rules, length / 4) ?
        "端口必须为 1–65535；同一协议的手机端口不能重复。" : "");
}

JNIEXPORT jintArray JNICALL Java_org_windowsios_android_VmNative_portForwardStates(JNIEnv *env, jclass type) {
    (void)type;
    int states[HV_ANDROID_NET_MAX_FORWARDS];
    int count = hv_android_net_forward_states(states, HV_ANDROID_NET_MAX_FORWARDS);
    jintArray result = (*env)->NewIntArray(env, count);
    if (result && count) (*env)->SetIntArrayRegion(env, result, 0, count, states);
    return result;
}

JNIEXPORT jstring JNICALL Java_org_windowsios_android_VmNative_status(JNIEnv *env, jclass type) {
    (void)type;
    pthread_mutex_lock(&status_mutex);
    jstring text = (*env)->NewStringUTF(env, status_text);
    pthread_mutex_unlock(&status_mutex);
    return text;
}

typedef struct {
    char text[32768];
    size_t used;
} VmDebugReport;

static void debug_line(VmDebugReport *report, const char *format, ...) {
    size_t left = sizeof report->text - report->used;
    if (left <= 1) return;
    va_list args;
    va_start(args, format);
    int written = vsnprintf(report->text + report->used, left, format, args);
    va_end(args);
    if (written > 0)
        report->used += (size_t)written < left ? (size_t)written : left - 1;
}

static void debug_virtio(VmDebugReport *report, const char *name, const HvVirtio *dev) {
    debug_line(report, "%s status=0x%02x isr=0x%02x features=0x%" PRIx64 " driver_features=0x%" PRIx64 "\n",
        name, dev->status, dev->isr, dev->features, dev->driver_features);
    for (unsigned i = 0; i < dev->nq; i++) {
        const HvVirtq *queue = &dev->q[i];
        debug_line(report, "%s queue=%u enabled=%u size=%u consumed=%u msix=%u desc=0x%" PRIx64
            " avail=0x%" PRIx64 " used=0x%" PRIx64 "\n", name, i, queue->enabled, queue->size,
            queue->last_avail, queue->msix_vector, queue->desc, queue->avail, queue->used);
    }
}

static void debug_devices(VmDebugReport *report) {
    if (pthread_mutex_trylock(&machine.dev_mu) != 0) {
        debug_line(report, "devices=busy\n");
        return;
    }
    for (unsigned slot = 0; board.pcie && slot < HV_PCI_SLOTS; slot++) {
        HvPciDev *dev = board.pcie->dev[slot];
        if (!dev) continue;
        const uint8_t *cfg = dev->config;
        debug_line(report, "pci 00:%02x.0 id=%02x%02x:%02x%02x class=%02x%02x%02x command=0x%02x%02x"
            " intx=%d msix=%d pba=0x%" PRIx64 "\n", slot, cfg[1], cfg[0], cfg[3], cfg[2],
            cfg[11], cfg[10], cfg[9], cfg[5], cfg[4], dev->intx, hv_pci_msix_enabled(dev), dev->msix_pba);
        for (int bar = 0; bar < 6; bar++)
            if (dev->bar_size[bar])
                debug_line(report, "pci 00:%02x.0 bar=%d base=0x%" PRIx64 " bytes=0x%" PRIx64 "\n",
                    slot, bar, hv_pci_bar_addr(dev, bar), dev->bar_size[bar]);
    }
    if (board.net) {
        const HvVirtioNet *net = board.net;
        debug_virtio(report, "net", &net->vio);
        debug_line(report, "net tx=%" PRIu64 " rx=%" PRIu64 " dropped=%" PRIu64 "\n",
            net->tx_frames, net->rx_frames, net->rx_dropped);
    }
    if (board.serial) {
        const HvVirtioSerial *serial = board.serial;
        debug_virtio(report, "serial", &serial->vio);
        debug_line(report, "serial device_ready=%u port_added=%u port_ready=%u port_name_sent=%u"
            " host_open_sent=%u guest_open=%u rx_bytes=%" PRIu64
            " tx_bytes=%" PRIu64 "\n", serial->device_ready, serial->port_added, serial->port_ready,
            serial->port_name_sent, serial->host_open_sent, serial->guest_open,
            serial->rx_bytes, serial->tx_bytes);
    }
    if (board.snd) debug_virtio(report, "sound", &board.snd->vio);
    if (board.gpu) {
        HvVirtioGpu *gpu = board.gpu;
        debug_virtio(report, "gpu", &gpu->vio);
        debug_line(report, "gpu_worker=%d gpu_worker_busy=%d gpu_worker_commands=%" PRIu64
            " gpu_worker_polls=%" PRIu64 " gpu_worker_resets=%" PRIu64 " gpu_worker_stale=%" PRIu64 "\n",
            gpu->worker_started, __atomic_load_n(&gpu->worker_busy, __ATOMIC_RELAXED),
            __atomic_load_n(&gpu->worker_commands, __ATOMIC_RELAXED),
            __atomic_load_n(&gpu->worker_polls, __ATOMIC_RELAXED),
            __atomic_load_n(&gpu->worker_resets, __ATOMIC_RELAXED),
            __atomic_load_n(&gpu->worker_stale, __ATOMIC_RELAXED));
        if (pthread_mutex_trylock(&gpu->fence_mu) == 0) {
            debug_line(report, "gpu last_fence=%u has_pending_fences=%d\n", gpu->next_fence, gpu->pending != NULL);
            pthread_mutex_unlock(&gpu->fence_mu);
        } else debug_line(report, "gpu fences=busy\n");
        unsigned count = 0;
        int resource_locked = pthread_mutex_trylock(&gpu->resource_mu) == 0;
        if (!resource_locked) {
            debug_line(report, "gpu resources=busy\n");
        } else {
            debug_line(report, "gpu renderer=%d edid_queried=%d scanout=%u pending_scanout=%u shm_bytes=%" PRIu64
                " fast_windows=%d\n",
                gpu->backend.available, gpu->edid_queried, gpu->scanout_resource,
                gpu->pending_scanout_resource, gpu->vio.shm_size,
                __atomic_load_n(&machine.nwindows, __ATOMIC_RELAXED));
        }
        for (const HvVirtioGpuResource *res = resource_locked ? gpu->resources : NULL; res; res = res->next) {
            if (++count > 96) {
                debug_line(report, "gpu resources=truncated\n");
                break;
            }
            debug_line(report, "gpu resource=%u size=%ux%u stride=%u format=%u backend=%d blob_bytes=%" PRIu64
                " blob_flags=0x%x mapped=%d scanout_mapped=%d\n", res->id, res->width, res->height,
                res->stride, res->format, res->backend, res->blob_size, res->blob_flags,
                res->mapped, res->scanout_mapped);
        }
        if (resource_locked) pthread_mutex_unlock(&gpu->resource_mu);
    }
    pthread_mutex_unlock(&machine.dev_mu);
}

JNIEXPORT jstring JNICALL Java_org_windowsios_android_VmNative_debugState(JNIEnv *env, jclass type) {
    (void)type;
    VmDebugReport report = {0};
    debug_line(&report, "backend=windowsios-arm64-jit schema=1 paused=%d stopping=%d\n",
        atomic_load(&paused), atomic_load(&stopping));
    debug_line(&report, "gpu_protocol=%s\n", atomic_load(&gpu_protocol_venus) ? "venus" : "neptune");
    unsigned display = atomic_load(&selected_output);
    debug_line(&report, "display selected=%u source=%s\n",
        display, display == HV_DISPLAY_RAMFB ? "ramfb" : "virtio");
    if (pthread_mutex_trylock(&media_mutex) != 0) {
        debug_line(&report, "machine=busy\n");
    } else {
        if (!atomic_load_explicit(&ready, memory_order_acquire)) {
            debug_line(&report, "machine=not_ready\n");
        } else {
            debug_line(&report, "machine=ready vcpus=%d ram_bytes=%" PRIu64
                " disk_bytes=%" PRIu64 " disk_readonly=%d overlay=%d driver_iso=%d\n",
                board.ncpus, board.ram_size, disk.fd >= 0 ? disk.size : 0, disk.readonly,
                disk.overlay != NULL, drivers.fd >= 0);
            if (atomic_load(&paused)) {
                for (int index = 0; index < board.ncpus; index++)
                    debug_line(&report, "vcpu=%d pc=0x%" PRIx64 " sp=0x%" PRIx64 " el=%u\n",
                        index, cpus[index].pc, cpus[index].sp, cpus[index].el);
            } else debug_line(&report, "vcpu_registers=available_when_paused\n");
            if (pthread_mutex_trylock(&machine.tr_mu) == 0) {
                debug_line(&report, "jit capacity_bytes=%zu used_bytes=%zu blocks=%d slots=%u flush_generation=%u stack_read_window=%d cross_page=%d\n",
                    machine.jit.capacity * 4, __atomic_load_n(&machine.jit.used, __ATOMIC_RELAXED) * 4,
                    machine.nblocks, machine.nslots, machine.jit_gen, hv_knob[HV_K_STACK_WINDOW] > 0,
                    hv_knob[HV_K_CROSS_PAGE]);
                pthread_mutex_unlock(&machine.tr_mu);
            } else debug_line(&report, "jit=busy\n");
            pthread_mutex_lock(&display_stats_mutex);
            debug_line(&report, "present frames=%" PRIu64 " skipped=%" PRIu64 " path=%s\n",
                presented_frames, skipped_frames, present_path);
            pthread_mutex_unlock(&display_stats_mutex);
            HvFbDisplay *fb = board.fb;
            if (fb && pthread_mutex_trylock(&fb->mu) == 0) {
                debug_line(&report, "scanout active=%d virtio=%d ramfb_boot=%d size=%ux%u stride=%u fourcc=0x%08x"
                    " dmabuf=%d offset=%u generation=%" PRIu64 " updates=%" PRIu64 " waiting_flush=%d\n",
                    fb->active, fb->virtio_scanout, fb->ramfb_boot_console, fb->width, fb->height,
                    fb->stride, fb->fourcc, fb->dma_fd >= 0, fb->dma_offset, fb->generation, fb->updates,
                    fb->blob_waiting_for_flush);
                pthread_mutex_unlock(&fb->mu);
            } else debug_line(&report, "scanout=%s\n", fb ? "busy" : "absent");
            debug_devices(&report);
        }
        pthread_mutex_unlock(&media_mutex);
    }
    return (*env)->NewStringUTF(env, report.text);
}

static void debug_memory_profile(VmDebugReport *report) {
    static const char *origins[] = {"unknown", "guard", "writeback", "vector", "casp", "exclusive", "group", "forced", "refill"};
    static const char *kinds[] = {"single", "pair", "literal", "ldra", "ordered", "exclusive", "cas", "casp", "atomic", "vec_multi", "vec_single", "unknown"};
    static const char *paths[] = {"ram", "mmio", "abort", "code", "cross", "align", "rom"};
    static const char *failures[] = {"cross", "align", "tail", "retry", "fault", "tag"};
    HvMemProfile sum = {0};
    HvMemHot retained[HV_MAX_CPUS * HV_MEM_PROFILE_HOT];
    unsigned count = 0;
    uint64_t failed[HV_REFILL_REASON_COUNT] = {0};
    for (int cpu = 0; cpu < board.ncpus; cpu++) {
        HvMemProfile *p = &machine.percpu[cpu].mem_profile;
        for (unsigned j = 0; j < HV_REFILL_REASON_COUNT; j++)
            failed[j] += __atomic_load_n(&machine.percpu[cpu].perf.refill_failed[j], __ATOMIC_RELAXED);
        if (!hv_mem_profile_lock(p)) { debug_line(report, " mem_profile_busy=1"); return; }
        sum.total.count += p->total.count; sum.total.ticks += p->total.ticks;
        if (p->max_ticks > sum.max_ticks) sum.max_ticks = p->max_ticks;
        sum.replacements += p->replacements;
        for (unsigned j = 0; j < HV_MEM_ORIGIN_COUNT; j++) {
            sum.origin[j].count += p->origin[j].count; sum.origin[j].ticks += p->origin[j].ticks;
        }
        for (unsigned j = 0; j < HV_MEM_PROFILE_KINDS; j++) {
            sum.kind[j].count += p->kind[j].count; sum.kind[j].ticks += p->kind[j].ticks;
        }
        for (unsigned j = 0; j < HV_MEM_PATH_COUNT; j++) {
            sum.path[j].count += p->path[j].count; sum.path[j].ticks += p->path[j].ticks;
        }
        for (unsigned j = 0; j < HV_MEM_PROFILE_HOT; j++) if (p->hot[j].count) retained[count++] = p->hot[j];
        hv_mem_profile_unlock(p);
        sum.dropped += __atomic_load_n(&p->dropped, __ATOMIC_RELAXED);
    }
    debug_line(report, " mem_profile_busy=0 mem_sample_stride=%u mem_samples=%" PRIu64
        " mem_sample_ticks=%" PRIu64 " mem_sample_max_ticks=%" PRIu64
        " mem_sample_dropped=%" PRIu64 " mem_hot_replacements=%" PRIu64,
        HV_MEM_PROFILE_STRIDE, sum.total.count, sum.total.ticks, sum.max_ticks, sum.dropped, sum.replacements);
    for (unsigned j = 0; j < HV_MEM_ORIGIN_COUNT; j++)
        debug_line(report, " mem_origin_%s_count=%" PRIu64 " mem_origin_%s_ticks=%" PRIu64,
            origins[j], sum.origin[j].count, origins[j], sum.origin[j].ticks);
    for (unsigned j = 0; j < HV_MEM_PROFILE_KINDS; j++)
        debug_line(report, " mem_kind_%s_count=%" PRIu64 " mem_kind_%s_ticks=%" PRIu64,
            kinds[j], sum.kind[j].count, kinds[j], sum.kind[j].ticks);
    for (unsigned j = 0; j < HV_MEM_PATH_COUNT; j++)
        debug_line(report, " mem_path_%s_count=%" PRIu64 " mem_path_%s_ticks=%" PRIu64,
            paths[j], sum.path[j].count, paths[j], sum.path[j].ticks);
    for (unsigned j = 0; j < HV_REFILL_REASON_COUNT; j++)
        debug_line(report, " refill_failed_%s=%" PRIu64, failures[j], failed[j]);
    /* Merge matching retained entries across vCPUs before ranking by sampled C time. */
    for (unsigned i = 0; i < count; i++) if (retained[i].count) {
        for (unsigned j = i + 1; j < count; j++) if (retained[j].count &&
                retained[i].pc == retained[j].pc && retained[i].context == retained[j].context &&
                retained[i].insn == retained[j].insn && retained[i].origin == retained[j].origin &&
                retained[i].level == retained[j].level) {
            retained[i].count += retained[j].count; retained[i].ticks += retained[j].ticks;
            if (retained[j].max_ticks > retained[i].max_ticks) retained[i].max_ticks = retained[j].max_ticks;
            retained[j].count = 0;
        }
    }
    unsigned hot_count = 0;
    for (unsigned rank = 0; rank < 8; rank++) {
        HvMemHot *best = NULL;
        for (unsigned j = 0; j < count; j++)
            if (retained[j].count && (!best || retained[j].ticks > best->ticks)) best = &retained[j];
        if (!best) break;
        hot_count++;
        debug_line(report, " mem_hot_%u_pc=%" PRId64 " mem_hot_%u_context=%" PRId64
            " mem_hot_%u_insn=%u mem_hot_%u_origin=%u mem_hot_%u_kind=%u mem_hot_%u_level=%u"
            " mem_hot_%u_count=%" PRIu64 " mem_hot_%u_ticks=%" PRIu64 " mem_hot_%u_max_ticks=%" PRIu64,
            rank, (int64_t)best->pc, rank, (int64_t)best->context, rank, best->insn,
            rank, best->origin, rank, best->kind, rank, best->level,
            rank, best->count, rank, best->ticks, rank, best->max_ticks);
        best->count = 0;
    }
    debug_line(report, " mem_hot_count=%u", hot_count);
}

JNIEXPORT jstring JNICALL Java_org_windowsios_android_VmNative_perfSample(JNIEnv *env, jclass type) {
    (void)type;
    VmDebugReport report = {0};
    debug_line(&report, " paused=%d gpu_requested_capset=%u", atomic_load(&paused),
        atomic_load(&gpu_protocol_venus) ? HV_GPU_CAPSET_VENUS : HV_GPU_CAPSET_NEPTUNE);
    for (int index = 0; index < HV_MAX_CPUS; index++) {
        clockid_t clock = atomic_load(&vcpu_clocks[index]);
        struct timespec time;
        if (clock && clock_gettime(clock, &time) == 0)
            debug_line(&report, " vcpu%d_clock=%d vcpu%d_cpu_us=%" PRIu64, index, (int)clock, index,
                (uint64_t)time.tv_sec * 1000000 + (uint64_t)time.tv_nsec / 1000);
    }
    pthread_mutex_lock(&display_stats_mutex);
    debug_line(&report, " frames=%" PRIu64 " skipped=%" PRIu64 " draw_attempts=%" PRIu64
        " draw_ticks=%" PRIu64 " swap_ticks=%" PRIu64 " submit_failures=%" PRIu64,
        presented_frames, skipped_frames, draw_attempts, draw_ticks, swap_ticks, submit_failures);
    debug_line(&report, " display_lock_wait_ticks=%" PRIu64 " display_lock_hold_ticks=%" PRIu64
        " display_lock_hold_max_ticks=%" PRIu64 " display_copy_ticks=%" PRIu64
        " display_copy_wait_ticks=%" PRIu64 " display_copy_wait_max_ticks=%" PRIu64
        " display_slot_busy=%" PRIu64 " display_producer_busy=%" PRIu64
        " display_waits=%" PRIu64 " display_event_wakes=%" PRIu64
        " display_wait_timeouts=%" PRIu64 " display_wait_ticks=%" PRIu64,
        display_lock_wait_ticks, display_lock_hold_ticks, display_lock_hold_max_ticks,
        display_copy_ticks, display_copy_wait_ticks, display_copy_wait_max_ticks,
        display_slot_busy, display_producer_busy, display_waits, display_event_wakes,
        display_wait_timeouts, display_wait_ticks);
    pthread_mutex_unlock(&display_stats_mutex);
    if (pthread_mutex_trylock(&media_mutex) == 0) {
        if (atomic_load_explicit(&ready, memory_order_acquire)) {
            debug_line(&report, " ready=1 guest_ram_bytes=%" PRIu64, board.ram_size);
            HvVirtioGpu *gpu = board.gpu;
            debug_line(&report, " gpu_device=%d gpu_fast_windows=%d", gpu != NULL,
                __atomic_load_n(&machine.nwindows, __ATOMIC_RELAXED));
            if (gpu) {
                const HvVirtioGpuBackend *backend = &gpu->backend;
                debug_line(&report, " gpu_worker=%d gpu_worker_busy=%d gpu_worker_commands=%" PRIu64
                    " gpu_worker_polls=%" PRIu64 " gpu_worker_resets=%" PRIu64 " gpu_worker_stale=%" PRIu64,
                    gpu->worker_started, __atomic_load_n(&gpu->worker_busy, __ATOMIC_RELAXED),
                    __atomic_load_n(&gpu->worker_commands, __ATOMIC_RELAXED),
                    __atomic_load_n(&gpu->worker_polls, __ATOMIC_RELAXED),
                    __atomic_load_n(&gpu->worker_resets, __ATOMIC_RELAXED),
                    __atomic_load_n(&gpu->worker_stale, __ATOMIC_RELAXED));
                uint64_t error = __atomic_load_n(&gpu->diag_last_error, __ATOMIC_RELAXED);
                uint32_t rejected = __atomic_load_n(&gpu->diag_rejected_capset, __ATOMIC_RELAXED);
                debug_line(&report, " gpu_init=%d gpu_active_capset=%u gpu_capset_version=%u gpu_capset_size=%u"
                    " gpu_virgl2_size=%u gpu_context_capsets=%u"
                    " gpu_subsystem=%u gpu_stages=%u gpu_active_command=%u gpu_error_command=%u"
                    " gpu_error_response=%u gpu_rejected_capset=%d",
                    backend->init_status, backend->available ? backend->capset_id : 0,
                    backend->capset_version, backend->capset_size, backend->virgl2_size,
                    __atomic_load_n(&gpu->diag_context_capsets, __ATOMIC_RELAXED), hv_virtio_gpu_subsystem(gpu),
                    __atomic_load_n(&gpu->diag_stages, __ATOMIC_RELAXED),
                    __atomic_load_n(&gpu->diag_active_cmd, __ATOMIC_RELAXED),
                    (uint32_t)(error >> 32), (uint32_t)error, rejected == UINT32_MAX ? -1 : (int)rejected);
                debug_line(&report, " gpu_readback_frames=%" PRIu64 " gpu_readback_errors=%" PRIu64
                    " gpu_readback_resource=%u gpu_readback_error=%d",
                    __atomic_load_n(&gpu->readback_frames, __ATOMIC_RELAXED),
                    __atomic_load_n(&gpu->readback_errors, __ATOMIC_RELAXED),
                    __atomic_load_n(&gpu->readback_resource, __ATOMIC_RELAXED),
                    __atomic_load_n(&gpu->readback_error, __ATOMIC_RELAXED));
                if (pthread_mutex_trylock(&gpu->fence_mu) == 0) {
                    debug_line(&report, " gpu_fence_sample=1 gpu_fences=%u gpu_fences_pending=%d"
                        " gpu_fences_delivered=%" PRIu64 " gpu_fences_failed=%" PRIu64,
                        gpu->next_fence, gpu->pending != NULL, gpu->fence_delivered, gpu->fence_failed);
                    pthread_mutex_unlock(&gpu->fence_mu);
                } else debug_line(&report, " gpu_fence_sample=0");
            }
            uint64_t claim_waits = 0, claim_ticks = 0, publish_waits = 0, publish_ticks = 0;
            uint64_t sync_waits = 0, sync_ticks = 0, sync_sleeps = 0, switches = 0, switch_ticks = 0;
            uint64_t stash_hits = 0, stash_entries = 0, helpers[12] = {0}, helper_ticks[12] = {0}, fast_resumes = 0;
            uint64_t refill_attempts = 0, refill_successes = 0;
            uint64_t cross_refills = 0, cross_successes = 0, cross_walks = 0;
            uint64_t window_hits = 0, window_scans = 0;
            uint64_t fill_compactions[2] = {0}, fill_removed[2] = {0};
            uint64_t resume_fail[6] = {0}, resume_resolved = 0, light_resumes = 0;
            for (int index = 0; index < board.ncpus; index++) {
                const HvPerCpu *p = &machine.percpu[index];
                claim_waits += __atomic_load_n(&p->perf.claim_waits, __ATOMIC_RELAXED);
                claim_ticks += __atomic_load_n(&p->perf.claim_wait_ticks, __ATOMIC_RELAXED);
                publish_waits += __atomic_load_n(&p->perf.publish_waits, __ATOMIC_RELAXED);
                publish_ticks += __atomic_load_n(&p->perf.publish_wait_ticks, __ATOMIC_RELAXED);
                sync_waits += __atomic_load_n(&p->perf.sync_waits, __ATOMIC_RELAXED);
                sync_ticks += __atomic_load_n(&p->perf.sync_wait_ticks, __ATOMIC_RELAXED);
                sync_sleeps += __atomic_load_n(&p->perf.sync_sleeps, __ATOMIC_RELAXED);
                switches += __atomic_load_n(&p->perf.user_switches, __ATOMIC_RELAXED);
                switch_ticks += __atomic_load_n(&p->perf.user_switch_ticks, __ATOMIC_RELAXED);
                stash_hits += __atomic_load_n(&p->perf.stash_hits, __ATOMIC_RELAXED);
                stash_entries += __atomic_load_n(&p->perf.stash_entries, __ATOMIC_RELAXED);
                fast_resumes += __atomic_load_n(&p->perf.fast_resumes, __ATOMIC_RELAXED);
                resume_resolved += __atomic_load_n(&p->perf.resume_resolved, __ATOMIC_RELAXED);
                light_resumes += __atomic_load_n(&p->perf.light_resumes, __ATOMIC_RELAXED);
                for (unsigned k = 0; k < 6; k++)
                    resume_fail[k] += __atomic_load_n(&p->perf.resume_fail[k], __ATOMIC_RELAXED);
                refill_attempts += __atomic_load_n(&p->perf.refill_attempts, __ATOMIC_RELAXED);
                refill_successes += __atomic_load_n(&p->perf.refill_successes, __ATOMIC_RELAXED);
                cross_refills += __atomic_load_n(&p->perf.cross_refill_attempts, __ATOMIC_RELAXED);
                cross_successes += __atomic_load_n(&p->perf.cross_refill_successes, __ATOMIC_RELAXED);
                cross_walks += __atomic_load_n(&p->perf.cross_refill_walks, __ATOMIC_RELAXED);
                window_hits += __atomic_load_n(&p->window_hint_hits, __ATOMIC_RELAXED);
                window_scans += __atomic_load_n(&p->window_hint_scans, __ATOMIC_RELAXED);
                for (unsigned half = 0; half < 2; half++) {
                    fill_compactions[half] += __atomic_load_n(&p->fill_compactions[half], __ATOMIC_RELAXED);
                    fill_removed[half] += __atomic_load_n(&p->fill_records_removed[half], __ATOMIC_RELAXED);
                }
                for (unsigned k = 0; k < 12; k++) {
                    helpers[k] += __atomic_load_n(&p->perf.helper_calls[k], __ATOMIC_RELAXED);
                    helper_ticks[k] += __atomic_load_n(&p->perf.helper_ticks[k], __ATOMIC_RELAXED);
                }
                debug_line(&report, " vcpu%d_dispatches=%" PRIu64 " vcpu%d_exceptions=%" PRIu64
                    " vcpu%d_interrupts=%" PRIu64 " vcpu%d_wfi_ticks=%" PRIu64,
                    index, __atomic_load_n(&p->run_stats.blocks, __ATOMIC_RELAXED),
                    index, __atomic_load_n(&p->run_stats.exceptions, __ATOMIC_RELAXED),
                    index, __atomic_load_n(&p->run_stats.interrupts, __ATOMIC_RELAXED),
                    index, __atomic_load_n(&p->run_stats.wfi_ticks, __ATOMIC_RELAXED));
            }
            debug_line(&report, " jit_claim_waits=%" PRIu64 " jit_claim_wait_ticks=%" PRIu64
                " jit_publish_waits=%" PRIu64 " jit_publish_wait_ticks=%" PRIu64,
                claim_waits, claim_ticks, publish_waits, publish_ticks);
            debug_line(&report, " tlb_refill_attempts=%" PRIu64 " tlb_refill_successes=%" PRIu64,
                refill_attempts, refill_successes);
            debug_line(&report, " tlb_cross_refill_attempts=%" PRIu64 " tlb_cross_refill_successes=%" PRIu64
                " tlb_cross_refill_walks=%" PRIu64, cross_refills, cross_successes, cross_walks);
            debug_line(&report, " tlb_window_hint_hits=%" PRIu64 " tlb_window_scans=%" PRIu64,
                window_hits, window_scans);
            debug_memory_profile(&report);
            debug_line(&report, " tlb_user_fill_compactions=%" PRIu64 " tlb_kernel_fill_compactions=%" PRIu64
                " tlb_user_fill_records_removed=%" PRIu64 " tlb_kernel_fill_records_removed=%" PRIu64,
                fill_compactions[0], fill_compactions[1], fill_removed[0], fill_removed[1]);
            debug_line(&report, " tlbi_waits=%" PRIu64 " tlbi_wait_ticks=%" PRIu64 " tlbi_sleep_attempts=%" PRIu64
                " tlb_user_switches=%" PRIu64 " tlb_user_switch_ticks=%" PRIu64
                " tlb_stash_hits=%" PRIu64 " tlb_stash_entries=%" PRIu64
                " helper_mem=%" PRIu64 " helper_sysreg=%" PRIu64 " helper_sys=%" PRIu64
                " helper_exception=%" PRIu64 " helper_eret=%" PRIu64
                " helper_wfi=%" PRIu64 " helper_wfe=%" PRIu64 " fast_resumes=%" PRIu64,
                sync_waits, sync_ticks, sync_sleeps, switches, switch_ticks, stash_hits, stash_entries,
                helpers[HV_OP_MEM], helpers[HV_OP_MRS] + helpers[HV_OP_MSR], helpers[HV_OP_SYS],
                helpers[HV_OP_EXCEPTION], helpers[HV_OP_ERET], helpers[HV_OP_WFI], helpers[HV_OP_WFE], fast_resumes);
            debug_line(&report, " resume_resolved=%" PRIu64 " light_resumes=%" PRIu64
                " resume_fail_state=%" PRIu64 " resume_fail_request=%" PRIu64
                " resume_fail_interrupt=%" PRIu64 " resume_fail_timer=%" PRIu64
                " resume_fail_lookup=%" PRIu64 " resume_fail_target=%" PRIu64,
                resume_resolved, light_resumes, resume_fail[0], resume_fail[1], resume_fail[2],
                resume_fail[3], resume_fail[4], resume_fail[5]);
            {
                /* The fixed charge per exit: every system call, abort and trap passes through
                   hv_helper. Nothing else in this report measures it. */
                uint64_t all_calls = 0, all_ticks = 0;
                for (unsigned k = 0; k < 12; k++) { all_calls += helpers[k]; all_ticks += helper_ticks[k]; }
                uint64_t sys_calls = helpers[HV_OP_EXCEPTION] + helpers[HV_OP_MRS] +
                                     helpers[HV_OP_MSR] + helpers[HV_OP_SYS];
                uint64_t sys_ticks = helper_ticks[HV_OP_EXCEPTION] + helper_ticks[HV_OP_MRS] +
                                     helper_ticks[HV_OP_MSR] + helper_ticks[HV_OP_SYS];
                debug_line(&report, " helper_all_calls=%" PRIu64 " helper_all_ticks=%" PRIu64
                    " helper_syscall_calls=%" PRIu64 " helper_syscall_ticks=%" PRIu64,
                    all_calls, all_ticks, sys_calls, sys_ticks);
            }
            {
                /* Which system registers actually cost the exits: the names to inline. */
                uint32_t key[5] = {0};
                uint64_t hreads[5] = {0}, hwrites[5] = {0};
                unsigned hot = hv_sysreg_hot(key, hreads, hwrites, 5);
                for (unsigned k = 0; k < hot; k++)
                    debug_line(&report, " sysreg_hot_%u_key=%u sysreg_hot_%u_reads=%" PRIu64
                        " sysreg_hot_%u_writes=%" PRIu64,
                        k, key[k], k, hreads[k], k, hwrites[k]);
            }
            if (pthread_mutex_trylock(&machine.tr_mu) == 0) {
                debug_line(&report, " jit_bytes=%zu jit_translations=%" PRIu64
                    " jit_ticks=%" PRIu64 " jit_flushes=%u jit_capacity_bytes=%zu jit_full_requests=%" PRIu64
                    " jit_mapped_runs=%" PRIu64 " jit_mapped_insns=%" PRIu64
                    " jit_mapped_memory_insns=%" PRIu64,
                    __atomic_load_n(&machine.jit.used, __ATOMIC_RELAXED) * 4,
                    machine.stats.translations, machine.perf_translate_ticks, machine.jit_gen,
                    machine.jit.capacity * 4, machine.stats.flush_full,
                    __atomic_load_n(&machine.perf_map_runs, __ATOMIC_RELAXED),
                    __atomic_load_n(&machine.perf_map_insns, __ATOMIC_RELAXED),
                    __atomic_load_n(&machine.perf_map_memory_insns, __ATOMIC_RELAXED));
                /* Compile work during this sampling interval and its peak so far: a stall that
                   lines up with a spike here is the JIT rebuilding, not the guest working. */
                static uint64_t ticks_seen, blocks_seen, ticks_peak, blocks_peak;
                uint64_t ticks_now = machine.perf_translate_ticks;
                uint64_t blocks_now = machine.stats.translations;
                uint64_t ticks_delta = ticks_now >= ticks_seen ? ticks_now - ticks_seen : 0;
                uint64_t blocks_delta = blocks_now >= blocks_seen ? blocks_now - blocks_seen : 0;
                ticks_seen = ticks_now;
                blocks_seen = blocks_now;
                if (ticks_delta > ticks_peak) ticks_peak = ticks_delta;
                if (blocks_delta > blocks_peak) blocks_peak = blocks_delta;
                debug_line(&report, " jit_ticks_1s=%" PRIu64 " jit_blocks_1s=%" PRIu64
                    " jit_ticks_peak=%" PRIu64 " jit_blocks_peak=%" PRIu64,
                    ticks_delta, blocks_delta, ticks_peak, blocks_peak);
                HvJitProfile *p = machine.jit_profile;
                debug_line(&report, " jit_sampling=%d", p != NULL);
                if (p) debug_line(&report, " jit_sample_stride=%u jit_sampled=%" PRIu64
                    " jit_sample_repeats=%" PRIu64 " jit_sample_after_flush=%" PRIu64
                    " jit_sample_changed=%" PRIu64 " jit_sample_collisions=%" PRIu64
                    " jit_sample_compile_ticks=%" PRIu64 " jit_sample_repeat_ticks=%" PRIu64
                    " jit_sample_after_flush_ticks=%" PRIu64 " jit_sample_overhead_ticks=%" PRIu64,
                    HV_JIT_PROFILE_STRIDE, p->sampled, p->repeats, p->after_flush, p->changed, p->collisions,
                    p->compile_ticks, p->repeat_ticks, p->after_flush_ticks, p->overhead_ticks);
                pthread_mutex_unlock(&machine.tr_mu);
            }
            HvFbDisplay *fb = board.fb;
            if (fb && pthread_mutex_trylock(&fb->mu) == 0) {
                debug_line(&report, " gpu_scanout_sample=1 gpu_output_active=%d virtio=%d"
                    " scanout_updates=%" PRIu64 " scanout_wait_flush=%d",
                    fb->active, fb->virtio_scanout, fb->updates, fb->blob_waiting_for_flush);
                pthread_mutex_unlock(&fb->mu);
            } else debug_line(&report, " gpu_scanout_sample=0");
            HvNvme *nvme = board.nvme0;
            if (nvme && pthread_mutex_trylock(&nvme->mu) == 0) {
                uint64_t started_at = __atomic_load_n(&nvme->io_started_at, __ATOMIC_ACQUIRE);
                debug_line(&report, " disk_read_bytes=%" PRIu64 " disk_write_bytes=%" PRIu64
                    " disk_ops=%" PRIu64 " disk_errors=%" PRIu64 " disk_ticks=%" PRIu64
                    " disk_max_ticks=%" PRIu64 " disk_flush_ops=%" PRIu64 " disk_active_ticks=%" PRIu64
                    " disk_pending=%" PRIu64 " disk_queue_ticks=%" PRIu64
                    " disk_completion_ticks=%" PRIu64 " disk_completion_max_ticks=%" PRIu64 " disk_busy=0",
                    nvme->rd_bytes, nvme->wr_bytes, nvme->io_ops, nvme->io_errors, nvme->io_ticks,
                    nvme->io_max_ticks, nvme->io_flush_ops,
                    started_at ? hv_host_counter() - started_at : 0, nvme->io_pending,
                    nvme->io_queue_ticks, nvme->io_completion_ticks, nvme->io_completion_max_ticks);
                pthread_mutex_unlock(&nvme->mu);
            } else if (nvme) debug_line(&report, " disk_busy=1");
            if (pthread_mutex_trylock(&machine.dev_mu) == 0) {
                if (board.net)
                    debug_line(&report, " net_rx_bytes=%" PRIu64 " net_tx_bytes=%" PRIu64
                        " net_rx_dropped=%" PRIu64, board.net->rx_bytes, board.net->tx_bytes, board.net->rx_dropped);
                pthread_mutex_unlock(&machine.dev_mu);
            }
        } else debug_line(&report, " ready=0");
        pthread_mutex_unlock(&media_mutex);
    }
    return (*env)->NewStringUTF(env, report.text);
}

static jint *copy_video_image(const HvFbImage *image, int state) {
    if (!image->pixels || !image->width || !image->height) return NULL;
    int bgra = image->fourcc == HV_FB_AR24 || image->fourcc == HV_FB_XR24;
    int rgb10 = image->fourcc == HV_FB_AB30;
    if (!bgra && !rgb10 && image->fourcc != HV_FB_AB24 && image->fourcc != HV_FB_XB24)
        return NULL;
    uint32_t longest = image->width > image->height ? image->width : image->height;
    uint32_t width = image->width, height = image->height;
    if (longest > 2560) {
        width = (uint64_t)width * 2560 / longest;
        height = (uint64_t)height * 2560 / longest;
    }
    if (!width || !height) return NULL;
    jint *result = malloc((4 + (size_t)width * height) * sizeof *result);
    if (!result) return NULL;
    result[0] = width;
    result[1] = height;
    result[2] = state;
    result[3] = 0;
    jint *dest = result + 4;
    for (uint32_t row = 0; row < height; row++) {
        const uint8_t *source = image->pixels + (size_t)(row * image->height / height) * image->stride;
        for (uint32_t col = 0; col < width; col++) {
            const uint8_t *pixel = source + (col * image->width / width) * 4u;
            if (rgb10) {
                uint32_t packed;
                memcpy(&packed, pixel, sizeof packed);
                *dest++ = 0xff000000u | ((packed & 0x3fcu) << 14) |
                    ((packed >> 4) & 0xff00u) | ((packed >> 22) & 255);
            } else {
                *dest++ = 0xff000000u | ((uint32_t)pixel[bgra ? 2 : 0] << 16) |
                    ((uint32_t)pixel[1] << 8) | pixel[bgra ? 0 : 2];
            }
        }
    }
    return result;
}

JNIEXPORT jobjectArray JNICALL Java_org_windowsios_android_VmNative_videoOutputs(JNIEnv *env, jclass type) {
    (void)type;
    enum { FIXED_OUTPUTS = 3, MAX_CANDIDATES = 8, MAX_OUTPUTS = FIXED_OUTPUTS + MAX_CANDIDATES + 1 };
    jint *images[MAX_OUTPUTS] = {0};
    jint metadata[MAX_OUTPUTS][4] = {0};
    int count = FIXED_OUTPUTS;
    pthread_mutex_lock(&media_mutex);
    HvFbDisplay *fb = atomic_load_explicit(&ready, memory_order_acquire) ? board.fb : NULL;
    if (fb) {
        pthread_mutex_lock(&machine.dev_mu);
        pthread_mutex_lock(&fb->mu);
        HvFbImage image;
        if (hv_fb_display_ramfb_image(fb, &image) == 0)
            images[0] = copy_video_image(&image, fb->active && !fb->virtio_scanout);
        if (fb->active && fb->virtio_scanout && hv_frame_dma_read_sync(fb->dma_fd, 0) == 0) {
            image = (HvFbImage){fb->fb_host, fb->width, fb->height, fb->stride, fb->fourcc};
            images[1] = copy_video_image(&image, fb->blob_waiting_for_flush ? 2 : 1);
            if (hv_frame_dma_read_sync(fb->dma_fd, 1) != 0) {
                free(images[1]);
                images[1] = NULL;
            }
        }
        HvVirtioGpu *gpu = board.gpu;
        int gpu_locked = gpu && pthread_mutex_trylock(&gpu->resource_mu) == 0;
        if (gpu_locked && hv_virtio_gpu_pending_image(gpu, &image) == 0)
            images[2] = copy_video_image(&image, 2);
        pthread_mutex_unlock(&fb->mu);
        if (gpu_locked) {
            uint32_t budget = 32u << 20;
            for (HvVirtioGpuResource *resource = gpu->resources; resource; resource = resource->next) {
                if (!resource->shadow || resource->id == gpu->scanout_resource ||
                    resource->id == gpu->pending_scanout_resource) continue;
                if (count == FIXED_OUTPUTS + MAX_CANDIDATES) {
                    metadata[count++][2] = 6;
                    break;
                }
                jint *description = metadata[count];
                description[0] = resource->width;
                description[1] = resource->height;
                description[2] = resource->nbacking ? 5 : 4;
                description[3] = (jint)resource->id;
                if (resource->nbacking && resource->shadow_size <= budget) {
                    uint8_t *backing = malloc(resource->shadow_size);
                    budget -= resource->shadow_size;
                    if (backing && hv_virtio_gpu_copy_2d_backing(gpu, resource, backing) == 0) {
                        image = (HvFbImage){backing, resource->width, resource->height, resource->stride,
                            resource->format == 1 ? HV_FB_AR24 : HV_FB_XR24};
                        images[count] = copy_video_image(&image, 3);
                        if (images[count]) images[count][3] = description[3];
                    }
                    free(backing);
                }
                count++;
            }
            pthread_mutex_unlock(&gpu->resource_mu);
        }
        pthread_mutex_unlock(&machine.dev_mu);
    }
    pthread_mutex_unlock(&media_mutex);

    jclass array_class = (*env)->FindClass(env, "[I");
    jobjectArray result = array_class ? (*env)->NewObjectArray(env, count, array_class, NULL) : NULL;
    for (int index = 0; index < count; index++) {
        jint *pixels = images[index];
        if (!pixels && index < FIXED_OUTPUTS) continue;
        if (result && !(*env)->ExceptionCheck(env)) {
            jsize length = pixels ? 4 + pixels[0] * pixels[1] : 4;
            jintArray frame = (*env)->NewIntArray(env, length);
            if (frame) {
                (*env)->SetIntArrayRegion(env, frame, 0, length, pixels ? pixels : metadata[index]);
                if (!(*env)->ExceptionCheck(env)) (*env)->SetObjectArrayElement(env, result, index, frame);
                (*env)->DeleteLocalRef(env, frame);
            }
        }
        free(pixels);
    }
    return result;
}

JNIEXPORT jlong JNICALL Java_org_windowsios_android_VmNative_dimensions(JNIEnv *env, jclass type) {
    (void)env;
    (void)type;
    if (pthread_mutex_trylock(&media_mutex) != 0) return 0;
    jlong result = 0;
    unsigned id = atomic_load(&selected_output);
    HvFbDisplay *fb = atomic_load_explicit(&ready, memory_order_acquire) ?
        hv_display_source(board.gpu, &ramfb_output, id) : NULL;
    if (fb && pthread_mutex_trylock(&fb->mu) == 0) {
        if (hv_display_source_active(fb, id))
            result = (jlong)((uint64_t)fb->width << 32 | fb->height);
        pthread_mutex_unlock(&fb->mu);
    }
    pthread_mutex_unlock(&media_mutex);
    return result;
}

JNIEXPORT void JNICALL Java_org_windowsios_android_VmNative_surface(
    JNIEnv *env, jclass type, jobject surface) {
    (void)type;
    ANativeWindow *replacement = surface ? ANativeWindow_fromSurface(env, surface) : NULL;
    pthread_mutex_lock(&display_mutex);
    if (replacement != window) {
        hv_android_gpu_surface_changed();
        pthread_mutex_lock(&display_stats_mutex);
        present_path = "none";
        pthread_mutex_unlock(&display_stats_mutex);
    }
    if (window) ANativeWindow_release(window);
    window = replacement;
    presented_update_valid = 0;
    pthread_mutex_unlock(&display_mutex);
    hv_fb_display_wake();
}

typedef struct {
    HvFbDisplay *fb;
    uint64_t acquired, released;
    int locked;
} DisplaySource;

static void release_display_source(void *opaque) {
    DisplaySource *source = opaque;
    if (!source->locked) return;
    source->released = hv_host_counter();
    source->locked = 0;
    pthread_mutex_unlock(&source->fb->mu);
}

JNIEXPORT void JNICALL Java_org_windowsios_android_VmNative_waitForFrame(JNIEnv *env, jclass type) {
    (void)env; (void)type;
    uint64_t start = hv_host_counter();
    int changed = hv_fb_display_wait(display_observed_sequence, 50);
    uint64_t elapsed = hv_host_counter() - start;
    pthread_mutex_lock(&display_stats_mutex);
    display_waits++;
    display_event_wakes += changed > 0;
    display_wait_timeouts += changed == 0;
    display_wait_ticks += elapsed;
    pthread_mutex_unlock(&display_stats_mutex);
}

JNIEXPORT jboolean JNICALL Java_org_windowsios_android_VmNative_draw(JNIEnv *env, jclass type) {
    (void)env;
    (void)type;
    display_observed_sequence = hv_fb_display_sequence();
    if (!atomic_load_explicit(&ready, memory_order_acquire) || !board.fb) return JNI_TRUE;
    uint64_t lock_start = hv_host_counter();
    pthread_mutex_lock(&display_mutex);
    unsigned id = atomic_load(&selected_output);
    HvFbDisplay *fb = hv_display_source(board.gpu, &ramfb_output, id);
    if (!fb) { pthread_mutex_unlock(&display_mutex); return JNI_TRUE; }
    pthread_mutex_lock(&fb->mu);
    DisplaySource source = {.fb = fb, .acquired = hv_host_counter(), .locked = 1};
    HvGpuDraw gpu_draw = {.release_source = release_display_source, .opaque = &source};
    int idle = !window || !hv_display_source_active(fb, id) ||
        (fb->virtio_scanout && fb->blob_waiting_for_flush);
    uint64_t update = fb->updates;
    uint64_t generation = fb->generation;
    const char *path = NULL;
    int gpu_path = -1, locked_buffer = 0, copied = 0;
    uint64_t draw_start = 0;
    int bgra = fb->fourcc == HV_FB_AR24 || fb->fourcc == HV_FB_XR24;
    int rgb10 = fb->fourcc == HV_FB_AB30;
    if (window && hv_display_source_active(fb, id) && !fb->blob_waiting_for_flush &&
        fb->fb_host && fb->stride >= fb->width * 4 &&
        (bgra || rgb10 || fb->fourcc == HV_FB_AB24 || fb->fourcc == HV_FB_XB24)) {
        if (fb->virtio_scanout && presented_update_valid && fb == last_presented_fb &&
            generation == last_presented_generation && update == last_presented_update) {
            pthread_mutex_lock(&display_stats_mutex);
            skipped_frames++;
            pthread_mutex_unlock(&display_stats_mutex);
            idle = 1;
            goto done;
        }
        draw_start = hv_host_counter();
        gpu_path = hv_android_gpu_draw(window, fb, &gpu_draw);
        if (gpu_path == -2) {
            pthread_mutex_lock(&display_stats_mutex);
            skipped_frames++;
            pthread_mutex_unlock(&display_stats_mutex);
            draw_start = 0;
            goto done;
        }
        if (gpu_path >= 0) goto done;
        /* A failed independent draw must never read a source already released/replaced. */
        if (!source.locked) goto done;
        if (hv_frame_dma_read_sync(fb->dma_fd, 0) != 0) goto done;
        if (ANativeWindow_getWidth(window) != (int32_t)fb->width ||
            ANativeWindow_getHeight(window) != (int32_t)fb->height)
            ANativeWindow_setBuffersGeometry(window, (int32_t)fb->width, (int32_t)fb->height, WINDOW_FORMAT_RGBA_8888);
        ANativeWindow_Buffer buffer;
        if (ANativeWindow_lock(window, &buffer, NULL) == 0) {
            locked_buffer = 1;
            copied = buffer.width == (int32_t)fb->width && buffer.height == (int32_t)fb->height &&
                buffer.stride >= buffer.width && buffer.format == WINDOW_FORMAT_RGBA_8888;
            if (copied) {
                hv_frame_copy_rgba(buffer.bits, (size_t)buffer.stride * 4,
                    fb->fb_host, fb->stride, fb->width, fb->height, fb->fourcc);
            }
        }
        if (hv_frame_dma_read_sync(fb->dma_fd, 1) != 0) copied = 0;
    }
done:
    release_display_source(&source);
    uint64_t swap_start = draw_start ? hv_host_counter() : 0;
    if (gpu_path >= 0 && hv_android_gpu_swap())
        path = gpu_path == 2 ? "egl-ahardwarebuffer" : gpu_path == 1 ? "egl-dmabuf" : "gles-upload";
    if (locked_buffer && ANativeWindow_unlockAndPost(window) == 0 && copied)
        path = "cpu-copy";
    if (draw_start) {
        uint64_t completed = hv_host_counter();
        GPU_TRACE(PRESENT, generation, update, !path ? 0 : gpu_path == 2 ? 4 : gpu_path >= 0 ? gpu_path + 1 : 3,
                  (swap_start - draw_start) / 24, (completed - swap_start) / 24,
                  lock_start ? (draw_start - lock_start) / 24 : 0);
        pthread_mutex_lock(&display_stats_mutex);
        draw_attempts++;
        draw_ticks += swap_start - draw_start;
        swap_ticks += completed - swap_start;
        if (path) {
            present_path = path;
            presented_frames++;
        } else submit_failures++;
        pthread_mutex_unlock(&display_stats_mutex);
    }
    pthread_mutex_lock(&display_stats_mutex);
    uint64_t held = source.released - source.acquired;
    display_lock_wait_ticks += source.acquired - lock_start;
    display_lock_hold_ticks += held;
    if (held > display_lock_hold_max_ticks) display_lock_hold_max_ticks = held;
    display_copy_ticks += gpu_draw.copy_ticks;
    display_copy_wait_ticks += gpu_draw.copy_wait_ticks;
    if (gpu_draw.copy_wait_ticks > display_copy_wait_max_ticks)
        display_copy_wait_max_ticks = gpu_draw.copy_wait_ticks;
    display_slot_busy += gpu_draw.busy == 1;
    display_producer_busy += gpu_draw.busy == 2;
    pthread_mutex_unlock(&display_stats_mutex);
    GPU_TRACE(PRESENT_STAGES, generation, update, held / 24, gpu_draw.copy_ticks / 24,
        gpu_draw.copy_wait_ticks / 24, gpu_draw.busy);
    if (path) {
        last_presented_update = update;
        last_presented_generation = generation;
        last_presented_fb = fb;
        presented_update_valid = 1;
    }
    pthread_mutex_unlock(&display_mutex);
    return idle;
}

JNIEXPORT void JNICALL Java_org_windowsios_android_VmNative_pointer(
    JNIEnv *env, jclass type, jdouble x, jdouble y, jint buttons, jint wheel) {
    (void)env;
    (void)type;
    if (!(x >= 0 && x <= 1 && y >= 0 && y <= 1) || wheel < -127 || wheel > 127) return;
    if (begin_input()) {
        hv_xhci_tablet(board.usb, (int)(x * 32767), (int)(y * 32767), (uint8_t)buttons & 7, (int8_t)wheel);
        pthread_mutex_unlock(&snapshot_mutex);
    }
}

JNIEXPORT void JNICALL Java_org_windowsios_android_VmNative_multitouch(
    JNIEnv *env, jclass type, jintArray ids, jintArray xs, jintArray ys, jint count) {
    (void)type;
    if (!atomic_load_explicit(&ready, memory_order_acquire) || count < 0 || count > HV_TOUCH_CONTACTS) return;
    if (count == 0) {
        if (begin_input()) {
            hv_xhci_multitouch(board.usb, NULL, NULL, NULL, 0);
            pthread_mutex_unlock(&snapshot_mutex);
        }
        return;
    }
    if (!ids || !xs || !ys || (*env)->GetArrayLength(env, ids) < count ||
        (*env)->GetArrayLength(env, xs) < count || (*env)->GetArrayLength(env, ys) < count) return;
    jint id_values[HV_TOUCH_CONTACTS], x_values[HV_TOUCH_CONTACTS], y_values[HV_TOUCH_CONTACTS];
    (*env)->GetIntArrayRegion(env, ids, 0, count, id_values);
    if ((*env)->ExceptionCheck(env)) return;
    (*env)->GetIntArrayRegion(env, xs, 0, count, x_values);
    if ((*env)->ExceptionCheck(env)) return;
    (*env)->GetIntArrayRegion(env, ys, 0, count, y_values);
    if ((*env)->ExceptionCheck(env)) return;
    uint16_t contact_ids[HV_TOUCH_CONTACTS], contact_x[HV_TOUCH_CONTACTS], contact_y[HV_TOUCH_CONTACTS];
    for (jint index = 0; index < count; index++) {
        if (id_values[index] < 0 || id_values[index] > 255 || x_values[index] < 0 ||
            x_values[index] > 32767 || y_values[index] < 0 || y_values[index] > 32767) return;
        contact_ids[index] = (uint16_t)id_values[index];
        contact_x[index] = (uint16_t)x_values[index];
        contact_y[index] = (uint16_t)y_values[index];
    }
    if (begin_input()) {
        hv_xhci_multitouch(board.usb, contact_ids, contact_x, contact_y, (unsigned)count);
        pthread_mutex_unlock(&snapshot_mutex);
    }
}

JNIEXPORT void JNICALL Java_org_windowsios_android_VmNative_key(
    JNIEnv *env, jclass type, jint usage, jboolean down) {
    (void)env;
    (void)type;
    if (usage > 0 && usage <= 0xe7 && begin_input()) {
        hv_xhci_key(board.usb, (uint8_t)usage, down != 0);
        pthread_mutex_unlock(&snapshot_mutex);
    }
}

JNIEXPORT jint JNICALL Java_org_windowsios_android_VmNative_typeKey(
    JNIEnv *env, jclass type, jint usage, jboolean shifted) {
    (void)env;
    (void)type;
    if (usage < 4 || usage > 0x38 || !begin_input()) return -1;
    int result = hv_xhci_keystroke(board.usb, (uint8_t)usage, shifted != 0);
    pthread_mutex_unlock(&snapshot_mutex);
    return result;
}

JNIEXPORT void JNICALL Java_org_windowsios_android_VmNative_power(JNIEnv *env, jclass type) {
    (void)env;
    (void)type;
    if (begin_input()) {
        hv_winvirt_power_button(&board);
        pthread_mutex_unlock(&snapshot_mutex);
    }
}

JNIEXPORT void JNICALL Java_org_windowsios_android_VmNative_audioFocus(JNIEnv *env, jclass type, jboolean focused) {
    (void)env; (void)type;
    hv_android_audio_focus(focused != 0);
}

JNIEXPORT void JNICALL Java_org_windowsios_android_VmNative_releaseKeys(JNIEnv *env, jclass type) {
    (void)env; (void)type;
    if (begin_input()) {
        hv_xhci_release_keys(board.usb);
        pthread_mutex_unlock(&snapshot_mutex);
    }
}

JNIEXPORT jintArray JNICALL Java_org_windowsios_android_VmNative_screens(JNIEnv *env, jclass type) {
    (void)type;
    jint values[HV_DISPLAY_SOURCES * 3];
    int count = 0;
    if (pthread_mutex_trylock(&media_mutex) != 0) return NULL;
    if (atomic_load_explicit(&ready, memory_order_acquire) && board.gpu) {
        for (unsigned i = 0; i < HV_DISPLAY_SOURCES; i++) {
            unsigned id = i ? i - 1 : HV_DISPLAY_RAMFB;
            HvFbDisplay *fb = hv_display_source(board.gpu, &ramfb_output, id);
            if (!fb) continue;
            if (pthread_mutex_trylock(&fb->mu) != 0) {
                pthread_mutex_unlock(&media_mutex);
                return NULL; /* Keep the UI's previous screen list while a frame is busy. */
            }
            if (hv_display_source_active(fb, id)) {
                values[count++] = id; values[count++] = fb->width; values[count++] = fb->height;
            }
            pthread_mutex_unlock(&fb->mu);
        }
    }
    pthread_mutex_unlock(&media_mutex);
    jintArray result = (*env)->NewIntArray(env, count);
    if (result) (*env)->SetIntArrayRegion(env, result, 0, count, values);
    return result;
}

JNIEXPORT void JNICALL Java_org_windowsios_android_VmNative_selectScreen(JNIEnv *env, jclass type, jint id) {
    (void)env; (void)type;
    if (id < 0 || id >= HV_DISPLAY_SOURCES) return;
    /* The draw thread invalidates its cached image when the framebuffer changes. */
    atomic_store(&selected_output, (unsigned)id);
    hv_fb_display_wake();
}

JNIEXPORT void JNICALL Java_org_windowsios_android_VmNative_preferredResolution(
    JNIEnv *env, jclass type, jint id, jint width, jint height) {
    (void)env; (void)type;
    if (id < 0 || id >= HV_GPU_SCANOUTS || width < 320 || width > 4095 || height < 200 || height > 4095) return;
    if (begin_input()) {
        /* The periodic UI update retries; never wait behind device I/O here. */
        if (pthread_mutex_trylock(&machine.dev_mu) == 0) {
            hv_virtio_gpu_resize(board.gpu, (unsigned)id, (uint32_t)width, (uint32_t)height);
            pthread_mutex_unlock(&machine.dev_mu);
        }
        pthread_mutex_unlock(&snapshot_mutex);
    }
}

JNIEXPORT jboolean JNICALL Java_org_windowsios_android_VmNative_inputReady(JNIEnv *env, jclass type) {
    (void)env; (void)type;
    if (!begin_input()) return JNI_FALSE;
    pthread_mutex_unlock(&snapshot_mutex);
    return JNI_TRUE;
}

JNIEXPORT jint JNICALL Java_org_windowsios_android_VmNative_keyboardLeds(JNIEnv *env, jclass type) {
    (void)env; (void)type;
    return atomic_load_explicit(&ready, memory_order_acquire) && board.usb ?
        (jint)atomic_load(&board.usb->keyboard_leds) : 0;
}
