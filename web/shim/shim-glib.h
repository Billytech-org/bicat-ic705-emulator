/* SPDX-License-Identifier: GPL-2.0-or-later */
/* The few GLib calls the machine sources use, for the lite build (no GLib there). Own code. */
#ifndef SHIM_GLIB_H
#define SHIM_GLIB_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>

typedef char gchar;
typedef int gint;
typedef unsigned int guint;
typedef int gboolean;
typedef uint8_t guint8;
typedef uint32_t guint32;
typedef int64_t gint64;
static inline size_t g_strlcat(char *dest, const char *src, size_t n)
{
    size_t d = strlen(dest), l = strlen(src);
    if (d + 1 < n) { size_t c = l < n - d - 1 ? l : n - d - 1; memcpy(dest + d, src, c); dest[d + c] = 0; }
    return d + l;
}
static inline char *g_strchomp(char *s)
{
    size_t n = strlen(s);
    while (n && (s[n - 1] == ' ' || s[n - 1] == '\t' || s[n - 1] == '\n' || s[n - 1] == '\r')) s[--n] = 0;
    return s;
}
int64_t qemu_clock_get_ns_host_for_glib(void);
#define g_get_monotonic_time() (qemu_clock_get_ns_host_for_glib() / 1000)
typedef uint64_t guint64;
typedef size_t gsize;
typedef void *gpointer;
typedef char **GStrv;
#ifndef TRUE
#define TRUE 1
#define FALSE 0
#endif
#define G_GNUC_UNUSED __attribute__((unused))

typedef struct GError { int domain, code; char *message; } GError;
typedef struct GString { char *str; size_t len, alloc; } GString;
typedef struct GByteArray { uint8_t *data; unsigned len, alloc; } GByteArray;

void *g_malloc(size_t n);
void *g_malloc0(size_t n);
void *g_realloc(void *p, size_t n);
void g_free(void *p);
#define g_new(T, n) ((T *)g_malloc(sizeof(T) * (n)))
#define g_new0(T, n) ((T *)g_malloc0(sizeof(T) * (n)))
#define g_renew(T, p, n) ((T *)g_realloc((p), sizeof(T) * (n)))
char *g_strdup(const char *s);
char *g_strndup(const char *s, size_t n);
char *g_strdup_printf(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
char *g_strdup_vprintf(const char *fmt, va_list ap);
char *g_strconcat(const char *s, ...);
char **g_strsplit(const char *s, const char *delim, int max);
char **g_strsplit_set(const char *s, const char *delims, int max);
char *g_strjoinv(const char *sep, char **v);
void g_strfreev(char **v);
unsigned g_strv_length(char **v);
char *g_strstrip(char *s);
bool g_str_has_prefix(const char *s, const char *p);
bool g_str_has_suffix(const char *s, const char *p);
uint64_t g_ascii_strtoull(const char *s, char **end, unsigned base);
int64_t g_ascii_strtoll(const char *s, char **end, unsigned base);
int g_ascii_xdigit_value(char c);
#define g_ascii_isxdigit(c) (g_ascii_xdigit_value(c) >= 0)
#define g_ascii_isspace(c) ((c) == ' ' || ((c) >= '\t' && (c) <= '\r'))
#define g_ascii_isdigit(c) ((c) >= '0' && (c) <= '9')
#define g_ascii_tolower(c) (((c) >= 'A' && (c) <= 'Z') ? (c) + 32 : (c))
#define g_ascii_toupper(c) (((c) >= 'a' && (c) <= 'z') ? (c) - 32 : (c))
int g_ascii_strcasecmp(const char *a, const char *b);
#define g_strcmp0(a, b) ((a) && (b) ? strcmp((a), (b)) : ((a) ? 1 : ((b) ? -1 : 0)))
#define g_str_equal(a, b) (strcmp((a), (b)) == 0)

GString *g_string_new(const char *init);
GString *g_string_sized_new(size_t n);
GString *g_string_append(GString *g, const char *s);
GString *g_string_append_len(GString *g, const char *s, long n);
GString *g_string_append_c(GString *g, char c);
void g_string_append_printf(GString *g, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
void g_string_printf(GString *g, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
GString *g_string_truncate(GString *g, size_t len);
GString *g_string_erase(GString *g, long pos, long len);
char *g_string_free(GString *g, bool free_segment);

GByteArray *g_byte_array_new(void);
GByteArray *g_byte_array_append(GByteArray *a, const uint8_t *data, unsigned len);
GByteArray *g_byte_array_remove_range(GByteArray *a, unsigned index, unsigned len);
GByteArray *g_byte_array_set_size(GByteArray *a, unsigned len);
void g_byte_array_unref(GByteArray *a);
uint8_t *g_byte_array_free(GByteArray *a, bool free_segment);

void g_error_free(GError *e);
void g_clear_error(GError **e);
/* files: served by the host layer (native: stdio; wasm: none) */
bool g_file_get_contents(const char *path, char **contents, size_t *len, GError **err);
bool g_file_set_contents(const char *path, const char *contents, long len, GError **err);
#define g_getenv getenv

/* auto cleanup */
static inline void g_autoptr_cleanup_generic_gfree(void *p) { g_free(*(void **)p); }
#define g_autofree __attribute__((cleanup(g_autoptr_cleanup_generic_gfree)))
#define _GLIB_AUTOPTR_FUNC_NAME(T) glib_autoptr_cleanup_##T
#define g_autoptr(T) __attribute__((cleanup(_GLIB_AUTOPTR_FUNC_NAME(T)))) T *
#define g_auto(T) __attribute__((cleanup(glib_auto_cleanup_##T))) T
#define G_DEFINE_AUTOPTR_CLEANUP_FUNC(T, func) \
    static inline G_GNUC_UNUSED void _GLIB_AUTOPTR_FUNC_NAME(T)(T **p) { if (*p) func(*p); }
static inline void glib_autoptr_cleanup_GString(GString **p) { if (*p) g_string_free(*p, true); }
static inline void glib_autoptr_cleanup_GByteArray(GByteArray **p) { if (*p) g_byte_array_free(*p, true); }
static inline void glib_autoptr_cleanup_GError(GError **p) { if (*p) g_error_free(*p); }
static inline void glib_auto_cleanup_GStrv(GStrv *p) { g_strfreev(*p); }
#define g_steal_pointer(pp) ({ __typeof__(*(pp)) _p = *(pp); *(pp) = NULL; _p; })
#define g_assert(x) do { if (!(x)) abort(); } while (0)
#define g_assert_not_reached() abort()
#define assert(x) g_assert(x)

#endif
