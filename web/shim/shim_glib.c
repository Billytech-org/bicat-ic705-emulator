/* SPDX-License-Identifier: GPL-2.0-or-later */
/* qemu-shim: the GLib subset (shim-glib.h). Own code. */
#include "qemu-shim-hw.h"

void *g_malloc(size_t n) { void *p = malloc(n ? n : 1); if (!p) abort(); return p; }
void *g_malloc0(size_t n) { void *p = calloc(1, n ? n : 1); if (!p) abort(); return p; }
void *g_realloc(void *p, size_t n) { p = realloc(p, n ? n : 1); if (!p) abort(); return p; }
void g_free(void *p) { free(p); }
char *g_strdup(const char *s) { return s ? strcpy(g_malloc(strlen(s) + 1), s) : NULL; }
char *g_strndup(const char *s, size_t n)
{
    size_t l = 0;
    char *r;
    if (!s) return NULL;
    while (l < n && s[l]) l++;
    r = g_malloc(l + 1);
    memcpy(r, s, l);
    r[l] = 0;
    return r;
}
char *g_strdup_vprintf(const char *fmt, va_list ap)
{
    va_list aq;
    int n;
    char *r;
    va_copy(aq, ap);
    n = vsnprintf(NULL, 0, fmt, aq);
    va_end(aq);
    r = g_malloc(n + 1);
    vsnprintf(r, n + 1, fmt, ap);
    return r;
}
char *g_strdup_printf(const char *fmt, ...) { va_list ap; char *r; va_start(ap, fmt); r = g_strdup_vprintf(fmt, ap); va_end(ap); return r; }
char *g_strconcat(const char *s, ...)
{
    GString *g = g_string_new(s);
    va_list ap;
    const char *p;
    va_start(ap, s);
    while ((p = va_arg(ap, const char *))) g_string_append(g, p);
    va_end(ap);
    return g_string_free(g, false);
}

static char **split(const char *s, const char *delim, int max, bool set)
{
    int n = 0, cap = 8;
    char **v = g_new0(char *, cap);
    const char *p = s;
    size_t dl = strlen(delim);
    if (max < 1) max = INT_MAX;
    while (*p || (p == s && 0)) {
        const char *q = NULL;
        if (n + 1 < max) {
            if (set) { q = p + strcspn(p, delim); if (!*q) q = NULL; }
            else q = strstr(p, delim);
        }
        if (n + 2 >= cap) { cap *= 2; v = g_renew(char *, v, cap); }
        if (!q) { v[n++] = g_strdup(p); p += strlen(p); break; }
        v[n++] = g_strndup(p, q - p);
        p = q + (set ? 1 : dl);
        if (!*p) { v[n++] = g_strdup(""); break; }
    }
    v[n] = NULL;
    return v;
}
char **g_strsplit(const char *s, const char *delim, int max) { return split(s, delim, max, false); }
char **g_strsplit_set(const char *s, const char *delims, int max) { return split(s, delims, max, true); }
char *g_strjoinv(const char *sep, char **v)
{
    GString *g = g_string_new("");
    for (int i = 0; v && v[i]; i++) { if (i) g_string_append(g, sep); g_string_append(g, v[i]); }
    return g_string_free(g, false);
}
void g_strfreev(char **v) { if (!v) return; for (int i = 0; v[i]; i++) g_free(v[i]); g_free(v); }
unsigned g_strv_length(char **v) { unsigned n = 0; while (v && v[n]) n++; return n; }
char *g_strstrip(char *s)
{
    char *p = s, *e;
    while (g_ascii_isspace(*p)) p++;
    memmove(s, p, strlen(p) + 1);
    e = s + strlen(s);
    while (e > s && g_ascii_isspace(e[-1])) *--e = 0;
    return s;
}
bool g_str_has_prefix(const char *s, const char *p) { return !strncmp(s, p, strlen(p)); }
bool g_str_has_suffix(const char *s, const char *p) { size_t a = strlen(s), b = strlen(p); return a >= b && !strcmp(s + a - b, p); }
uint64_t g_ascii_strtoull(const char *s, char **end, unsigned base) { return strtoull(s, end, base); }
int64_t g_ascii_strtoll(const char *s, char **end, unsigned base) { return strtoll(s, end, base); }
int g_ascii_xdigit_value(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}
int g_ascii_strcasecmp(const char *a, const char *b)
{
    for (;; a++, b++) {
        int x = g_ascii_tolower(*a), y = g_ascii_tolower(*b);
        if (x != y || !x) return x - y;
    }
}

static void gs_grow(GString *g, size_t add)
{
    if (g->len + add + 1 > g->alloc) {
        g->alloc = (g->len + add + 1) * 2;
        g->str = g_realloc(g->str, g->alloc);
    }
}
GString *g_string_sized_new(size_t n) { GString *g = g_new0(GString, 1); g->alloc = n + 1; g->str = g_malloc0(g->alloc); return g; }
GString *g_string_new(const char *init) { GString *g = g_string_sized_new(16); if (init) g_string_append(g, init); return g; }
GString *g_string_append_len(GString *g, const char *s, long n)
{
    if (n < 0) n = strlen(s);
    gs_grow(g, n);
    memcpy(g->str + g->len, s, n);
    g->len += n;
    g->str[g->len] = 0;
    return g;
}
GString *g_string_append(GString *g, const char *s) { return g_string_append_len(g, s, -1); }
GString *g_string_append_c(GString *g, char c) { return g_string_append_len(g, &c, 1); }
void g_string_append_printf(GString *g, const char *fmt, ...)
{
    va_list ap;
    char *s;
    va_start(ap, fmt);
    s = g_strdup_vprintf(fmt, ap);
    va_end(ap);
    g_string_append(g, s);
    g_free(s);
}
void g_string_printf(GString *g, const char *fmt, ...)
{
    va_list ap;
    char *s;
    va_start(ap, fmt);
    s = g_strdup_vprintf(fmt, ap);
    va_end(ap);
    g->len = 0;
    g_string_append(g, s);
    g_free(s);
}
GString *g_string_truncate(GString *g, size_t len) { if (len < g->len) { g->len = len; g->str[len] = 0; } return g; }
GString *g_string_erase(GString *g, long pos, long len)
{
    if (len < 0 || pos + len > (long)g->len) len = g->len - pos;
    memmove(g->str + pos, g->str + pos + len, g->len - pos - len + 1);
    g->len -= len;
    return g;
}
char *g_string_free(GString *g, bool free_segment)
{
    char *s = g->str;
    if (free_segment) { g_free(s); s = NULL; }
    g_free(g);
    return s;
}

GByteArray *g_byte_array_new(void) { return g_new0(GByteArray, 1); }
GByteArray *g_byte_array_set_size(GByteArray *a, unsigned len)
{
    if (len > a->alloc) { a->alloc = len * 2 + 16; a->data = g_realloc(a->data, a->alloc); }
    a->len = len;
    return a;
}
GByteArray *g_byte_array_append(GByteArray *a, const uint8_t *data, unsigned len)
{
    unsigned o = a->len;
    g_byte_array_set_size(a, o + len);
    memcpy(a->data + o, data, len);
    return a;
}
GByteArray *g_byte_array_remove_range(GByteArray *a, unsigned index, unsigned len)
{
    memmove(a->data + index, a->data + index + len, a->len - index - len);
    a->len -= len;
    return a;
}
void g_byte_array_unref(GByteArray *a) { g_byte_array_free(a, true); }
uint8_t *g_byte_array_free(GByteArray *a, bool free_segment)
{
    uint8_t *d = a->data;
    if (free_segment) { g_free(d); d = NULL; }
    g_free(a);
    return d;
}

void g_error_free(GError *e) { if (e) { g_free(e->message); g_free(e); } }
void g_clear_error(GError **e) { if (e && *e) { g_error_free(*e); *e = NULL; } }

bool g_file_get_contents(const char *path, char **contents, size_t *len, GError **err)
{
#ifdef SHIM_NO_FILES
    (void)path; (void)contents; (void)len;
    if (err) { *err = g_new0(GError, 1); (*err)->message = g_strdup("no files in this build"); }
    return false;
#else
    FILE *f = fopen(path, "rb");
    long n;
    if (!f) {
        if (err) { *err = g_new0(GError, 1); (*err)->message = g_strdup_printf("%s: %s", path, strerror(errno)); }
        return false;
    }
    fseek(f, 0, SEEK_END);
    n = ftell(f);
    fseek(f, 0, SEEK_SET);
    *contents = g_malloc(n + 1);
    n = fread(*contents, 1, n, f);
    (*contents)[n] = 0;
    fclose(f);
    if (len) *len = n;
    return true;
#endif
}
bool g_file_set_contents(const char *path, const char *contents, long len, GError **err)
{
#ifdef SHIM_NO_FILES
    (void)path; (void)contents; (void)len; (void)err;
    return false;
#else
    FILE *f = fopen(path, "wb");
    if (!f) { if (err) { *err = g_new0(GError, 1); (*err)->message = g_strdup(strerror(errno)); } return false; }
    fwrite(contents, 1, len < 0 ? (long)strlen(contents) : len, f);
    fclose(f);
    return true;
#endif
}

extern int64_t (*shim_host_ns)(void);
int64_t qemu_clock_get_ns_host_for_glib(void) { return shim_host_ns(); }
