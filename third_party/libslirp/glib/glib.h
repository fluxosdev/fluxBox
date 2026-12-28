/* The part of GLib that libslirp uses, so that fluxBox can be built without GLib.
 *
 * Starting programs, which libslirp only does for slirp_add_exec(), always fails. */
#ifndef FLUXBOX_GLIB_H
#define FLUXBOX_GLIB_H

#include <ctype.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifdef _WIN32
#define G_OS_WIN32
#else
#define G_OS_UNIX
#endif

#define G_LITTLE_ENDIAN 1234
#define G_BIG_ENDIAN 4321
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
#define G_BYTE_ORDER G_BIG_ENDIAN
#else
#define G_BYTE_ORDER G_LITTLE_ENDIAN
#endif
#if UINTPTR_MAX > 0xFFFFFFFFu
#define GLIB_SIZEOF_VOID_P 8
#else
#define GLIB_SIZEOF_VOID_P 4
#endif
#define GLIB_CHECK_VERSION(major, minor, micro) 1

#ifdef __GNUC__
#define G_UNLIKELY(x) __builtin_expect(!!(x), 0)
#define G_GNUC_PRINTF(format, first) __attribute__((__format__(__printf__, format, first)))
#else
#define G_UNLIKELY(x) (x)
#define G_GNUC_PRINTF(format, first)
#endif
#define G_STATIC_ASSERT(x) _Static_assert(x, #x)
#define G_N_ELEMENTS(a) (sizeof(a) / sizeof((a)[0]))
#define GLIB_UNUSED_PARAM(x) (void)(x)

#undef MIN
#undef MAX
#define MIN(a, b) ((a) < (b) ? (a) : (b))
#define MAX(a, b) ((a) > (b) ? (a) : (b))
#ifndef FALSE
#define FALSE 0
#endif
#ifndef TRUE
#define TRUE 1
#endif

typedef char gchar;
typedef int gint;
typedef int gboolean;
typedef void *gpointer;
typedef gchar **GStrv;

/* Byte order */

static inline uint16_t fluxbox_g_be16(uint16_t v)
{
    return G_BYTE_ORDER == G_BIG_ENDIAN ? v : (uint16_t)(v >> 8 | v << 8);
}
static inline uint32_t fluxbox_g_be32(uint32_t v)
{
    return G_BYTE_ORDER == G_BIG_ENDIAN ? v : (uint32_t)fluxbox_g_be16((uint16_t)v) << 16 | fluxbox_g_be16((uint16_t)(v >> 16));
}
#define GUINT16_FROM_BE(v) fluxbox_g_be16(v)
#define GUINT16_TO_BE(v) fluxbox_g_be16(v)
#define GUINT32_FROM_BE(v) fluxbox_g_be32(v)
#define GUINT32_TO_BE(v) fluxbox_g_be32(v)
#define GINT16_FROM_BE(v) ((int16_t)fluxbox_g_be16((uint16_t)(v)))
#define GINT16_TO_BE(v) ((int16_t)fluxbox_g_be16((uint16_t)(v)))
#define GINT32_FROM_BE(v) ((int32_t)fluxbox_g_be32((uint32_t)(v)))
#define GINT32_TO_BE(v) ((int32_t)fluxbox_g_be32((uint32_t)(v)))

/* Messages */

#define fluxbox_g_log(...) ((void)(fputs("Slirp: ", stderr), fprintf(stderr, __VA_ARGS__), fputc('\n', stderr)))
#define g_debug(...) fluxbox_g_log(__VA_ARGS__)
#define g_warning(...) fluxbox_g_log(__VA_ARGS__)
#define g_critical(...) fluxbox_g_log(__VA_ARGS__)
#define g_error(...) (fluxbox_g_log(__VA_ARGS__), abort())
#define g_assert(x) ((x) ? (void)0 : g_error("%s:%d: %s", __FILE__, __LINE__, #x))
#define g_assert_not_reached() g_error("%s:%d: not reached", __FILE__, __LINE__)
#define g_warn_if_fail(x) ((x) ? (void)0 : g_warning("%s:%d: %s", __FILE__, __LINE__, #x))
#define g_warn_if_reached() g_warning("%s:%d: reached", __FILE__, __LINE__)
#define g_return_if_fail(x) \
    do {                    \
        if (!(x)) {         \
            g_critical("%s:%d: %s", __FILE__, __LINE__, #x); \
            return;         \
        }                   \
    } while (0)
#define g_return_val_if_fail(x, value) \
    do {                               \
        if (!(x)) {                    \
            g_critical("%s:%d: %s", __FILE__, __LINE__, #x); \
            return (value);            \
        }                              \
    } while (0)

/* Memory: these never return a null pointer for lack of it. */

#define g_free free
#define g_new(type, n) ((type *)g_malloc(sizeof(type) * (size_t)(n)))
#define g_new0(type, n) ((type *)g_malloc0(sizeof(type) * (size_t)(n)))

static inline void *fluxbox_g_check(void *p, size_t size)
{
    if (!p && size)
        g_error("out of memory");
    return p;
}
static inline void *g_malloc(size_t size) { return fluxbox_g_check(malloc(size), size); }
static inline void *g_malloc0(size_t size) { return fluxbox_g_check(calloc(1, size), size); }
static inline void *g_realloc(void *p, size_t size) { return fluxbox_g_check(realloc(p, size), size); }

/* Strings */

#define g_strerror strerror
#define g_getenv getenv
#define g_snprintf snprintf
#define g_vsnprintf vsnprintf

static inline char *g_strdup(const char *s)
{
    return s ? (char *)memcpy(g_malloc(strlen(s) + 1), s, strlen(s) + 1) : NULL;
}

static inline gboolean g_str_has_prefix(const char *s, const char *prefix)
{
    return strncmp(s, prefix, strlen(prefix)) == 0;
}

static inline int g_ascii_strcasecmp(const char *a, const char *b)
{
    for (;; ++a, ++b) {
        const int x = *a >= 'A' && *a <= 'Z' ? *a + 32 : *a, y = *b >= 'A' && *b <= 'Z' ? *b + 32 : *b;
        if (x != y || !x)
            return x - y;
    }
}

static inline size_t g_strlcpy(char *to, const char *from, size_t size)
{
    const size_t length = strlen(from);
    if (size) {
        const size_t n = MIN(length, size - 1);
        memcpy(to, from, n);
        to[n] = 0;
    }
    return length;
}

static inline char *g_strstr_len(const char *s, ptrdiff_t size, const char *wanted)
{
    const size_t length = strlen(wanted), all = size < 0 ? strlen(s) : (size_t)size;
    for (size_t i = 0; i + length <= all; ++i) {
        if (memcmp(s + i, wanted, length) == 0)
            return (char *)s + i;
        if (!s[i])
            break;
    }
    return NULL;
}

static inline unsigned g_strv_length(gchar **list)
{
    unsigned n = 0;
    while (list[n])
        ++n;
    return n;
}

static inline void g_strfreev(gchar **list)
{
    for (gchar **s = list; s && *s; ++s)
        g_free(*s);
    g_free(list);
}

typedef struct GString {
    char *str;
    size_t len;
} GString;

static inline GString *g_string_new(const char *s)
{
    GString *g = g_new(GString, 1);
    g->str = g_strdup(s ? s : "");
    g->len = strlen(g->str);
    return g;
}

static inline char *g_string_free(GString *g, gboolean all)
{
    char *s = g->str;
    g_free(g);
    if (!all)
        return s;
    g_free(s);
    return NULL;
}

G_GNUC_PRINTF(2, 3) static inline void g_string_append_printf(GString *g, const char *format, ...)
{
    va_list list, again;
    va_start(list, format);
    va_copy(again, list);
    const int n = vsnprintf(NULL, 0, format, list);
    va_end(list);
    if (n > 0) {
        g->str = (char *)g_realloc(g->str, g->len + (size_t)n + 1);
        vsnprintf(g->str + g->len, (size_t)n + 1, format, again);
        g->len += (size_t)n;
    }
    va_end(again);
}

typedef struct GDebugKey {
    const char *key;
    unsigned value;
} GDebugKey;

static inline unsigned g_parse_debug_string(const char *s, const GDebugKey *keys, unsigned count)
{
    unsigned flags = 0;
    while (*s) {
        const size_t n = strcspn(s, ":;, \t");
        for (unsigned i = 0; i < count; ++i)
            if (strlen(keys[i].key) == n && strncmp(keys[i].key, s, n) == 0)
                flags |= keys[i].value;
        s += n;
        s += *s != 0;
    }
    return flags;
}

/* Random numbers; nothing that has to be secret. */

typedef struct GRand {
    uint64_t state;
} GRand;

static inline GRand *g_rand_new(void)
{
    GRand *r = g_new(GRand, 1);
    r->state = ((uint64_t)time(NULL) << 20 ^ (uint64_t)clock() ^ (uint64_t)(uintptr_t)r) | 1;
    return r;
}
static inline void g_rand_free(GRand *r) { g_free(r); }
static inline int g_rand_int_range(GRand *r, int begin, int end)
{
    r->state ^= r->state << 13;
    r->state ^= r->state >> 7;
    r->state ^= r->state << 17;
    return begin + (int)((r->state >> 16) % (uint64_t)(end - begin));
}

/* Programs */

typedef struct GError {
    const char *message;
} GError;
typedef int GPid;
typedef void (*GSpawnChildSetupFunc)(gpointer data);
typedef enum { G_SPAWN_SEARCH_PATH = 4 } GSpawnFlags;

static inline void g_error_free(GError *error) { g_free(error); }

static inline gboolean fluxbox_g_no_programs(GError **error)
{
    *error = g_new(GError, 1);
    (*error)->message = "not supported";
    return FALSE;
}
#define g_shell_parse_argv(line, count, list, error) fluxbox_g_no_programs(error)

static inline gboolean g_spawn_async_with_fds(const char *folder, gchar **list, gchar **environment, GSpawnFlags flags,
                                              GSpawnChildSetupFunc setup, gpointer data, GPid *child, gint in, gint out,
                                              gint err, GError **error)
{
    (void)folder, (void)list, (void)environment, (void)flags, (void)setup, (void)data, (void)child;
    (void)in, (void)out, (void)err;
    return fluxbox_g_no_programs(error);
}

#endif
