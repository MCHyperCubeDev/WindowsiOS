#ifndef WINDOWS_IOS_GLIB_COMPAT_H
#define WINDOWS_IOS_GLIB_COMPAT_H

#include <assert.h>
#include <ctype.h>
#include <errno.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/types.h>
#include <arpa/inet.h>

#define G_OS_UNIX 1
#define G_LITTLE_ENDIAN 1234
#define G_BIG_ENDIAN 4321
#if __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
#define G_BYTE_ORDER G_BIG_ENDIAN
#else
#define G_BYTE_ORDER G_LITTLE_ENDIAN
#endif
#define G_STATIC_ASSERT(expression) _Static_assert(expression, #expression)
#define G_N_ELEMENTS(array) (sizeof(array) / sizeof((array)[0]))
#define G_SIZEOF_MEMBER(type, member) sizeof(((type *)0)->member)
#define G_GNUC_PRINTF(format_index, argument_index) __attribute__((format(printf, format_index, argument_index)))
#define G_UNLIKELY(expression) __builtin_expect(!!(expression), 0)
#define GLIB_CHECK_VERSION(major, minor, micro) 1
#define GLIB_UNUSED_PARAM(value) ((void)(value))
#define MIN(left, right) ((left) < (right) ? (left) : (right))
#define MAX(left, right) ((left) > (right) ? (left) : (right))
#define GUINT16_FROM_BE(value) ntohs((uint16_t)(value))
#define GUINT16_TO_BE(value) htons((uint16_t)(value))
#define GUINT32_FROM_BE(value) ntohl((uint32_t)(value))
#define GUINT32_TO_BE(value) htonl((uint32_t)(value))
#define GINT16_FROM_BE(value) ((int16_t)ntohs((uint16_t)(value)))
#define GINT16_TO_BE(value) ((int16_t)htons((uint16_t)(value)))
#define GINT32_FROM_BE(value) ((int32_t)ntohl((uint32_t)(value)))
#define GINT32_TO_BE(value) ((int32_t)htonl((uint32_t)(value)))

typedef char gchar;
typedef int gint;
typedef unsigned int guint;
typedef int gboolean;
#define TRUE 1
#define FALSE 0
typedef void *gpointer;
typedef int GPid;
typedef char **GStrv;
typedef struct _GError { char *message; } GError;
typedef struct _GRand { uint32_t state; } GRand;

typedef struct {
    const char *key;
    unsigned int value;
} GDebugKey;

typedef struct {
    char *str;
    size_t len;
    size_t allocated;
} GString;

typedef void (*GSpawnChildSetupFunc)(gpointer data);
typedef unsigned int GSpawnFlags;
#define G_SPAWN_SEARCH_PATH 1u

static inline void *g_malloc(size_t size) {
    void *memory = malloc(size ? size : 1);
    if (!memory) abort();
    return memory;
}
static inline void *g_malloc0(size_t size) {
    void *memory = calloc(1, size ? size : 1);
    if (!memory) abort();
    return memory;
}
static inline void *g_realloc(void *memory, size_t size) {
    void *replacement = realloc(memory, size ? size : 1);
    if (!replacement) abort();
    return replacement;
}
static inline void g_free(void *memory) { free(memory); }
static inline char *g_strdup(const char *value) {
    if (!value) return NULL;
    size_t length = strlen(value) + 1;
    char *copy = g_malloc(length);
    memcpy(copy, value, length);
    return copy;
}
static inline void *g_memdup2(const void *value, size_t size) {
    void *copy = g_malloc(size);
    memcpy(copy, value, size);
    return copy;
}

#define g_new(type, count) ((type *)g_malloc(sizeof(type) * (count)))
#define g_new0(type, count) ((type *)g_malloc0(sizeof(type) * (count)))

static inline const char *g_strerror(int error) { return strerror(error); }
static inline const char *g_getenv(const char *name) { return getenv(name); }
static inline size_t g_strlcpy(char *destination, const char *source, size_t size) {
    size_t length = strlen(source);
    if (size) {
        size_t copy = length < size - 1 ? length : size - 1;
        memcpy(destination, source, copy);
        destination[copy] = '\0';
    }
    return length;
}
static inline bool g_str_has_prefix(const char *value, const char *prefix) {
    size_t length = strlen(prefix);
    return strncmp(value, prefix, length) == 0;
}
static inline size_t g_strv_length(char **values) {
    size_t count = 0;
    if (values) while (values[count]) count++;
    return count;
}
static inline char *g_strstr_len(const char *haystack, ssize_t length, const char *needle) {
    if (length < 0) return strstr(haystack, needle);
    size_t needle_length = strlen(needle);
    if (!needle_length) return (char *)haystack;
    for (size_t index = 0; index + needle_length <= (size_t)length; index++)
        if (!memcmp(haystack + index, needle, needle_length)) return (char *)(haystack + index);
    return NULL;
}
static inline int g_ascii_strcasecmp(const char *left, const char *right) {
    return strcasecmp(left, right);
}
static inline int g_vsnprintf(char *buffer, size_t size, const char *format, va_list arguments) {
    return vsnprintf(buffer, size, format, arguments);
}
#define g_snprintf snprintf

static inline void g_log_message(const char *level, const char *format, va_list arguments) {
    fprintf(stderr, "libslirp[%s]: ", level);
    vfprintf(stderr, format, arguments);
    fputc('\n', stderr);
}
static inline void g_warning(const char *format, ...) {
    va_list arguments; va_start(arguments, format); g_log_message("warning", format, arguments); va_end(arguments);
}
static inline void g_critical(const char *format, ...) {
    va_list arguments; va_start(arguments, format); g_log_message("critical", format, arguments); va_end(arguments);
}
static inline void g_debug(const char *format, ...) {
    va_list arguments; va_start(arguments, format); g_log_message("debug", format, arguments); va_end(arguments);
}
static inline void g_error(const char *format, ...) {
    va_list arguments; va_start(arguments, format); g_log_message("error", format, arguments); va_end(arguments);
    abort();
}
static inline void g_warn_if_fail(bool expression) { if (!expression) g_warning("assertion failed"); }
static inline void g_warn_if_reached(void) { g_warning("unreachable code reached"); }
static inline void g_assert_not_reached(void) { g_error("unreachable code reached"); }
static inline void g_error_free(GError *error) { if (error) { free(error->message); free(error); } }

#define g_assert(expression) assert(expression)
#define g_return_if_fail(expression) do { if (!(expression)) return; } while (0)
#define g_return_val_if_fail(expression, value) do { if (!(expression)) return (value); } while (0)

static inline GRand *g_rand_new(void) {
    GRand *random = g_new0(GRand, 1);
    random->state = (uint32_t)0x9e3779b9u ^ (uint32_t)(uintptr_t)random;
    return random;
}
static inline void g_rand_free(GRand *random) { g_free(random); }
static inline uint32_t g_rand_next(GRand *random) {
    uint32_t value = random->state ? random->state : 0x6d2b79f5u;
    value ^= value << 13; value ^= value >> 17; value ^= value << 5;
    random->state = value;
    return value;
}
static inline int g_rand_int_range(GRand *random, int begin, int end) {
    unsigned int width = (unsigned int)(end - begin);
    return begin + (int)(g_rand_next(random) % (width ? width : 1));
}

static inline unsigned int g_parse_debug_string(const char *value, const GDebugKey *keys, unsigned int count) {
    unsigned int result = 0;
    if (!value) return result;
    char *copy = g_strdup(value);
    for (char *part = strtok(copy, ",; "); part; part = strtok(NULL, ",; "))
        for (unsigned int index = 0; index < count; index++)
            if (!strcmp(part, keys[index].key)) result |= keys[index].value;
    g_free(copy);
    return result;
}

static inline GString *g_string_new(const char *value) {
    GString *string = g_new0(GString, 1);
    string->allocated = 64;
    string->str = g_malloc(string->allocated);
    string->str[0] = '\0';
    if (value) {
        string->len = strlen(value);
        while (string->len + 1 > string->allocated) string->allocated *= 2;
        string->str = g_realloc(string->str, string->allocated);
        memcpy(string->str, value, string->len + 1);
    }
    return string;
}
static inline void g_string_append_printf(GString *string, const char *format, ...) {
    va_list arguments, copy;
    va_start(arguments, format);
    va_copy(copy, arguments);
    int length = vsnprintf(NULL, 0, format, copy);
    va_end(copy);
    if (length > 0) {
        while (string->len + (size_t)length + 1 > string->allocated) string->allocated *= 2;
        string->str = g_realloc(string->str, string->allocated);
        vsnprintf(string->str + string->len, (size_t)length + 1, format, arguments);
        string->len += (size_t)length;
    }
    va_end(arguments);
}
static inline char *g_string_free(GString *string, gboolean free_segment) {
    char *value = string->str;
    free(string);
    if (free_segment) { free(value); return NULL; }
    return value;
}

static inline gboolean g_shell_parse_argv(const gchar *command, gint *argc, gchar ***argv, GError **error) {
    (void)command; (void)argc; (void)argv; (void)error;
    return 0;
}
static inline void g_strfreev(gchar **values) {
    if (!values) return;
    for (size_t index = 0; values[index]; index++) g_free(values[index]);
    g_free(values);
}
static inline gboolean g_spawn_async_with_fds(const gchar *working_directory, gchar **argv,
    gchar **envp, GSpawnFlags flags, GSpawnChildSetupFunc child_setup, gpointer user_data,
    GPid *child_pid, gint stdin_fd, gint stdout_fd, gint stderr_fd, GError **error) {
    (void)working_directory; (void)argv; (void)envp; (void)flags; (void)child_setup;
    (void)user_data; (void)child_pid; (void)stdin_fd; (void)stdout_fd; (void)stderr_fd; (void)error;
    return 0;
}
static inline gboolean g_spawn_async(const gchar *working_directory, gchar **argv, gchar **envp,
    GSpawnFlags flags, GSpawnChildSetupFunc child_setup, gpointer user_data, GPid *child_pid,
    GError **error) {
    return g_spawn_async_with_fds(working_directory, argv, envp, flags, child_setup, user_data,
                                  child_pid, -1, -1, -1, error);
}

#endif
