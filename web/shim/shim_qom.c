/* SPDX-License-Identifier: GPL-2.0-or-later */
/* qemu-shim: QOM-lite types and objects, properties, visitors, qdev, sysbus, irqs, errors, log. */
#include "qemu-shim-hw.h"

/* ---------------------------------------------------------------- errors, log */
Error *error_fatal, *error_abort;
int qemu_loglevel;

static void shim_vlog(const char *prefix, const char *fmt, va_list ap)
{
    fputs(prefix, stderr);
    vfprintf(stderr, fmt, ap);
}

void error_setg_impl(Error **errp, const char *fmt, ...)
{
    va_list ap;
    char *msg;
    va_start(ap, fmt);
    msg = g_strdup_vprintf(fmt, ap);
    va_end(ap);
    if (!errp || errp == &error_fatal || errp == &error_abort) {
        fprintf(stderr, "fatal: %s\n", msg);
        exit(1);
    }
    if (!*errp) {
        *errp = g_new0(Error, 1);
        (*errp)->msg = msg;
    } else {
        g_free(msg);
    }
}

void error_propagate(Error **dst, Error *src)
{
    if (!src) return;
    if (dst == &error_fatal || dst == &error_abort) { fprintf(stderr, "fatal: %s\n", src->msg); exit(1); }
    if (dst && !*dst) *dst = src; else error_free(src);
}
void error_free(Error *e) { if (e) { g_free(e->msg); g_free(e); } }
void error_report_err(Error *e) { if (e) { fprintf(stderr, "%s\n", e->msg); error_free(e); } }
const char *error_get_pretty(const Error *e) { return e->msg; }
void error_report(const char *fmt, ...) { va_list ap; va_start(ap, fmt); shim_vlog("", fmt, ap); va_end(ap); fputc('\n', stderr); }
void warn_report(const char *fmt, ...) { va_list ap; va_start(ap, fmt); shim_vlog("warning: ", fmt, ap); va_end(ap); fputc('\n', stderr); }
void info_report(const char *fmt, ...) { va_list ap; va_start(ap, fmt); shim_vlog("", fmt, ap); va_end(ap); fputc('\n', stderr); }
void qemu_log(const char *fmt, ...) { va_list ap; va_start(ap, fmt); shim_vlog("", fmt, ap); va_end(ap); }

/* ---------------------------------------------------------------- module init */
static void (*module_fns[256])(void);
static int n_module_fns;
static bool modules_done;

void shim_register_module_init(void (*fn)(void))
{
    if (n_module_fns < 256) module_fns[n_module_fns++] = fn;
}

static void modules_init(void)
{
    if (modules_done) return;
    modules_done = true;
    for (int i = 0; i < n_module_fns; i++) module_fns[i]();
}

/* ---------------------------------------------------------------- types */
typedef struct TypeImpl {
    TypeInfo info;
    struct TypeImpl *parent;
    ObjectClass *klass;
    size_t class_size, instance_size;
    const Property *props;
    int n_props;
    struct TypeImpl *next;
} TypeImpl;

static TypeImpl *types;

static TypeImpl *type_find(const char *name)
{
    modules_init();
    for (TypeImpl *t = types; t; t = t->next)
        if (!strcmp(t->info.name, name)) return t;
    return NULL;
}

Type type_register_static(const TypeInfo *info)
{
    TypeImpl *t = g_new0(TypeImpl, 1);
    t->info = *info;
    t->next = types;
    types = t;
    return t;
}

void type_register_static_array(const TypeInfo *infos, int nr)
{
    for (int i = 0; i < nr; i++) type_register_static(&infos[i]);
}

/* base types the shim provides itself */
static void device_class_base_init(ObjectClass *oc, const void *data) { (void)oc; (void)data; }
static const TypeInfo base_types[] = {
    { .name = TYPE_OBJECT, .instance_size = sizeof(Object), .class_size = sizeof(ObjectClass) },
    { .name = TYPE_DEVICE, .parent = TYPE_OBJECT, .instance_size = sizeof(DeviceState), .class_size = sizeof(DeviceClass),
      .class_init = device_class_base_init },
    { .name = TYPE_SYS_BUS_DEVICE, .parent = TYPE_DEVICE, .instance_size = sizeof(SysBusDevice), .class_size = sizeof(SysBusDeviceClass) },
    { .name = TYPE_BUS, .parent = TYPE_OBJECT, .instance_size = sizeof(BusState) },
    { .name = TYPE_I2C_BUS, .parent = TYPE_BUS, .instance_size = sizeof(I2CBus) },
    { .name = TYPE_SD_BUS, .parent = TYPE_BUS, .instance_size = sizeof(SDBus) },
    { .name = TYPE_CHARDEV, .parent = TYPE_OBJECT, .instance_size = sizeof(Chardev), .class_size = sizeof(ChardevClass) },
    { .name = "machine", .parent = TYPE_OBJECT, .instance_size = sizeof(MachineState) },
    { .name = "irq", .parent = TYPE_OBJECT, .instance_size = sizeof(IRQState) },
    { .name = "memory-region", .parent = TYPE_OBJECT, .instance_size = sizeof(MemoryRegion) },
};
static void base_types_register(void) { type_register_static_array(base_types, ARRAY_SIZE(base_types)); }
type_init(base_types_register)

static ObjectClass *type_class(TypeImpl *t)
{
    if (t->klass) return t->klass;
    if (t->info.parent && !t->parent) {
        t->parent = type_find(t->info.parent);
        if (!t->parent) { fprintf(stderr, "shim: unknown parent type %s of %s\n", t->info.parent, t->info.name); exit(1); }
    }
    ObjectClass *pc = t->parent ? type_class(t->parent) : NULL;
    t->class_size = t->info.class_size ? t->info.class_size : (t->parent ? t->parent->class_size : sizeof(ObjectClass));
    t->instance_size = t->info.instance_size ? t->info.instance_size : (t->parent ? t->parent->instance_size : sizeof(Object));
    /* generous: classes of the shim's base types are small, allocate the largest we know of */
    size_t cs = MAX(t->class_size, sizeof(ChardevClass));
    cs = MAX(cs, sizeof(I2CSlaveClass));
    cs = MAX(cs, sizeof(MachineClass));
    t->klass = g_malloc0(cs + 256);
    if (pc) memcpy(t->klass, pc, t->parent->class_size);
    t->klass->type = t;
    t->klass->props = NULL;
    for (TypeImpl *a = t->parent; a; a = a->parent)
        if (a->info.class_base_init) a->info.class_base_init(t->klass, t->info.class_data);
    if (t->info.class_init) t->info.class_init(t->klass, t->info.class_data);
    return t->klass;
}

ObjectClass *object_class_by_name(const char *typename)
{
    TypeImpl *t = type_find(typename);
    return t ? type_class(t) : NULL;
}

static void set_prop_defaults(Object *obj, TypeImpl *t)
{
    if (t->parent) set_prop_defaults(obj, t->parent);
    for (int i = 0; i < t->n_props; i++) {
        const Property *p = &t->props[i];
        void *f = (char *)obj + p->offset;
        switch (p->kind) {
        case PROP_U8: *(uint8_t *)f = p->defval; break;
        case PROP_U16: *(uint16_t *)f = p->defval; break;
        case PROP_U32: *(uint32_t *)f = p->defval; break;
        case PROP_U64: *(uint64_t *)f = p->defval; break;
        case PROP_I32: *(int32_t *)f = (int32_t)p->defval; break;
        case PROP_I64: *(int64_t *)f = (int64_t)p->defval; break;
        case PROP_BOOL: *(bool *)f = p->defval != 0; break;
        default: break;
        }
    }
}

static void run_instance_init(Object *obj, TypeImpl *t)
{
    if (t->parent) run_instance_init(obj, t->parent);
    if (t->info.instance_init) t->info.instance_init(obj);
}

Object *object_new(const char *typename)
{
    TypeImpl *t = type_find(typename);
    Object *obj;
    if (!t) { fprintf(stderr, "shim: unknown type %s\n", typename); exit(1); }
    type_class(t);
    obj = g_malloc0(MAX(t->instance_size, sizeof(SysBusDevice)) + 64);
    obj->klass = t->klass;
    set_prop_defaults(obj, t);
    run_instance_init(obj, t);
    for (TypeImpl *a = t; a; a = a->parent)
        if (a->info.instance_post_init) a->info.instance_post_init(obj);
    return obj;
}

ObjectClass *object_get_class(Object *obj) { return obj->klass; }
const char *object_get_typename(Object *obj) { return ((TypeImpl *)obj->klass->type)->info.name; }
const char *object_class_get_name(ObjectClass *k) { return ((TypeImpl *)k->type)->info.name; }
bool object_dynamic_cast_ok(Object *obj, const char *typename)
{
    if (!obj) return false;
    for (TypeImpl *t = obj->klass->type; t; t = t->parent)
        if (!strcmp(t->info.name, typename)) return true;
    return false;
}
void object_unref(void *obj) { (void)obj; }
void object_ref(void *obj) { (void)obj; }

static Object root_obj;
static Object *root(void) { return &root_obj; }

void object_property_add_child(Object *obj, const char *name, Object *child)
{
    child->parent = obj ? obj : root();
    child->name = g_strdup(name);
    child->sibling = child->parent->children;
    child->parent->children = child;
}

Object *object_resolve_path_component(Object *parent, const char *part)
{
    for (Object *c = parent->children; c; c = c->sibling)
        if (!strcmp(c->name, part)) return c;
    return NULL;
}

/* paths: "/machine/gpio" style, absolute from the root */
Object *object_resolve_path(const char *path, bool *ambiguous)
{
    Object *o = root();
    char **parts = g_strsplit(path, "/", -1);
    if (ambiguous) *ambiguous = false;
    for (int i = 0; parts[i] && o; i++) {
        if (!parts[i][0]) continue;
        o = object_resolve_path_component(o, parts[i]);
    }
    g_strfreev(parts);
    return o;
}

/* ---------------------------------------------------------------- properties */
static ObjectProperty *prop_new(ObjectProperty **list, const char *name, const char *type)
{
    ObjectProperty *p = g_new0(ObjectProperty, 1);
    p->name = g_strdup(name);
    p->type = g_strdup(type);
    p->next = *list;
    *list = p;
    return p;
}

ObjectProperty *object_property_add(Object *obj, const char *name, const char *type,
                                    ObjectPropertyAccessor *get, ObjectPropertyAccessor *set,
                                    ObjectPropertyRelease *release, void *opaque)
{
    ObjectProperty *p = prop_new(&obj->props, name, type);
    (void)release;
    p->get = get; p->set = set; p->opaque = opaque;
    return p;
}

ObjectProperty *object_class_property_add(ObjectClass *k, const char *name, const char *type,
                                          ObjectPropertyAccessor *get, ObjectPropertyAccessor *set,
                                          ObjectPropertyRelease *release, void *opaque)
{
    ObjectProperty *p = prop_new(&k->props, name, type);
    (void)release;
    p->get = get; p->set = set; p->opaque = opaque;
    return p;
}

ObjectProperty *object_class_property_add_str(ObjectClass *k, const char *name, ObjStrGet get, ObjStrSet set)
{
    ObjectProperty *p = prop_new(&k->props, name, "string");
    p->sget = get; p->sset = set;
    return p;
}

ObjectProperty *object_property_add_str(Object *obj, const char *name, ObjStrGet get, ObjStrSet set)
{
    ObjectProperty *p = prop_new(&obj->props, name, "string");
    p->sget = get; p->sset = set;
    return p;
}

static ObjectProperty *prop_find(Object *obj, const char *name)
{
    for (ObjectProperty *p = obj->props; p; p = p->next)
        if (!strcmp(p->name, name)) return p;
    for (TypeImpl *t = obj->klass->type; t; t = t->parent)
        if (t->klass)
            for (ObjectProperty *p = t->klass->props; p; p = p->next)
                if (!strcmp(p->name, name)) return p;
    return NULL;
}

static const Property *qprop_find(Object *obj, const char *name)
{
    for (TypeImpl *t = obj->klass->type; t; t = t->parent)
        for (int i = 0; i < t->n_props; i++)
            if (!strcmp(t->props[i].name, name)) return &t->props[i];
    return NULL;
}

static bool qprop_set_text(Object *obj, const Property *p, const char *v, Error **errp)
{
    void *f = (char *)obj + p->offset;
    char *end;
    uint64_t u = strtoull(v, &end, 0);
    switch (p->kind) {
    case PROP_U8: *(uint8_t *)f = u; break;
    case PROP_U16: *(uint16_t *)f = u; break;
    case PROP_U32: *(uint32_t *)f = u; break;
    case PROP_U64: *(uint64_t *)f = u; break;
    case PROP_I32: *(int32_t *)f = strtol(v, NULL, 0); break;
    case PROP_I64: *(int64_t *)f = strtoll(v, NULL, 0); break;
    case PROP_BOOL: *(bool *)f = !strcmp(v, "on") || !strcmp(v, "true") || !strcmp(v, "1") || !strcmp(v, "yes"); break;
    case PROP_STR: g_free(*(char **)f); *(char **)f = g_strdup(v); break;
    default: error_setg(errp, "property %s cannot be set from text", p->name); return false;
    }
    return true;
}

bool object_property_set_str(Object *obj, const char *name, const char *value, Error **errp)
{
    ObjectProperty *p = prop_find(obj, name);
    if (p) {
        if (p->sset) { p->sset(obj, value, errp); return !errp || !*errp; }
        if (p->set) {
            Visitor v = { .input = true, .in = value };
            p->set(obj, &v, name, p->opaque, errp);
            return !errp || !*errp;
        }
        error_setg(errp, "property %s is read-only", name);
        return false;
    }
    const Property *q = qprop_find(obj, name);
    if (q) return qprop_set_text(obj, q, value, errp);
    error_setg(errp, "no property %s", name);
    return false;
}

char *object_property_get_str(Object *obj, const char *name, Error **errp)
{
    ObjectProperty *p = prop_find(obj, name);
    if (p && p->sget) return p->sget(obj, errp);
    if (p && p->get) {
        Visitor v = { .input = false };
        p->get(obj, &v, name, p->opaque, errp);
        return g_strdup(v.out);
    }
    const Property *q = qprop_find(obj, name);
    if (q) {
        void *f = (char *)obj + q->offset;
        switch (q->kind) {
        case PROP_U8: return g_strdup_printf("%u", *(uint8_t *)f);
        case PROP_U16: return g_strdup_printf("%u", *(uint16_t *)f);
        case PROP_U32: return g_strdup_printf("%u", *(uint32_t *)f);
        case PROP_U64: return g_strdup_printf("%" PRIu64, *(uint64_t *)f);
        case PROP_I32: return g_strdup_printf("%d", *(int32_t *)f);
        case PROP_I64: return g_strdup_printf("%" PRId64, *(int64_t *)f);
        case PROP_BOOL: return g_strdup(*(bool *)f ? "on" : "off");
        case PROP_STR: return g_strdup(*(char **)f ? *(char **)f : "");
        default: break;
        }
    }
    error_setg(errp, "no property %s", name);
    return NULL;
}

bool object_property_set_int(Object *obj, const char *name, int64_t value, Error **errp)
{
    char b[32];
    snprintf(b, sizeof(b), "%" PRId64, value);
    return object_property_set_str(obj, name, b, errp);
}
bool object_property_set_bool(Object *obj, const char *name, bool value, Error **errp)
{
    return object_property_set_str(obj, name, value ? "on" : "off", errp);
}
bool object_property_set_link(Object *obj, const char *name, Object *value, Error **errp)
{
    const Property *q = qprop_find(obj, name);
    if (!q) { error_setg(errp, "no link %s", name); return false; }
    *(Object **)((char *)obj + q->offset) = value;
    return true;
}

bool shim_qom_set(const char *path, const char *prop, const char *value, char **err)
{
    Object *o = object_resolve_path(path, NULL);
    Error *e = NULL;
    if (!o) { if (err) *err = g_strdup_printf("no object %s", path); return false; }
    if (!object_property_set_str(o, prop, value, &e)) {
        if (err) *err = g_strdup(e ? e->msg : "failed");
        error_free(e);
        return false;
    }
    return true;
}

char *shim_qom_get(const char *path, const char *prop)
{
    Object *o = object_resolve_path(path, NULL);
    Error *e = NULL;
    char *r = o ? object_property_get_str(o, prop, &e) : NULL;
    error_free(e);
    return r;
}

/* ---------------------------------------------------------------- visitors */
#define VISIT_U(T, fmt) \
    if (v->input) { char *end; uint64_t x = strtoull(v->in, &end, 0); \
        if (end == v->in) { error_setg(errp, "%s: not a number", name); return false; } *obj = (T)x; return true; } \
    snprintf(v->out, sizeof(v->out), fmt, *obj); return true;
bool visit_type_uint8(Visitor *v, const char *name, uint8_t *obj, Error **errp) { VISIT_U(uint8_t, "%u") }
bool visit_type_uint16(Visitor *v, const char *name, uint16_t *obj, Error **errp) { VISIT_U(uint16_t, "%u") }
bool visit_type_uint32(Visitor *v, const char *name, uint32_t *obj, Error **errp) { VISIT_U(uint32_t, "%u") }
bool visit_type_uint64(Visitor *v, const char *name, uint64_t *obj, Error **errp) { VISIT_U(uint64_t, "%" PRIu64) }
#define VISIT_S(T, fmt) \
    if (v->input) { char *end; int64_t x = strtoll(v->in, &end, 0); \
        if (end == v->in) { error_setg(errp, "%s: not a number", name); return false; } *obj = (T)x; return true; } \
    snprintf(v->out, sizeof(v->out), fmt, *obj); return true;
bool visit_type_int32(Visitor *v, const char *name, int32_t *obj, Error **errp) { VISIT_S(int32_t, "%d") }
bool visit_type_int64(Visitor *v, const char *name, int64_t *obj, Error **errp) { VISIT_S(int64_t, "%" PRId64) }
bool visit_type_int(Visitor *v, const char *name, int64_t *obj, Error **errp) { VISIT_S(int64_t, "%" PRId64) }
bool visit_type_bool(Visitor *v, const char *name, bool *obj, Error **errp)
{
    (void)name; (void)errp;
    if (v->input) { *obj = !strcmp(v->in, "on") || !strcmp(v->in, "true") || !strcmp(v->in, "1"); return true; }
    snprintf(v->out, sizeof(v->out), "%s", *obj ? "true" : "false");
    return true;
}
bool visit_type_str(Visitor *v, const char *name, char **obj, Error **errp)
{
    (void)name; (void)errp;
    if (v->input) { *obj = g_strdup(v->in); return true; }
    snprintf(v->out, sizeof(v->out), "%s", *obj ? *obj : "");
    return true;
}

/* ---------------------------------------------------------------- irq */
qemu_irq qemu_allocate_irq(qemu_irq_handler handler, void *opaque, int n)
{
    IRQState *s = g_new0(IRQState, 1);
    s->handler = handler; s->opaque = opaque; s->n = n;
    return s;
}

qemu_irq *qemu_allocate_irqs(qemu_irq_handler handler, void *opaque, int n)
{
    qemu_irq *v = g_new0(qemu_irq, n);
    for (int i = 0; i < n; i++) v[i] = qemu_allocate_irq(handler, opaque, i);
    return v;
}

/* ---------------------------------------------------------------- qdev */
void device_class_set_legacy_reset(DeviceClass *dc, DeviceReset r) { dc->legacy_reset = r; }
void device_class_set_props_n(DeviceClass *dc, const Property *props, size_t n)
{
    TypeImpl *t = dc->parent_class.type;
    dc->props = props;
    dc->n_props = n;
    t->props = props;
    t->n_props = n;
}
void device_class_set_parent_realize(DeviceClass *dc, DeviceRealize r, DeviceRealize *parent)
{
    *parent = dc->realize;
    dc->realize = r;
}

/* -global TYPE.PROP=VALUE: applied to every new device of TYPE (or a subtype), as QEMU does */
typedef struct Global { char *type, *prop, *value; struct Global *next; } Global;
static Global *globals;
bool shim_global_set(const char *spec)
{
    const char *dot = strchr(spec, '.'), *eq = dot ? strchr(dot, '=') : NULL;
    Global *g;
    if (!dot || !eq) return false;
    g = g_new0(Global, 1);
    g->type = g_strndup(spec, dot - spec);
    g->prop = g_strndup(dot + 1, eq - dot - 1);
    g->value = g_strdup(eq + 1);
    g->next = globals;
    globals = g;
    return true;
}

static DeviceState **all_devices;
static int n_devices, cap_devices;

DeviceState *qdev_new(const char *name)
{
    DeviceState *d = (DeviceState *)object_new(name);
    for (Global *g = globals; g; g = g->next) {
        if (object_dynamic_cast_ok(OBJECT(d), g->type)) {
            Error *e = NULL;
            if (!object_property_set_str(OBJECT(d), g->prop, g->value, &e)) {
                warn_report("-global %s.%s: %s", g->type, g->prop, e ? e->msg : "failed");
                error_free(e);
            }
        }
    }
    if (n_devices == cap_devices) {
        cap_devices = cap_devices ? cap_devices * 2 : 64;
        all_devices = g_renew(DeviceState *, all_devices, cap_devices);
    }
    all_devices[n_devices++] = d;
    return d;
}

bool qdev_realize(DeviceState *dev, BusState *bus, Error **errp)
{
    DeviceClass *dc = DEVICE_GET_CLASS(dev);
    Error *e = NULL;
    dev->parent_bus = bus;
    if (bus && object_dynamic_cast_ok(OBJECT(bus), TYPE_SD_BUS))
        SD_BUS(bus)->card = (SDState *)dev;
    if (dc->realize) dc->realize(dev, &e);
    if (e) { error_propagate(errp, e); return false; }
    dev->realized = true;          /* reset comes with the machine's first system reset */
    return true;
}
bool qdev_realize_and_unref(DeviceState *dev, BusState *bus, Error **errp) { return qdev_realize(dev, bus, errp); }

void device_cold_reset(DeviceState *dev)
{
    DeviceClass *dc = DEVICE_GET_CLASS(dev);
    if (dc->legacy_reset) dc->legacy_reset(dev);
}

void shim_devices_reset(void)
{
    for (int i = 0; i < n_devices; i++)
        if (all_devices[i]->realized) device_cold_reset(all_devices[i]);
}

static NamedGPIO *gpio_list(DeviceState *dev, const char *name)
{
    for (NamedGPIO *g = dev->gpios; g; g = g->next)
        if ((!g->name && !name) || (g->name && name && !strcmp(g->name, name))) return g;
    NamedGPIO *g = g_new0(NamedGPIO, 1);
    g->name = name ? g_strdup(name) : NULL;
    g->next = dev->gpios;
    dev->gpios = g;
    return g;
}

void qdev_init_gpio_in_named(DeviceState *dev, qemu_irq_handler handler, const char *name, int n)
{
    NamedGPIO *g = gpio_list(dev, name);
    g->in = g_renew(qemu_irq, g->in, g->n_in + n);
    for (int i = 0; i < n; i++) g->in[g->n_in + i] = qemu_allocate_irq(handler, dev, g->n_in + i);
    g->n_in += n;
}
void qdev_init_gpio_in(DeviceState *dev, qemu_irq_handler handler, int n) { qdev_init_gpio_in_named(dev, handler, NULL, n); }

void qdev_init_gpio_out_named(DeviceState *dev, qemu_irq *pins, const char *name, int n)
{
    NamedGPIO *g = gpio_list(dev, name);
    g->out = g_renew(qemu_irq *, g->out, g->n_out + n);
    for (int i = 0; i < n; i++) g->out[g->n_out + i] = &pins[i];
    g->n_out += n;
}
void qdev_init_gpio_out(DeviceState *dev, qemu_irq *pins, int n) { qdev_init_gpio_out_named(dev, pins, NULL, n); }

qemu_irq qdev_get_gpio_in_named(DeviceState *dev, const char *name, int n)
{
    NamedGPIO *g = gpio_list(dev, name);
    if (n >= g->n_in) { fprintf(stderr, "shim: gpio in %s[%d] of %s missing\n", name ? name : "", n, object_get_typename(OBJECT(dev))); exit(1); }
    return g->in[n];
}
qemu_irq qdev_get_gpio_in(DeviceState *dev, int n) { return qdev_get_gpio_in_named(dev, NULL, n); }

void qdev_connect_gpio_out_named(DeviceState *dev, const char *name, int n, qemu_irq pin)
{
    NamedGPIO *g = gpio_list(dev, name);
    if (n >= g->n_out) { fprintf(stderr, "shim: gpio out %s[%d] of %s missing\n", name ? name : "", n, object_get_typename(OBJECT(dev))); exit(1); }
    *g->out[n] = pin;
}
void qdev_connect_gpio_out(DeviceState *dev, int n, qemu_irq pin) { qdev_connect_gpio_out_named(dev, NULL, n, pin); }

static void qprop_set_raw(DeviceState *dev, const char *name, PropKind want, const void *val)
{
    const Property *p = qprop_find(OBJECT(dev), name);
    void *f;
    if (!p) { fprintf(stderr, "shim: %s has no property %s\n", object_get_typename(OBJECT(dev)), name); exit(1); }
    f = (char *)dev + p->offset;
    (void)want;
    switch (p->kind) {
    case PROP_U8: *(uint8_t *)f = *(const uint64_t *)val; break;
    case PROP_U16: *(uint16_t *)f = *(const uint64_t *)val; break;
    case PROP_U32: *(uint32_t *)f = *(const uint64_t *)val; break;
    case PROP_U64: *(uint64_t *)f = *(const uint64_t *)val; break;
    case PROP_I32: *(int32_t *)f = *(const int64_t *)val; break;
    case PROP_I64: *(int64_t *)f = *(const int64_t *)val; break;
    case PROP_BOOL: *(bool *)f = *(const uint64_t *)val != 0; break;
    case PROP_STR: g_free(*(char **)f); *(char **)f = g_strdup(*(const char *const *)val); break;
    case PROP_DRIVE: case PROP_LINK: *(void **)f = *(void *const *)val; break;
    case PROP_CHR: {
        CharBackend *be = f;
        Chardev *chr = *(Chardev *const *)val;
        be->chr = chr;
        if (chr) chr->be = be;
        break;
    }
    }
}
void qdev_prop_set_uint8(DeviceState *d, const char *n, uint8_t v) { uint64_t x = v; qprop_set_raw(d, n, PROP_U8, &x); }
void qdev_prop_set_uint16(DeviceState *d, const char *n, uint16_t v) { uint64_t x = v; qprop_set_raw(d, n, PROP_U16, &x); }
void qdev_prop_set_uint32(DeviceState *d, const char *n, uint32_t v) { uint64_t x = v; qprop_set_raw(d, n, PROP_U32, &x); }
void qdev_prop_set_uint64(DeviceState *d, const char *n, uint64_t v) { qprop_set_raw(d, n, PROP_U64, &v); }
void qdev_prop_set_int32(DeviceState *d, const char *n, int32_t v) { int64_t x = v; qprop_set_raw(d, n, PROP_I32, &x); }
void qdev_prop_set_bit(DeviceState *d, const char *n, bool v) { uint64_t x = v; qprop_set_raw(d, n, PROP_BOOL, &x); }
void qdev_prop_set_string(DeviceState *d, const char *n, const char *v) { qprop_set_raw(d, n, PROP_STR, &v); }
void qdev_prop_set_chr(DeviceState *d, const char *n, Chardev *v) { qprop_set_raw(d, n, PROP_CHR, &v); }
bool qdev_prop_set_drive_err(DeviceState *d, const char *n, BlockBackend *v, Error **errp) { (void)errp; qprop_set_raw(d, n, PROP_DRIVE, &v); return true; }

/* buses */
void qbus_init(void *bus, size_t size, const char *typename, DeviceState *parent, const char *name)
{
    BusState *b = bus;
    memset(b, 0, size);
    b->obj.klass = object_class_by_name(typename);
    b->parent = parent;
    b->name = g_strdup(name);
    if (parent) { b->next = parent->child_buses; parent->child_buses = b; }
}
BusState *qbus_new(const char *typename, DeviceState *parent, const char *name)
{
    TypeImpl *t = type_find(typename);
    size_t sz = t && t->info.instance_size ? t->info.instance_size : sizeof(BusState);
    BusState *b = g_malloc0(MAX(sz, sizeof(I2CBus)));
    qbus_init(b, MAX(sz, sizeof(I2CBus)), typename, parent, name);
    return b;
}
BusState *qdev_get_child_bus(DeviceState *dev, const char *name)
{
    for (BusState *b = dev->child_buses; b; b = b->next)
        if (!strcmp(b->name, name)) return b;
    return NULL;
}

/* ---------------------------------------------------------------- sysbus */
void sysbus_init_mmio(SysBusDevice *dev, MemoryRegion *memory) { dev->mmio[dev->num_mmio++].memory = memory; }
void sysbus_init_irq(SysBusDevice *dev, qemu_irq *p) { dev->irqp[dev->num_irq++] = p; }
void sysbus_connect_irq(SysBusDevice *dev, int n, qemu_irq irq)
{
    if (n < dev->num_irq) *dev->irqp[n] = irq;
}
void sysbus_mmio_map_overlap(SysBusDevice *dev, int n, hwaddr addr, int priority)
{
    dev->mmio[n].addr = addr;
    memory_region_add_subregion_overlap(get_system_memory(), addr, dev->mmio[n].memory, priority);
}
void sysbus_mmio_map(SysBusDevice *dev, int n, hwaddr addr) { sysbus_mmio_map_overlap(dev, n, addr, 0); }
MemoryRegion *sysbus_mmio_get_region(SysBusDevice *dev, int n) { return dev->mmio[n].memory; }
bool sysbus_realize(SysBusDevice *dev, Error **errp) { return qdev_realize(DEVICE(dev), NULL, errp); }
bool sysbus_realize_and_unref(SysBusDevice *dev, Error **errp) { return qdev_realize(DEVICE(dev), NULL, errp); }
DeviceState *sysbus_create_varargs(const char *name, hwaddr addr, ...)
{
    DeviceState *dev = qdev_new(name);
    va_list ap;
    qemu_irq irq;
    int n = 0;
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    if (addr != (hwaddr)-1) sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, addr);
    va_start(ap, addr);
    while ((irq = va_arg(ap, qemu_irq)) != NULL) sysbus_connect_irq(SYS_BUS_DEVICE(dev), n++, irq);
    va_end(ap);
    return dev;
}

/* unimplemented devices: read 0, writes ignored, logged with LOG_UNIMP */
typedef struct { char *name; } Unimp;
static uint64_t unimp_read(void *o, hwaddr a, unsigned s)
{
    qemu_log_mask(LOG_UNIMP, "%s: unimplemented read of %u bytes at 0x%" PRIx64 "\n", ((Unimp *)o)->name, s, a);
    return 0;
}
static void unimp_write(void *o, hwaddr a, uint64_t v, unsigned s)
{
    qemu_log_mask(LOG_UNIMP, "%s: unimplemented write of %u bytes at 0x%" PRIx64 " = 0x%" PRIx64 "\n", ((Unimp *)o)->name, s, a, v);
}
static const MemoryRegionOps unimp_ops = { .read = unimp_read, .write = unimp_write, .valid = { 1, 8 } };
void create_unimplemented_device(const char *name, hwaddr base, hwaddr size)
{
    Unimp *u = g_new0(Unimp, 1);
    MemoryRegion *mr = g_new0(MemoryRegion, 1);
    u->name = g_strdup(name);
    memory_region_init_io(mr, NULL, &unimp_ops, u, name, size);
    memory_region_add_subregion_overlap(get_system_memory(), base, mr, -1000);
}

/* object_property_add_uintNN_ptr: a property backed by a field of the device (QEMU's qom/object.c does the same) */
static void prop_get_u32(Object *obj, Visitor *v, const char *name, void *opaque, Error **errp) { uint32_t x = *(uint32_t *)opaque; visit_type_uint32(v, name, &x, errp); }
static void prop_set_u32(Object *obj, Visitor *v, const char *name, void *opaque, Error **errp) { uint32_t x; if (visit_type_uint32(v, name, &x, errp)) *(uint32_t *)opaque = x; }
static void prop_get_u64(Object *obj, Visitor *v, const char *name, void *opaque, Error **errp) { uint64_t x = *(uint64_t *)opaque; visit_type_uint64(v, name, &x, errp); }
static void prop_set_u64(Object *obj, Visitor *v, const char *name, void *opaque, Error **errp) { uint64_t x; if (visit_type_uint64(v, name, &x, errp)) *(uint64_t *)opaque = x; }

ObjectProperty *object_property_add_uint32_ptr(Object *obj, const char *name, uint32_t *v, ObjectPropertyFlags flags)
{
    return object_property_add(obj, name, "uint32", (flags & OBJ_PROP_FLAG_READ) ? prop_get_u32 : NULL,
                               (flags & OBJ_PROP_FLAG_WRITE) ? prop_set_u32 : NULL, NULL, v);
}

ObjectProperty *object_property_add_uint64_ptr(Object *obj, const char *name, uint64_t *v, ObjectPropertyFlags flags)
{
    return object_property_add(obj, name, "uint64", (flags & OBJ_PROP_FLAG_READ) ? prop_get_u64 : NULL,
                               (flags & OBJ_PROP_FLAG_WRITE) ? prop_set_u64 : NULL, NULL, v);
}

/* object_property_add_bool: getter/setter pair (QEMU qom/object.c API) */
typedef struct BoolProp { bool (*get)(Object *, Error **); void (*set)(Object *, bool, Error **); } BoolProp;
static void prop_get_bool(Object *obj, Visitor *v, const char *name, void *opaque, Error **errp)
{
    BoolProp *b = opaque;
    bool x = b->get(obj, errp);
    visit_type_bool(v, name, &x, errp);
}
static void prop_set_bool(Object *obj, Visitor *v, const char *name, void *opaque, Error **errp)
{
    BoolProp *b = opaque;
    bool x;
    if (visit_type_bool(v, name, &x, errp)) b->set(obj, x, errp);
}
ObjectProperty *object_property_add_bool(Object *obj, const char *name, bool (*get)(Object *, Error **),
                                         void (*set)(Object *, bool, Error **))
{
    BoolProp *b = g_new0(BoolProp, 1);
    b->get = get;
    b->set = set;
    return object_property_add(obj, name, "bool", get ? prop_get_bool : NULL, set ? prop_set_bool : NULL, NULL, b);
}

uint64_t object_property_get_uint(Object *obj, const char *name, Error **errp)
{
    char *t = object_property_get_str(obj, name, errp);
    uint64_t v = t ? strtoull(t, NULL, 0) : 0;
    g_free(t);
    return v;
}

bool object_property_set_uint(Object *obj, const char *name, uint64_t value, Error **errp)
{
    char b[32];
    snprintf(b, sizeof(b), "%" PRIu64, value);
    return object_property_set_str(obj, name, b, errp);
}
