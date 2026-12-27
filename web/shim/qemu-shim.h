/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * qemu-shim: the subset of QEMU's device API that qemu-machine/src uses, implemented small and
 * single-threaded, so that the machine sources compile unchanged into the "lite" build (native
 * and wasm) around web/core. Every QEMU header the sources include is a stub in
 * web/shim/include/ that includes this file.
 *
 * Names and signatures follow QEMU 11.1 (GPL-2.0-or-later); the implementation is our own.
 */
#ifndef QEMU_SHIM_H
#define QEMU_SHIM_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <limits.h>
#include <errno.h>
#include <inttypes.h>
#include <math.h>
#include <time.h>
#ifndef SHIM_FREESTANDING
#include <unistd.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#endif

#include "shim-glib.h"

/* ---------------------------------------------------------------- basics */
typedef uint64_t hwaddr;
#define HWADDR_PRIx PRIx64
#define KiB (1ULL << 10)
#define MiB (1ULL << 20)
#define GiB (1ULL << 30)
#define NANOSECONDS_PER_SECOND 1000000000LL
#define SCALE_MS 1000000
#define SCALE_US 1000
#define SCALE_NS 1

#ifndef MIN
#define MIN(a, b) ((a) < (b) ? (a) : (b))
#define MAX(a, b) ((a) > (b) ? (a) : (b))
#endif
#define ARRAY_SIZE(x) (sizeof(x) / sizeof((x)[0]))
#define QEMU_PACKED __attribute__((packed))
#define QEMU_FALLTHROUGH __attribute__((fallthrough))
#define G_GNUC_PRINTF(a, b) __attribute__((format(printf, a, b)))
#define G_NORETURN __attribute__((noreturn))
#define QEMU_BUILD_BUG_ON(x) _Static_assert(!(x), #x)
#define container_of(ptr, type, member) ((type *)((char *)(ptr) - offsetof(type, member)))
#define likely(x) __builtin_expect(!!(x), 1)
#define unlikely(x) __builtin_expect(!!(x), 0)
#define DIV_ROUND_UP(n, d) (((n) + (d) - 1) / (d))
#define ROUND_UP(n, d) (DIV_ROUND_UP(n, d) * (d))
#define QEMU_ALIGN_DOWN(n, m) ((n) / (m) * (m))
#define QEMU_ALIGN_UP(n, m) QEMU_ALIGN_DOWN((n) + (m) - 1, (m))
#define BIT(n) (1UL << (n))
#define BIT_ULL(n) (1ULL << (n))
#define MAKE_64BIT_MASK(shift, length) (((~0ULL) >> (64 - (length))) << (shift))

static inline uint32_t extract32(uint32_t v, int start, int len) { return (v >> start) & (~0U >> (32 - len)); }
static inline uint64_t extract64(uint64_t v, int start, int len) { return (v >> start) & (~0ULL >> (64 - len)); }
static inline int32_t sextract32(uint32_t v, int start, int len) { return ((int32_t)(v << (32 - len - start))) >> (32 - len); }
static inline uint32_t deposit32(uint32_t v, int start, int len, uint32_t f)
{
    uint32_t mask = (~0U >> (32 - len)) << start;
    return (v & ~mask) | ((f << start) & mask);
}
static inline uint64_t deposit64(uint64_t v, int start, int len, uint64_t f)
{
    uint64_t mask = (~0ULL >> (64 - len)) << start;
    return (v & ~mask) | ((f << start) & mask);
}
static inline int ctz32(uint32_t v) { return v ? __builtin_ctz(v) : 32; }
static inline int clz32(uint32_t v) { return v ? __builtin_clz(v) : 32; }
static inline int ctpop32(uint32_t v) { return __builtin_popcount(v); }
static inline uint32_t cpu_to_le32(uint32_t v) { return v; }
static inline uint32_t le32_to_cpu(uint32_t v) { return v; }
static inline uint16_t cpu_to_le16(uint16_t v) { return v; }
static inline uint16_t le16_to_cpu(uint16_t v) { return v; }
static inline uint32_t ldl_le_p(const void *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static inline uint16_t lduw_le_p(const void *p) { uint16_t v; memcpy(&v, p, 2); return v; }
static inline void stl_le_p(void *p, uint32_t v) { memcpy(p, &v, 4); }
static inline void stw_le_p(void *p, uint16_t v) { memcpy(p, &v, 2); }
static inline uint32_t ldl_be_p(const void *p) { uint32_t v; memcpy(&v, p, 4); return __builtin_bswap32(v); }
static inline uint16_t lduw_be_p(const void *p) { uint16_t v; memcpy(&v, p, 2); return __builtin_bswap16(v); }
static inline void stl_be_p(void *p, uint32_t v) { v = __builtin_bswap32(v); memcpy(p, &v, 4); }
static inline uint64_t muldiv64(uint64_t a, uint32_t b, uint32_t c) { return (uint64_t)(((unsigned __int128)a * b) / c); }
/* qemu/bcd.h */
static inline uint8_t from_bcd(uint8_t v) { return ((v >> 4) * 10) + (v & 15); }
static inline uint8_t to_bcd(uint8_t v) { return ((v / 10) << 4) | (v % 10); }
/* qemu/notify.h: exit notifiers never run in the web engine (the page keeps the settings) */
typedef struct Notifier { void (*notify)(struct Notifier *n, void *data); struct Notifier *next; } Notifier;
static inline void qemu_add_exit_notifier(Notifier *n) { (void)n; }
/* exec/icount.h: virtual time is always instruction counted in the lite engines */
int64_t icount_get_raw(void);
static inline int icount_enabled(void) { return 1; }
static inline int clz64(uint64_t v) { return v ? __builtin_clzll(v) : 64; }
time_t mktimegm(struct tm *tm);
static inline void rcu_register_thread(void) { }
static inline void rcu_unregister_thread(void) { }
static inline uint32_t bswap32(uint32_t v) { return __builtin_bswap32(v); }
static inline uint16_t bswap16(uint16_t v) { return __builtin_bswap16(v); }

/* atomics: single-threaded */
#define qatomic_read(p) (*(p))
#define qatomic_set(p, v) (*(p) = (v))
#define qatomic_inc(p) ((*(p))++)
#define qatomic_dec(p) ((*(p))--)
#define qatomic_or(p, v) (*(p) |= (v))
#define qatomic_and(p, v) (*(p) &= (v))
#define qatomic_xchg(p, v) ({ __typeof__(*(p)) _o = *(p); *(p) = (v); _o; })
#define qatomic_fetch_inc(p) ((*(p))++)
#define qatomic_load_acquire(p) (*(p))
#define qatomic_store_release(p, v) (*(p) = (v))
#define smp_mb() do { } while (0)
#define smp_wmb() do { } while (0)
#define smp_rmb() do { } while (0)

/* ---------------------------------------------------------------- errors, log */
typedef struct Error { char *msg; } Error;
extern Error *error_fatal;
extern Error *error_abort;
void error_setg_impl(Error **errp, const char *fmt, ...) G_GNUC_PRINTF(2, 3);
#define error_setg(errp, ...) error_setg_impl(errp, __VA_ARGS__)
#define error_setg_errno(errp, err, fmt, ...) error_setg_impl(errp, fmt ": %s", ##__VA_ARGS__, strerror(err))
void error_propagate(Error **dst, Error *src);
void error_free(Error *e);
void error_report_err(Error *e);
#define error_prepend(errp, ...) ((void)(errp))
#ifndef O_BINARY
#define O_BINARY 0
#endif
const char *error_get_pretty(const Error *e);
void error_report(const char *fmt, ...) G_GNUC_PRINTF(1, 2);
void warn_report(const char *fmt, ...) G_GNUC_PRINTF(1, 2);
void info_report(const char *fmt, ...) G_GNUC_PRINTF(1, 2);
#define ERRP_GUARD() do { } while (0)

#define LOG_GUEST_ERROR (1 << 11)
#define LOG_UNIMP       (1 << 10)
#define CPU_LOG_INT     (1 << 4)
extern int qemu_loglevel;
void qemu_log(const char *fmt, ...) G_GNUC_PRINTF(1, 2);
#define qemu_log_mask(mask, ...) do { if (qemu_loglevel & (mask)) qemu_log(__VA_ARGS__); } while (0)
#define qemu_loglevel_mask(m) (qemu_loglevel & (m))

/* ---------------------------------------------------------------- QOM-lite */
typedef struct TypeImpl *Type;
typedef struct ObjectClass ObjectClass;
typedef struct Object Object;
typedef struct Visitor Visitor;
typedef struct InterfaceInfo { const char *type; } InterfaceInfo;

typedef void ObjectPropertyAccessor(Object *obj, Visitor *v, const char *name, void *opaque, Error **errp);
typedef void ObjectPropertyRelease(Object *obj, const char *name, void *opaque);
typedef char *(*ObjStrGet)(Object *, Error **);
typedef void (*ObjStrSet)(Object *, const char *, Error **);

typedef struct ObjectProperty {
    char *name, *type;
    ObjectPropertyAccessor *get, *set;
    ObjStrGet sget;
    ObjStrSet sset;
    void *opaque;
    struct ObjectProperty *next;
} ObjectProperty;

struct ObjectClass {
    Type type;
    ObjectProperty *props;
};

struct Object {
    ObjectClass *klass;
    ObjectProperty *props;
    Object *parent;
    char *name;            /* child name under parent */
    Object *children, *sibling;
};

typedef struct TypeInfo {
    const char *name;
    const char *parent;
    size_t instance_size;
    size_t instance_align;
    void (*instance_init)(Object *obj);
    void (*instance_post_init)(Object *obj);
    void (*instance_finalize)(Object *obj);
    bool abstract;
    size_t class_size;
    void (*class_init)(ObjectClass *klass, const void *data);
    void (*class_base_init)(ObjectClass *klass, const void *data);
    const void *class_data;
    const InterfaceInfo *interfaces;
} TypeInfo;

Type type_register_static(const TypeInfo *info);
void type_register_static_array(const TypeInfo *infos, int nr);
#define DEFINE_TYPES(type_array) \
    static void do_qemu_init_ ## type_array(void) { type_register_static_array(type_array, ARRAY_SIZE(type_array)); } \
    type_init(do_qemu_init_ ## type_array)

/* module init: each type_init() adds a constructor that queues the function */
void shim_register_module_init(void (*fn)(void));
#define type_init(function) \
    static void __attribute__((constructor)) do_qemu_init_ ## function(void) { shim_register_module_init(function); }
#define block_init type_init
#define opts_init type_init

Object *object_new(const char *typename);
ObjectClass *object_get_class(Object *obj);
ObjectClass *object_class_by_name(const char *typename);
const char *object_get_typename(Object *obj);
const char *object_class_get_name(ObjectClass *klass);
bool object_dynamic_cast_ok(Object *obj, const char *typename);
#define object_dynamic_cast(obj, t) (object_dynamic_cast_ok((Object *)(obj), (t)) ? (Object *)(obj) : NULL)
void object_unref(void *obj);
void object_ref(void *obj);
void object_property_add_child(Object *obj, const char *name, Object *child);
Object *object_resolve_path(const char *path, bool *ambiguous);
Object *object_resolve_path_component(Object *parent, const char *part);
ObjectProperty *object_property_add(Object *obj, const char *name, const char *type,
                                    ObjectPropertyAccessor *get, ObjectPropertyAccessor *set,
                                    ObjectPropertyRelease *release, void *opaque);
ObjectProperty *object_class_property_add(ObjectClass *klass, const char *name, const char *type,
                                          ObjectPropertyAccessor *get, ObjectPropertyAccessor *set,
                                          ObjectPropertyRelease *release, void *opaque);
ObjectProperty *object_class_property_add_str(ObjectClass *klass, const char *name, ObjStrGet get, ObjStrSet set);
ObjectProperty *object_property_add_str(Object *obj, const char *name, ObjStrGet get, ObjStrSet set);
typedef enum { OBJ_PROP_FLAG_READ = 1, OBJ_PROP_FLAG_WRITE = 2, OBJ_PROP_FLAG_READWRITE = 3 } ObjectPropertyFlags;
ObjectProperty *object_property_add_uint32_ptr(Object *obj, const char *name, uint32_t *v, ObjectPropertyFlags flags);
ObjectProperty *object_property_add_uint64_ptr(Object *obj, const char *name, uint64_t *v, ObjectPropertyFlags flags);
ObjectProperty *object_property_add_bool(Object *obj, const char *name, bool (*get)(Object *, Error **),
                                         void (*set)(Object *, bool, Error **));
uint64_t object_property_get_uint(Object *obj, const char *name, Error **errp);
bool object_property_set_uint(Object *obj, const char *name, uint64_t value, Error **errp);
bool object_property_set_str(Object *obj, const char *name, const char *value, Error **errp);
char *object_property_get_str(Object *obj, const char *name, Error **errp);
bool object_property_set_int(Object *obj, const char *name, int64_t value, Error **errp);
bool object_property_set_bool(Object *obj, const char *name, bool value, Error **errp);
bool object_property_set_link(Object *obj, const char *name, Object *value, Error **errp);
/* "qom-set": parse value text for any property; returns false with *err text on failure */
bool shim_qom_set(const char *path, const char *prop, const char *value, char **err);
char *shim_qom_get(const char *path, const char *prop);

#define OBJECT(obj) ((Object *)(obj))
#define OBJECT_CLASS(c) ((ObjectClass *)(c))
#define OBJECT_GET_CLASS(cls, obj, name) ((cls *)object_get_class(OBJECT(obj)))
#define OBJECT_CHECK(type, obj, name) ((type *)(obj))
#define OBJECT_CLASS_CHECK(cls, c, name) ((cls *)(c))

#define DECLARE_INSTANCE_CHECKER(InstanceType, OBJ_NAME, TYPENAME) \
    static inline G_GNUC_UNUSED InstanceType *OBJ_NAME(const void *obj) { return (InstanceType *)obj; }
#define DECLARE_CLASS_CHECKERS(ClassType, OBJ_NAME, TYPENAME) \
    static inline G_GNUC_UNUSED ClassType *OBJ_NAME##_GET_CLASS(const void *obj) { return (ClassType *)object_get_class(OBJECT(obj)); } \
    static inline G_GNUC_UNUSED ClassType *OBJ_NAME##_CLASS(const void *klass) { return (ClassType *)klass; }
#define DECLARE_OBJ_CHECKERS(InstanceType, ClassType, OBJ_NAME, TYPENAME) \
    DECLARE_INSTANCE_CHECKER(InstanceType, OBJ_NAME, TYPENAME) \
    DECLARE_CLASS_CHECKERS(ClassType, OBJ_NAME, TYPENAME)
#define OBJECT_DECLARE_SIMPLE_TYPE(InstanceType, MODULE_OBJ_NAME) \
    typedef struct InstanceType InstanceType; \
    G_DEFINE_AUTOPTR_CLEANUP_FUNC(InstanceType, object_unref) \
    DECLARE_INSTANCE_CHECKER(InstanceType, MODULE_OBJ_NAME, TYPE_##MODULE_OBJ_NAME)
#define OBJECT_DECLARE_TYPE(InstanceType, ClassType, MODULE_OBJ_NAME) \
    typedef struct InstanceType InstanceType; \
    typedef struct ClassType ClassType; \
    G_DEFINE_AUTOPTR_CLEANUP_FUNC(InstanceType, object_unref) \
    DECLARE_OBJ_CHECKERS(InstanceType, ClassType, MODULE_OBJ_NAME, TYPE_##MODULE_OBJ_NAME)

#define TYPE_OBJECT "object"
#define TYPE_INTERFACE "interface"

/* visitors: one scalar, from or to text */
struct Visitor { bool input; const char *in; char out[128]; };
bool visit_type_uint8(Visitor *v, const char *name, uint8_t *obj, Error **errp);
bool visit_type_uint16(Visitor *v, const char *name, uint16_t *obj, Error **errp);
bool visit_type_uint32(Visitor *v, const char *name, uint32_t *obj, Error **errp);
bool visit_type_uint64(Visitor *v, const char *name, uint64_t *obj, Error **errp);
bool visit_type_int32(Visitor *v, const char *name, int32_t *obj, Error **errp);
bool visit_type_int64(Visitor *v, const char *name, int64_t *obj, Error **errp);
bool visit_type_int(Visitor *v, const char *name, int64_t *obj, Error **errp);
bool visit_type_bool(Visitor *v, const char *name, bool *obj, Error **errp);
bool visit_type_str(Visitor *v, const char *name, char **obj, Error **errp);

/* ---------------------------------------------------------------- memory */
typedef struct MemTxAttrs { unsigned unspecified : 1; } MemTxAttrs;
#define MEMTXATTRS_UNSPECIFIED ((MemTxAttrs){ .unspecified = 1 })
typedef uint32_t MemTxResult;
#define MEMTX_OK 0
#define MEMTX_ERROR 1
#define MEMTX_DECODE_ERROR 2

enum device_endian { DEVICE_NATIVE_ENDIAN, DEVICE_BIG_ENDIAN, DEVICE_LITTLE_ENDIAN };

typedef struct MemoryRegionOps {
    uint64_t (*read)(void *opaque, hwaddr addr, unsigned size);
    void (*write)(void *opaque, hwaddr addr, uint64_t data, unsigned size);
    MemTxResult (*read_with_attrs)(void *opaque, hwaddr addr, uint64_t *data, unsigned size, MemTxAttrs attrs);
    MemTxResult (*write_with_attrs)(void *opaque, hwaddr addr, uint64_t data, unsigned size, MemTxAttrs attrs);
    enum device_endian endianness;
    struct { unsigned min_access_size, max_access_size; bool unaligned; bool (*accepts)(void *, hwaddr, unsigned, bool, MemTxAttrs); } valid;
    struct { unsigned min_access_size, max_access_size; bool unaligned; } impl;
} MemoryRegionOps;

typedef struct MemoryRegion MemoryRegion;
struct MemoryRegion {
    Object parent_obj;
    const MemoryRegionOps *ops;
    void *opaque;
    Object *owner;
    char *name;
    uint64_t size;
    uint8_t *ram;              /* RAM / ROM-device backing, else NULL */
    bool romd_mode;            /* ROM device: reads go to ram directly */
    bool readonly;
    bool is_container;
    /* placement */
    MemoryRegion *container;
    hwaddr addr;
    int priority;
    MemoryRegion *alias;       /* alias target */
    hwaddr alias_offset;
    MemoryRegion *subregions;  /* sorted by priority, highest first */
    MemoryRegion *next_sub;
    bool enabled;
};

typedef struct MemoryRegionSection {
    MemoryRegion *mr;
    hwaddr offset_within_region;
    hwaddr offset_within_address_space;
    uint64_t size;
} MemoryRegionSection;

typedef struct AddressSpace { MemoryRegion *root; const char *name; } AddressSpace;
extern AddressSpace address_space_memory;
MemoryRegion *get_system_memory(void);

void memory_region_init(MemoryRegion *mr, Object *owner, const char *name, uint64_t size);
void memory_region_init_io(MemoryRegion *mr, Object *owner, const MemoryRegionOps *ops, void *opaque,
                           const char *name, uint64_t size);
bool memory_region_init_ram(MemoryRegion *mr, Object *owner, const char *name, uint64_t size, Error **errp);
bool memory_region_init_ram_nomigrate(MemoryRegion *mr, Object *owner, const char *name, uint64_t size, Error **errp);
bool memory_region_init_rom(MemoryRegion *mr, Object *owner, const char *name, uint64_t size, Error **errp);
bool memory_region_init_rom_device(MemoryRegion *mr, Object *owner, const MemoryRegionOps *ops, void *opaque,
                                   const char *name, uint64_t size, Error **errp);
void memory_region_init_alias(MemoryRegion *mr, Object *owner, const char *name, MemoryRegion *orig,
                              hwaddr offset, uint64_t size);
void memory_region_add_subregion(MemoryRegion *mr, hwaddr offset, MemoryRegion *sub);
void memory_region_add_subregion_overlap(MemoryRegion *mr, hwaddr offset, MemoryRegion *sub, int priority);
void memory_region_del_subregion(MemoryRegion *mr, MemoryRegion *sub);
void memory_region_set_enabled(MemoryRegion *mr, bool enabled);
void memory_region_rom_device_set_romd(MemoryRegion *mr, bool romd_mode);
void *memory_region_get_ram_ptr(MemoryRegion *mr);
uint64_t memory_region_size(MemoryRegion *mr);
bool memory_region_is_ram(MemoryRegion *mr);
void memory_region_set_dirty(MemoryRegion *mr, hwaddr addr, hwaddr size);
void memory_region_flush_rom_device(MemoryRegion *mr, hwaddr addr, hwaddr size);
MemoryRegionSection memory_region_find(MemoryRegion *mr, hwaddr addr, uint64_t size);
void memory_region_unref(MemoryRegion *mr);
void memory_region_ref(MemoryRegion *mr);
const char *memory_region_name(const MemoryRegion *mr);
MemTxResult address_space_read(AddressSpace *as, hwaddr addr, MemTxAttrs attrs, void *buf, hwaddr len);
MemTxResult address_space_write(AddressSpace *as, hwaddr addr, MemTxAttrs attrs, const void *buf, hwaddr len);
/* like address_space_write, but also into ROM (the loader's and the flash controller's write path) */
MemTxResult address_space_write_rom(AddressSpace *as, hwaddr addr, MemTxAttrs attrs, const void *buf, hwaddr len);
MemTxResult address_space_rw(AddressSpace *as, hwaddr addr, MemTxAttrs attrs, void *buf, hwaddr len, bool is_write);
uint32_t address_space_ldl_le(AddressSpace *as, hwaddr addr, MemTxAttrs attrs, MemTxResult *result);
void address_space_stl_le(AddressSpace *as, hwaddr addr, uint32_t val, MemTxAttrs attrs, MemTxResult *result);
void cpu_physical_memory_read(hwaddr addr, void *buf, hwaddr len);
void cpu_physical_memory_write(hwaddr addr, const void *buf, hwaddr len);

/* the lite machine: physical bus seen by the CPU (shim_mem.c) */
uint32_t shim_bus_read(void *opaque, uint32_t pa, int size);
void shim_bus_write(void *opaque, uint32_t pa, uint32_t v, int size);
extern uint8_t **shim_pmap_r, **shim_pmap_w;
void shim_memory_commit(void);   /* rebuild the page maps after layout changes */

/* ---------------------------------------------------------------- irq */
typedef void (*qemu_irq_handler)(void *opaque, int n, int level);
typedef struct IRQState { Object parent_obj; qemu_irq_handler handler; void *opaque; int n; } IRQState;
typedef IRQState *qemu_irq;
static inline void qemu_set_irq(qemu_irq irq, int level) { if (irq) irq->handler(irq->opaque, irq->n, level); }
static inline void qemu_irq_raise(qemu_irq irq) { qemu_set_irq(irq, 1); }
static inline void qemu_irq_lower(qemu_irq irq) { qemu_set_irq(irq, 0); }
static inline void qemu_irq_pulse(qemu_irq irq) { qemu_set_irq(irq, 1); qemu_set_irq(irq, 0); }
qemu_irq qemu_allocate_irq(qemu_irq_handler handler, void *opaque, int n);
qemu_irq *qemu_allocate_irqs(qemu_irq_handler handler, void *opaque, int n);

/* ---------------------------------------------------------------- timers */
typedef enum { QEMU_CLOCK_REALTIME = 0, QEMU_CLOCK_VIRTUAL = 1, QEMU_CLOCK_HOST = 2, QEMU_CLOCK_VIRTUAL_RT = 3 } QEMUClockType;
typedef void QEMUTimerCB(void *opaque);
typedef struct QEMUTimer {
    int64_t expire_time;       /* ns, -1 = not pending */
    QEMUClockType type;
    QEMUTimerCB *cb;
    void *opaque;
    int scale;
    struct QEMUTimer *next;
} QEMUTimer;
int64_t qemu_clock_get_ns(QEMUClockType type);
static inline int64_t qemu_clock_get_ms(QEMUClockType type) { return qemu_clock_get_ns(type) / SCALE_MS; }
static inline int64_t qemu_clock_get_us(QEMUClockType type) { return qemu_clock_get_ns(type) / SCALE_US; }
void timer_init_full(QEMUTimer *ts, QEMUClockType type, int scale, QEMUTimerCB *cb, void *opaque);
QEMUTimer *timer_new(QEMUClockType type, int scale, QEMUTimerCB *cb, void *opaque);
static inline QEMUTimer *timer_new_ns(QEMUClockType t, QEMUTimerCB *cb, void *o) { return timer_new(t, SCALE_NS, cb, o); }
static inline QEMUTimer *timer_new_us(QEMUClockType t, QEMUTimerCB *cb, void *o) { return timer_new(t, SCALE_US, cb, o); }
static inline QEMUTimer *timer_new_ms(QEMUClockType t, QEMUTimerCB *cb, void *o) { return timer_new(t, SCALE_MS, cb, o); }
static inline void timer_init_ns(QEMUTimer *ts, QEMUClockType t, QEMUTimerCB *cb, void *o) { timer_init_full(ts, t, SCALE_NS, cb, o); }
void timer_mod(QEMUTimer *ts, int64_t expire_time);
void timer_mod_ns(QEMUTimer *ts, int64_t expire_time);
void timer_mod_anticipate(QEMUTimer *ts, int64_t expire_time);
void timer_del(QEMUTimer *ts);
void timer_free(QEMUTimer *ts);
bool timer_pending(QEMUTimer *ts);
int64_t timer_expire_time_ns(QEMUTimer *ts);
/* machine loop side */
extern int64_t shim_virtual_ns;       /* virtual time at shim_insn_base instructions */
extern uint64_t shim_insn_base;
extern int64_t shim_ns_per_insn;
int64_t shim_virtual_now(void);       /* live: includes the instructions of the current run */
int64_t shim_next_deadline(void);      /* earliest virtual timer, INT64_MAX if none */
void shim_run_timers(void);            /* fire expired timers (virtual and realtime) */
extern int64_t (*shim_host_ns)(void);  /* host monotonic clock (REALTIME/HOST) */

/* time of day for the RTC */
void qemu_get_timedate(struct tm *tm, time_t offset);
time_t qemu_timedate_diff(struct tm *tm);
extern time_t shim_rtc_base;           /* seconds since the epoch at virtual 0 */

/* ---------------------------------------------------------------- threads (no-ops) */
typedef struct QemuMutex { int dummy; } QemuMutex;
typedef struct QemuCond { int dummy; } QemuCond;
typedef struct QemuSemaphore { int count; } QemuSemaphore;
typedef struct QemuThread { void *(*fn)(void *); void *arg; } QemuThread;
#define QEMU_THREAD_JOINABLE 0
#define QEMU_THREAD_DETACHED 1
static inline void qemu_mutex_init(QemuMutex *m) { (void)m; }
static inline void qemu_mutex_destroy(QemuMutex *m) { (void)m; }
static inline void qemu_mutex_lock(QemuMutex *m) { (void)m; }
static inline void qemu_mutex_unlock(QemuMutex *m) { (void)m; }
static inline void qemu_cond_init(QemuCond *c) { (void)c; }
static inline void qemu_cond_signal(QemuCond *c) { (void)c; }
static inline void qemu_cond_broadcast(QemuCond *c) { (void)c; }
static inline void qemu_sem_init(QemuSemaphore *s, int v) { s->count = v; }
static inline void qemu_sem_post(QemuSemaphore *s) { s->count++; }
static inline void qemu_sem_wait(QemuSemaphore *s) { if (s->count > 0) s->count--; }
static inline int qemu_sem_timedwait(QemuSemaphore *s, int ms) { (void)ms; if (s->count > 0) { s->count--; return 0; } return -1; }
/* a "thread" is recorded, not started: the lite machine steps it (see thd74_dsp lite hook) */
void qemu_thread_create(QemuThread *t, const char *name, void *(*fn)(void *), void *arg, int mode);
static inline bool bql_locked(void) { return true; }
static inline void bql_lock(void) { }
static inline void bql_unlock(void) { }
#define BQL_LOCK_GUARD() do { } while (0)
#define WITH_QEMU_LOCK_GUARD(m) for (int _wq = 1; _wq; _wq = 0)
#define QEMU_LOCK_GUARD(m) do { } while (0)
#define RCU_READ_LOCK_GUARD() do { } while (0)
#define WITH_RCU_READ_LOCK_GUARD() for (int _wr = 1; _wr; _wr = 0)

/* ---------------------------------------------------------------- qdev / sysbus */
typedef struct BusState BusState;
typedef struct NamedGPIO {
    char *name;
    int n_in, n_out;
    qemu_irq *in;
    qemu_irq **out;            /* pointers to the device's output fields */
    struct NamedGPIO *next;
} NamedGPIO;

typedef struct DeviceState {
    Object parent_obj;
    bool realized;
    NamedGPIO *gpios;
    BusState *child_buses;
    BusState *parent_bus;
    char *id;
} DeviceState;

typedef struct Property Property;
typedef void (*DeviceRealize)(DeviceState *dev, Error **errp);
typedef void (*DeviceUnrealize)(DeviceState *dev);
typedef void (*DeviceReset)(DeviceState *dev);
typedef struct VMStateDescription VMStateDescription;
typedef struct DeviceClass {
    ObjectClass parent_class;
    DeviceRealize realize;
    DeviceUnrealize unrealize;
    DeviceReset legacy_reset;
    const Property *props;
    int n_props;
    const char *desc, *fw_name;
    bool user_creatable, hotpluggable;
    const VMStateDescription *vmsd;
    unsigned long categories[1];
    const char *bus_type;
} DeviceClass;

enum { DEVICE_CATEGORY_BRIDGE, DEVICE_CATEGORY_USB, DEVICE_CATEGORY_STORAGE, DEVICE_CATEGORY_NETWORK,
       DEVICE_CATEGORY_INPUT, DEVICE_CATEGORY_DISPLAY, DEVICE_CATEGORY_SOUND, DEVICE_CATEGORY_MISC,
       DEVICE_CATEGORY_CPU, DEVICE_CATEGORY_WATCHDOG, DEVICE_CATEGORY_MAX };
#define set_bit(n, addr) ((addr)[0] |= 1UL << (n))

#define TYPE_DEVICE "device"
#define DEVICE(obj) ((DeviceState *)(obj))
#define DEVICE_CLASS(klass) ((DeviceClass *)(klass))
#define DEVICE_GET_CLASS(obj) ((DeviceClass *)object_get_class(OBJECT(obj)))

struct BusState {
    Object obj;
    DeviceState *parent;
    char *name;
    BusState *next;
};
#define BUS(obj) ((BusState *)(obj))
#define TYPE_BUS "bus"
BusState *qbus_new(const char *typename, DeviceState *parent, const char *name);
void qbus_init(void *bus, size_t size, const char *typename, DeviceState *parent, const char *name);
BusState *qdev_get_child_bus(DeviceState *dev, const char *name);

DeviceState *qdev_new(const char *name);
bool qdev_realize(DeviceState *dev, BusState *bus, Error **errp);
bool qdev_realize_and_unref(DeviceState *dev, BusState *bus, Error **errp);
void device_cold_reset(DeviceState *dev);
void device_class_set_legacy_reset(DeviceClass *dc, DeviceReset dev_reset);
void device_class_set_props_n(DeviceClass *dc, const Property *props, size_t n);
#define device_class_set_props(dc, props) device_class_set_props_n((dc), (props), ARRAY_SIZE(props))
void device_class_set_parent_realize(DeviceClass *dc, DeviceRealize dev_realize, DeviceRealize *parent_realize);

void qdev_init_gpio_in(DeviceState *dev, qemu_irq_handler handler, int n);
void qdev_init_gpio_out(DeviceState *dev, qemu_irq *pins, int n);
void qdev_init_gpio_in_named(DeviceState *dev, qemu_irq_handler handler, const char *name, int n);
void qdev_init_gpio_out_named(DeviceState *dev, qemu_irq *pins, const char *name, int n);
qemu_irq qdev_get_gpio_in(DeviceState *dev, int n);
qemu_irq qdev_get_gpio_in_named(DeviceState *dev, const char *name, int n);
void qdev_connect_gpio_out(DeviceState *dev, int n, qemu_irq pin);
void qdev_connect_gpio_out_named(DeviceState *dev, const char *name, int n, qemu_irq pin);

typedef struct SysBusDevice {
    DeviceState parent_obj;
    int num_mmio;
    struct { hwaddr addr; MemoryRegion *memory; } mmio[32];
    int num_irq;
    qemu_irq *irqp[64];
} SysBusDevice;
typedef struct SysBusDeviceClass { DeviceClass parent_class; } SysBusDeviceClass;
#define TYPE_SYS_BUS_DEVICE "sys-bus-device"
#define SYS_BUS_DEVICE(obj) ((SysBusDevice *)(obj))
#define SYS_BUS_DEVICE_CLASS(klass) ((SysBusDeviceClass *)(klass))
void sysbus_init_mmio(SysBusDevice *dev, MemoryRegion *memory);
void sysbus_init_irq(SysBusDevice *dev, qemu_irq *p);
void sysbus_connect_irq(SysBusDevice *dev, int n, qemu_irq irq);
void sysbus_mmio_map(SysBusDevice *dev, int n, hwaddr addr);
void sysbus_mmio_map_overlap(SysBusDevice *dev, int n, hwaddr addr, int priority);
MemoryRegion *sysbus_mmio_get_region(SysBusDevice *dev, int n);
bool sysbus_realize(SysBusDevice *dev, Error **errp);
bool sysbus_realize_and_unref(SysBusDevice *dev, Error **errp);
DeviceState *sysbus_create_varargs(const char *name, hwaddr addr, ...);
#define sysbus_create_simple(name, addr, irq) sysbus_create_varargs((name), (addr), (irq), NULL)
void create_unimplemented_device(const char *name, hwaddr base, hwaddr size);

/* properties */
typedef enum { PROP_U8, PROP_U16, PROP_U32, PROP_U64, PROP_I32, PROP_I64, PROP_BOOL, PROP_STR, PROP_CHR, PROP_DRIVE, PROP_LINK } PropKind;
struct Property {
    const char *name;
    PropKind kind;
    size_t offset;
    uint64_t defval;
    const char *link_type;
};
#define DEFINE_PROP_UINT8(n, S, f, d)  { .name = (n), .kind = PROP_U8, .offset = offsetof(S, f) + 0 * sizeof(((S *)0)->f == (uint8_t)0), .defval = (d) }
#define DEFINE_PROP_UINT16(n, S, f, d) { .name = (n), .kind = PROP_U16, .offset = offsetof(S, f), .defval = (d) }
#define DEFINE_PROP_UINT32(n, S, f, d) { .name = (n), .kind = PROP_U32, .offset = offsetof(S, f), .defval = (d) }
#define DEFINE_PROP_UINT64(n, S, f, d) { .name = (n), .kind = PROP_U64, .offset = offsetof(S, f), .defval = (d) }
#define DEFINE_PROP_INT32(n, S, f, d)  { .name = (n), .kind = PROP_I32, .offset = offsetof(S, f), .defval = (uint64_t)(int64_t)(d) }
#define DEFINE_PROP_INT64(n, S, f, d)  { .name = (n), .kind = PROP_I64, .offset = offsetof(S, f), .defval = (uint64_t)(int64_t)(d) }
#define DEFINE_PROP_BOOL(n, S, f, d)   { .name = (n), .kind = PROP_BOOL, .offset = offsetof(S, f), .defval = (d) }
#define DEFINE_PROP_STRING(n, S, f)    { .name = (n), .kind = PROP_STR, .offset = offsetof(S, f) }
#define DEFINE_PROP_CHR(n, S, f)       { .name = (n), .kind = PROP_CHR, .offset = offsetof(S, f) }
#define DEFINE_PROP_DRIVE(n, S, f)     { .name = (n), .kind = PROP_DRIVE, .offset = offsetof(S, f) }
#define DEFINE_PROP_LINK(n, S, f, t, T) { .name = (n), .kind = PROP_LINK, .offset = offsetof(S, f), .link_type = (t) }
#define DEFINE_PROP_END_OF_LIST() { 0 }
void qdev_prop_set_uint8(DeviceState *dev, const char *name, uint8_t value);
void qdev_prop_set_uint16(DeviceState *dev, const char *name, uint16_t value);
void qdev_prop_set_uint32(DeviceState *dev, const char *name, uint32_t value);
void qdev_prop_set_uint64(DeviceState *dev, const char *name, uint64_t value);
void qdev_prop_set_int32(DeviceState *dev, const char *name, int32_t value);
void qdev_prop_set_bit(DeviceState *dev, const char *name, bool value);
void qdev_prop_set_string(DeviceState *dev, const char *name, const char *value);
bool shim_global_set(const char *spec);      /* "TYPE.PROP=VALUE", before the machine is created */
void shim_set_poll(void (*fn)(void));        /* called after every slice of CPU time */
void shim_poll(void);

/* ---------------------------------------------------------------- reset / runstate */
typedef void QEMUResetHandler(void *opaque);
void qemu_register_reset(QEMUResetHandler *func, void *opaque);
void qemu_system_reset_request(int reason);
#define SHUTDOWN_CAUSE_GUEST_RESET 5
extern int shim_reset_requested;
void shim_system_reset(void);

#endif
