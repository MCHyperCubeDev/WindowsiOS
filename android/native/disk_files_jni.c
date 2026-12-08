#include "disk_files.h"
#include "disk_lock.h"
#include "disk_maintenance.h"
#include <errno.h>
#include <fcntl.h>
#include <jni.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static void throw_error(JNIEnv *env, int error, const char *operation) {
    if ((*env)->ExceptionCheck(env)) return;
    const char *message = operation;
    switch (error) {
        case EWOULDBLOCK: message = "系统盘正在使用。请先停止虚拟机，关闭其他硬盘浏览页面或等待导入完成。"; break;
        case EBUSY: message = "上次快照恢复被中断，请先打开“系统快照”完成恢复保护。"; break;
        case EROFS: message = "当前是只读模式，请先开启“启用读写”。"; break;
        case EPERM: message = "虚拟机已有暂停状态。请先继续或放弃暂停，再修改系统盘。"; break;
        case EEXIST: message = "同名文件或文件夹已存在。请换个名字，或先重命名、删除原文件。"; break;
        case ENOSPC: message = "磁盘或手机存储空间不足，操作未完成。"; break;
        case ENOKEY: message = "此分区已使用 BitLocker 加密，暂不支持直接读取或写入。"; break;
        case ENOTSUP: message = "此分区没有可识别的 NTFS、FAT 或 exFAT 文件系统。保留分区没有可浏览的文件夹。"; break;
        case ENOENT: message = "文件或文件夹不存在。"; break;
        case ENOTEMPTY: message = "文件夹不是空的，请先处理里面的文件。"; break;
        case ECANCELED: message = "文件传输已取消。"; break;
        case EINVAL: message = "文件名、路径或分区范围无效。"; break;
        case ENOMEM: message = "可用内存不足。"; break;
        default: break;
    }
    (*env)->ThrowNew(env, (*env)->FindClass(env, "java/io/IOException"), message);
}

static char *path_bytes(JNIEnv *env, jbyteArray bytes) {
    if (!bytes) return NULL;
    jsize length = (*env)->GetArrayLength(env, bytes);
    if (length <= 0 || length >= 4096) { throw_error(env, EINVAL, "路径无效。"); return NULL; }
    char *path = calloc((size_t)length + 1, 1);
    if (!path) { throw_error(env, ENOMEM, "内存不足。"); return NULL; }
    (*env)->GetByteArrayRegion(env, bytes, 0, length, (jbyte *)path);
    if ((*env)->ExceptionCheck(env) || memchr(path, 0, (size_t)length)) {
        free(path);
        throw_error(env, EINVAL, "路径无效。");
        return NULL;
    }
    return path;
}

JNIEXPORT jlong JNICALL Java_org_windowsios_android_DiskFiles_open(
    JNIEnv *env, jclass type, jstring image, jstring pause_file) {
    (void)type;
    const char *path = (*env)->GetStringUTFChars(env, image, NULL);
    if (!path) return 0;
    const char *pause = pause_file ? (*env)->GetStringUTFChars(env, pause_file, NULL) : NULL;
    DiskFiles *disk = !pause_file || pause ? disk_files_open(path, pause != NULL, pause) : NULL;
    int error = errno;
    if (pause) (*env)->ReleaseStringUTFChars(env, pause_file, pause);
    (*env)->ReleaseStringUTFChars(env, image, path);
    if (!disk) throw_error(env, error, "无法打开系统盘。请先导入 RAW 硬盘。");
    return (jlong)(intptr_t)disk;
}

JNIEXPORT void JNICALL Java_org_windowsios_android_DiskFiles_select(
    JNIEnv *env, jclass type, jlong handle, jlong offset, jlong length) {
    (void)type;
    if (disk_files_select((DiskFiles *)(intptr_t)handle, offset, length)) {
        int error = errno;
        char message[160];
        snprintf(message, sizeof message, "无法打开分区（错误 %d）。请检查镜像是否完整，或在 Windows 中检查该分区。", error);
        throw_error(env, error, message);
    }
}

struct ListContext {
    JNIEnv *env;
    jobject list;
    jclass entry_class;
    jmethodID constructor, add;
};

static int add_entry(void *opaque, const char *name, int directory, int64_t size) {
    struct ListContext *context = opaque;
    JNIEnv *env = context->env;
    jbyteArray text = (*env)->NewByteArray(env, (jsize)strlen(name));
    if (!text) return -1;
    (*env)->SetByteArrayRegion(env, text, 0, (jsize)strlen(name), (const jbyte *)name);
    jobject entry = (*env)->NewObject(env, context->entry_class, context->constructor, text, (jboolean)directory, (jlong)size);
    if (entry) {
        (*env)->CallBooleanMethod(env, context->list, context->add, entry);
        (*env)->DeleteLocalRef(env, entry);
    }
    (*env)->DeleteLocalRef(env, text);
    return (*env)->ExceptionCheck(env) ? -1 : 0;
}

JNIEXPORT jobject JNICALL Java_org_windowsios_android_DiskFiles_list(
    JNIEnv *env, jclass type, jlong handle, jbyteArray path_arg) {
    (void)type;
    char *path = path_bytes(env, path_arg);
    if (!path) return NULL;
    jclass list_class = (*env)->FindClass(env, "java/util/ArrayList");
    jclass entry_class = (*env)->FindClass(env, "org/windowsios/android/DiskFiles$Entry");
    jobject list = (*env)->NewObject(env, list_class, (*env)->GetMethodID(env, list_class, "<init>", "()V"));
    if (!list || !entry_class) { free(path); return NULL; }
    struct ListContext context = {env, list, entry_class,
        (*env)->GetMethodID(env, entry_class, "<init>", "([BZJ)V"),
        (*env)->GetMethodID(env, list_class, "add", "(Ljava/lang/Object;)Z")};
    int result = disk_files_list((DiskFiles *)(intptr_t)handle, path, add_entry, &context);
    int error = errno;
    free(path);
    if (result) { throw_error(env, error, "无法读取这个文件夹，文件系统可能有错误。"); return NULL; }
    return list;
}

struct ProgressContext {
    JNIEnv *env;
    jobject callback;
    jmethodID update;
};

static int update_progress(void *opaque, int64_t done) {
    struct ProgressContext *context = opaque;
    if (!context->callback) return 0;
    jboolean keep_going = (*context->env)->CallBooleanMethod(context->env, context->callback, context->update, (jlong)done);
    return (*context->env)->ExceptionCheck(context->env) || !keep_going;
}

JNIEXPORT void JNICALL Java_org_windowsios_android_DiskFiles_transfer(
    JNIEnv *env, jclass type, jlong handle, jbyteArray path_arg, jint descriptor,
    jboolean importing, jobject callback) {
    (void)type;
    char *path = path_bytes(env, path_arg);
    if (!path) return;
    struct ProgressContext context = {env, callback, callback ?
        (*env)->GetMethodID(env, (*env)->GetObjectClass(env, callback), "update", "(J)Z") : NULL};
    DiskFiles *disk = (DiskFiles *)(intptr_t)handle;
    int result = importing ? disk_files_import(disk, path, descriptor, update_progress, &context) :
        disk_files_export(disk, path, descriptor, update_progress, &context);
    int error = errno;
    free(path);
    if (result) throw_error(env, error, "文件传输失败。请检查剩余空间、文件权限和文件系统状态。");
}

JNIEXPORT void JNICALL Java_org_windowsios_android_DiskFiles_change(
    JNIEnv *env, jclass type, jlong handle, jbyteArray path_arg, jbyteArray destination_arg, jint operation) {
    (void)type;
    char *path = path_bytes(env, path_arg);
    if (!path) return;
    char *destination = operation == 2 ? path_bytes(env, destination_arg) : NULL;
    if (operation == 2 && !destination) { free(path); return; }
    DiskFiles *disk = (DiskFiles *)(intptr_t)handle;
    int result = operation == 0 ? disk_files_mkdir(disk, path) :
        operation == 1 ? disk_files_delete(disk, path) :
        operation == 2 ? disk_files_rename(disk, path, destination) : -1;
    int error = operation >= 0 && operation <= 2 ? errno : EINVAL;
    free(destination);
    free(path);
    if (result) throw_error(env, error, "修改失败。目录可能非空、受保护，或文件系统有错误。");
}

JNIEXPORT void JNICALL Java_org_windowsios_android_DiskFiles_close(JNIEnv *env, jclass type, jlong handle) {
    (void)type;
    if (disk_files_close((DiskFiles *)(intptr_t)handle))
        throw_error(env, errno, "保存磁盘数据失败，请保留磁盘镜像并检查剩余存储空间。");
}

JNIEXPORT jint JNICALL Java_org_windowsios_android_DiskFiles_acquireLock(JNIEnv *env, jclass type, jstring image) {
    (void)type;
    const char *path = (*env)->GetStringUTFChars(env, image, NULL);
    if (!path) return -1;
    int descriptor = disk_lock_acquire(path), error = errno;
    (*env)->ReleaseStringUTFChars(env, image, path);
    if (descriptor < 0) throw_error(env, error, "无法锁定系统盘。");
    return descriptor;
}

JNIEXPORT void JNICALL Java_org_windowsios_android_DiskFiles_releaseLock(JNIEnv *env, jclass type, jint descriptor) {
    (void)env; (void)type;
    if (descriptor >= 0) close(descriptor);
}

JNIEXPORT void JNICALL Java_org_windowsios_android_DiskFiles_syncDirectory(
    JNIEnv *env, jclass type, jstring path_arg) {
    (void)type;
    const char *path = (*env)->GetStringUTFChars(env, path_arg, NULL);
    if (!path) return;
    int descriptor = open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    int result = descriptor < 0 ? -1 : fsync(descriptor);
    int error = errno;
    if (descriptor >= 0) close(descriptor);
    (*env)->ReleaseStringUTFChars(env, path_arg, path);
    if (result) throw_error(env, error, "无法同步快照目录，请保留恢复目录并重试。");
}

JNIEXPORT void JNICALL Java_org_windowsios_android_DiskFiles_copyImage(
    JNIEnv *env, jclass type, jstring source_arg, jstring destination_arg, jobject callback) {
    (void)type;
    const char *source = (*env)->GetStringUTFChars(env, source_arg, NULL);
    if (!source) return;
    const char *destination = (*env)->GetStringUTFChars(env, destination_arg, NULL);
    if (!destination) { (*env)->ReleaseStringUTFChars(env, source_arg, source); return; }
    struct ProgressContext context = {env, callback, callback ?
        (*env)->GetMethodID(env, (*env)->GetObjectClass(env, callback), "update", "(J)Z") : NULL};
    int result = disk_image_copy(source, destination, update_progress, &context);
    int error = errno;
    (*env)->ReleaseStringUTFChars(env, source_arg, source);
    (*env)->ReleaseStringUTFChars(env, destination_arg, destination);
    if (result) throw_error(env, error, "备份失败，系统盘未修改。请检查手机剩余空间。");
}

JNIEXPORT jint JNICALL Java_org_windowsios_android_DiskFiles_runResizeTool(
    JNIEnv *env, jclass type, jstring program_arg, jstring image_arg,
    jlong offset, jlong length, jlong target, jboolean check, jint lock, jstring log_arg) {
    (void)type;
    const char *program = (*env)->GetStringUTFChars(env, program_arg, NULL);
    const char *image = program ? (*env)->GetStringUTFChars(env, image_arg, NULL) : NULL;
    const char *log_path = image ? (*env)->GetStringUTFChars(env, log_arg, NULL) : NULL;
    if (!program || !image || !log_path) goto release_arguments;
    int result = disk_ntfs_resize(program, image, offset, length, target, check, lock, log_path);
    int error = errno;
    (*env)->ReleaseStringUTFChars(env, program_arg, program);
    (*env)->ReleaseStringUTFChars(env, image_arg, image);
    (*env)->ReleaseStringUTFChars(env, log_arg, log_path);
    if (result < 0) throw_error(env, error, "分区调整进程启动失败。");
    return result;
release_arguments:
    if (program) (*env)->ReleaseStringUTFChars(env, program_arg, program);
    if (image) (*env)->ReleaseStringUTFChars(env, image_arg, image);
    if (log_path) (*env)->ReleaseStringUTFChars(env, log_arg, log_path);
    return -1;
}
