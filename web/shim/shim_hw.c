/* SPDX-License-Identifier: GPL-2.0-or-later */
/* qemu-shim: virtual clock and timers, threads, chardev, block, I2C, console, input, loader,
 * CPU glue to web/core, machines, reset, time of day, sockets. Own code. */
#include "qemu-shim-hw.h"
#include "../core/armv7.h"

/* ---------------------------------------------------------------- clocks and timers */
int64_t shim_virtual_ns;
uint64_t shim_insn_base;
int64_t shim_ns_per_insn = 4;
time_t shim_rtc_base;
CPUState *shim_cpu;
int64_t shim_virtual_now(void)
{
    if (!shim_cpu) return shim_virtual_ns;
    return shim_virtual_ns + (int64_t)(shim_cpu->core->insns - shim_insn_base) * shim_ns_per_insn;
}
static int64_t host_ns_default(void)
{
#ifdef SHIM_NO_FILES
    return shim_virtual_ns;
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000000000LL + ts.tv_nsec;
#endif
}
int64_t (*shim_host_ns)(void) = host_ns_default;
static QEMUTimer *timers;      /* pending timers, sorted by expire_time per clock */

int64_t qemu_clock_get_ns(QEMUClockType type)
{
    if (type == QEMU_CLOCK_VIRTUAL || type == QEMU_CLOCK_VIRTUAL_RT) return shim_virtual_now();
    return shim_host_ns();
}

void timer_init_full(QEMUTimer *ts, QEMUClockType type, int scale, QEMUTimerCB *cb, void *opaque)
{
    memset(ts, 0, sizeof(*ts));
    ts->type = type;
    ts->scale = scale;
    ts->cb = cb;
    ts->opaque = opaque;
    ts->expire_time = -1;
}
QEMUTimer *timer_new(QEMUClockType type, int scale, QEMUTimerCB *cb, void *opaque)
{
    QEMUTimer *t = g_new0(QEMUTimer, 1);
    timer_init_full(t, type, scale, cb, opaque);
    return t;
}
static void timer_unlink(QEMUTimer *ts)
{
    for (QEMUTimer **pp = &timers; *pp; pp = &(*pp)->next)
        if (*pp == ts) { *pp = ts->next; break; }
    ts->expire_time = -1;
}
void timer_mod_ns(QEMUTimer *ts, int64_t t)
{
    QEMUTimer **pp;
    timer_unlink(ts);
    if (t < 0) t = 0;
    ts->expire_time = t;
    for (pp = &timers; *pp && (*pp)->expire_time <= t; pp = &(*pp)->next) { }
    ts->next = *pp;
    *pp = ts;
    if (shim_cpu) shim_cpu->core->stop_req = 1;     /* the run loop recomputes its budget */
}
void timer_mod(QEMUTimer *ts, int64_t t) { timer_mod_ns(ts, t * ts->scale); }
void timer_mod_anticipate(QEMUTimer *ts, int64_t t)
{
    if (ts->expire_time < 0 || t * ts->scale < ts->expire_time) timer_mod(ts, t);
}
void timer_del(QEMUTimer *ts) { if (ts->expire_time >= 0) timer_unlink(ts); }
void timer_free(QEMUTimer *ts) { timer_del(ts); g_free(ts); }
bool timer_pending(QEMUTimer *ts) { return ts->expire_time >= 0; }
int64_t timer_expire_time_ns(QEMUTimer *ts) { return ts->expire_time; }

struct QEMUBH { QEMUTimer t; QEMUBHFunc *cb; void *opaque; };
static void bh_fire(void *opaque) { QEMUBH *bh = opaque; bh->cb(bh->opaque); }
QEMUBH *qemu_bh_new(QEMUBHFunc *cb, void *opaque)
{
    QEMUBH *bh = g_new0(QEMUBH, 1);
    timer_init_full(&bh->t, QEMU_CLOCK_VIRTUAL, SCALE_NS, bh_fire, bh);
    bh->cb = cb;
    bh->opaque = opaque;
    return bh;
}
void qemu_bh_schedule(QEMUBH *bh) { if (!timer_pending(&bh->t)) timer_mod_ns(&bh->t, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL)); }
void qemu_bh_cancel(QEMUBH *bh) { timer_del(&bh->t); }
void qemu_bh_delete(QEMUBH *bh) { timer_del(&bh->t); g_free(bh); }

int64_t shim_next_deadline(void)
{
    int64_t best = INT64_MAX;
    for (QEMUTimer *t = timers; t; t = t->next)
        if (t->type == QEMU_CLOCK_VIRTUAL || t->type == QEMU_CLOCK_VIRTUAL_RT) { best = t->expire_time; break; }
    return best;
}

void shim_run_timers(void)
{
    for (int guard = 0; guard < 10000; guard++) {
        QEMUTimer *t, *due = NULL;
        int64_t host = -1;
        for (t = timers; t; t = t->next) {
            int64_t now = (t->type == QEMU_CLOCK_VIRTUAL || t->type == QEMU_CLOCK_VIRTUAL_RT) ? shim_virtual_now()
                          : (host < 0 ? (host = shim_host_ns()) : host);
            if (t->expire_time <= now) { due = t; break; }
        }
        if (!due) return;
        timer_unlink(due);
        due->cb(due->opaque);
    }
}

/* time of day: the RTC follows the virtual clock from shim_rtc_base (set by the host) */
time_t mktimegm(struct tm *tm)
{
    static const int cum[12] = { 0, 31, 59, 90, 120, 151, 181, 212, 243, 273, 304, 334 };
    int64_t y = tm->tm_year + 1900, m = tm->tm_mon, days;
    y += m / 12; m %= 12; if (m < 0) { m += 12; y--; }
    days = (y - 1970) * 365 + (y - 1969) / 4 - (y - 1901) / 100 + (y - 1601) / 400 + cum[m] + tm->tm_mday - 1;
    if (m > 1 && ((y % 4 == 0 && y % 100 != 0) || y % 400 == 0)) days++;
    return (time_t)(days * 86400 + tm->tm_hour * 3600 + tm->tm_min * 60 + tm->tm_sec);
}
static time_t now_secs(void) { return shim_rtc_base + shim_virtual_now() / 1000000000LL; }
void qemu_get_timedate(struct tm *tm, time_t offset)
{
    time_t t = now_secs() + offset;
    gmtime_r(&t, tm);
}
time_t qemu_timedate_diff(struct tm *tm) { return mktimegm(tm) - now_secs(); }

/* ---------------------------------------------------------------- pollers (the lite build's "threads") */
static void (*pollers[8])(void);
static int n_pollers;
void shim_set_poll(void (*fn)(void)) { if (n_pollers < 8) pollers[n_pollers++] = fn; }
void shim_poll(void) { for (int i = 0; i < n_pollers; i++) pollers[i](); }

/* ---------------------------------------------------------------- threads */
void qemu_thread_create(QemuThread *t, const char *name, void *(*fn)(void *), void *arg, int mode)
{
    (void)mode;
    t->fn = fn;
    t->arg = arg;
    warn_report("lite build: thread %s is not started (single-threaded)", name);
}

/* ---------------------------------------------------------------- chardev */
Chardev *shim_serial[4];
Chardev *serial_hd(int i) { return i >= 0 && i < 4 ? shim_serial[i] : NULL; }

Chardev *qemu_chardev_new(const char *id, const char *typename, ChardevBackend *backend, GMainContext *ctx, Error **errp)
{
    Chardev *chr = (Chardev *)object_new(typename);
    ChardevClass *cc = CHARDEV_GET_CLASS(chr);
    (void)ctx;
    chr->label = g_strdup(id);
    if (cc->chr_open && !cc->chr_open(chr, backend, errp)) return NULL;
    return chr;
}

static int host_chr_write(Chardev *chr, const uint8_t *buf, int len)
{
    if (chr->host_write) chr->host_write(chr->host_opaque, buf, len);
    return len;
}
static void host_chr_class_init(ObjectClass *oc, const void *data)
{
    (void)data;
    CHARDEV_CLASS(oc)->chr_write = host_chr_write;
}
static const TypeInfo host_chr_type = { .name = "chardev-host", .parent = TYPE_CHARDEV, .instance_size = sizeof(Chardev),
                                        .class_init = host_chr_class_init };
static void host_chr_register(void) { type_register_static(&host_chr_type); }
type_init(host_chr_register)

Chardev *shim_chardev_host(const char *label, void (*write)(void *, const uint8_t *, int), void *opaque)
{
    Chardev *c = qemu_chardev_new(label, "chardev-host", NULL, NULL, &error_fatal);
    c->host_write = write;
    c->host_opaque = opaque;
    return c;
}

Chardev *qemu_chr_fe_get_driver(CharBackend *be) { return be->chr; }
bool qemu_chr_fe_backend_connected(CharBackend *be) { return be->chr != NULL; }
void qemu_chr_fe_set_handlers(CharBackend *b, IOCanReadHandler *can_read, IOReadHandler *read,
                              IOEventHandler *event, BackendChangeHandler *be_change, void *opaque,
                              GMainContext *context, bool set_open)
{
    (void)be_change; (void)context;
    b->chr_can_read = can_read;
    b->chr_read = read;
    b->chr_event = event;
    b->opaque = opaque;
    if (b->chr) b->chr->be = b;
    if (set_open && event && b->chr) event(opaque, CHR_EVENT_OPENED);
}
int qemu_chr_fe_write(CharBackend *be, const uint8_t *buf, int len)
{
    ChardevClass *cc;
    if (!be->chr) return len;
    cc = CHARDEV_GET_CLASS(be->chr);
    return cc->chr_write ? cc->chr_write(be->chr, buf, len) : len;
}
int qemu_chr_fe_write_all(CharBackend *be, const uint8_t *buf, int len) { return qemu_chr_fe_write(be, buf, len); }
void qemu_chr_fe_accept_input(CharBackend *be)
{
    ChardevClass *cc;
    if (!be->chr) return;
    cc = CHARDEV_GET_CLASS(be->chr);
    if (cc->chr_accept_input) cc->chr_accept_input(be->chr);
}
int qemu_chr_be_can_write(Chardev *s)
{
    CharBackend *be = s->be;
    if (!be || !be->chr_can_read) return 0;
    return be->chr_can_read(be->opaque);
}
void qemu_chr_be_write(Chardev *s, const uint8_t *buf, int len)
{
    CharBackend *be = s->be;
    if (be && be->chr_read && len > 0) be->chr_read(be->opaque, buf, len);
}
int shim_chr_input(Chardev *chr, const uint8_t *buf, int len)
{
    int n = MIN(qemu_chr_be_can_write(chr), len);
    if (n > 0) qemu_chr_be_write(chr, buf, n);
    return n > 0 ? n : 0;
}

/* ---------------------------------------------------------------- block */
static DriveInfo drives[IF_COUNT][4];
BlockBackend *shim_drive_attach(BlockInterfaceType type, int unit, uint8_t *data, uint64_t size, const char *name)
{
    BlockBackend *b = g_new0(BlockBackend, 1);
    b->data = data;
    b->size = size;
    b->name = g_strdup(name);
    drives[type][unit].blk = b;
    return b;
}
BlockBackend *shim_drive_attach_sparse(BlockInterfaceType type, int unit, uint64_t size, const char *name)
{
    BlockBackend *b = shim_drive_attach(type, unit, NULL, size, name);
    b->nchunk = (uint32_t)((size + SHIM_CHUNK - 1) >> SHIM_CHUNK_SHIFT);
    b->chunk = g_new0(uint8_t *, b->nchunk);
    b->chunk_dirty = g_new0(uint8_t, b->nchunk);
    return b;
}
/* chunk i of a sparse drive; NULL if it was never written and !create */
uint8_t *shim_blk_chunk(BlockBackend *blk, uint32_t i, bool create)
{
    if (!blk || !blk->chunk || i >= blk->nchunk) return NULL;
    if (!blk->chunk[i] && create) blk->chunk[i] = g_malloc0(SHIM_CHUNK);
    return blk->chunk[i];
}
DriveInfo *drive_get(BlockInterfaceType type, int bus, int unit)
{
    (void)bus;
    return drives[type][unit].blk ? &drives[type][unit] : NULL;
}
BlockBackend *blk_by_legacy_dinfo(DriveInfo *dinfo) { return dinfo ? dinfo->blk : NULL; }
int blk_pread(BlockBackend *blk, int64_t offset, int64_t bytes, void *buf, int flags)
{
    (void)flags;
    if (!blk || offset < 0 || (uint64_t)(offset + bytes) > blk->size) return -EIO;
    if (blk->data) {
        memcpy(buf, blk->data + offset, bytes);
        return 0;
    }
    for (uint8_t *d = buf; bytes > 0;) {                 /* sparse */
        uint32_t i = (uint32_t)(offset >> SHIM_CHUNK_SHIFT), o = (uint32_t)(offset & (SHIM_CHUNK - 1));
        uint32_t n = (uint32_t)MIN((int64_t)(SHIM_CHUNK - o), bytes);
        if (blk->chunk[i]) memcpy(d, blk->chunk[i] + o, n); else memset(d, 0, n);
        d += n; offset += n; bytes -= n;
    }
    return 0;
}
int blk_pwrite(BlockBackend *blk, int64_t offset, int64_t bytes, const void *buf, int flags)
{
    (void)flags;
    if (!blk || offset < 0 || (uint64_t)(offset + bytes) > blk->size) return -EIO;
    blk->dirty = true;
    if (blk->data) {
        memcpy(blk->data + offset, buf, bytes);
        return 0;
    }
    for (const uint8_t *d = buf; bytes > 0;) {           /* sparse */
        uint32_t i = (uint32_t)(offset >> SHIM_CHUNK_SHIFT), o = (uint32_t)(offset & (SHIM_CHUNK - 1));
        uint32_t n = (uint32_t)MIN((int64_t)(SHIM_CHUNK - o), bytes);
        memcpy(shim_blk_chunk(blk, i, true) + o, d, n);
        blk->chunk_dirty[i] = 1;
        d += n; offset += n; bytes -= n;
    }
    return 0;
}
int64_t blk_getlength(BlockBackend *blk) { return blk ? (int64_t)blk->size : -1; }
bool blk_is_read_only(BlockBackend *blk) { (void)blk; return false; }

/* ---------------------------------------------------------------- I2C */
I2CBus *i2c_init_bus(DeviceState *parent, const char *name) { return (I2CBus *)qbus_new(TYPE_I2C_BUS, parent, name); }

static int i2c_event_to(I2CSlave *s, enum i2c_event e)
{
    I2CSlaveClass *k = I2C_SLAVE_GET_CLASS(s);
    return k->event ? k->event(s, e) : 0;
}
int i2c_start_transfer(I2CBus *bus, uint8_t address, bool is_recv)
{
    I2CSlave *found = NULL;
    for (int i = 0; i < bus->n_slaves; i++)
        if (bus->slaves[i]->address == address) { found = bus->slaves[i]; break; }
    if (!found) { bus->current = NULL; return 1; }
    if (bus->current && bus->current != found) i2c_event_to(bus->current, I2C_FINISH);
    bus->current = found;
    bus->recv = is_recv;
    if (i2c_event_to(found, is_recv ? I2C_START_RECV : I2C_START_SEND)) { bus->current = NULL; return 1; }
    return 0;
}
int i2c_start_send(I2CBus *bus, uint8_t address) { return i2c_start_transfer(bus, address, false); }
int i2c_start_recv(I2CBus *bus, uint8_t address) { return i2c_start_transfer(bus, address, true); }
void i2c_end_transfer(I2CBus *bus)
{
    if (bus->current) i2c_event_to(bus->current, I2C_FINISH);
    bus->current = NULL;
}
void i2c_nack(I2CBus *bus) { if (bus->current) i2c_event_to(bus->current, I2C_NACK); }
int i2c_send(I2CBus *bus, uint8_t data)
{
    I2CSlaveClass *k;
    if (!bus->current) return 1;
    k = I2C_SLAVE_GET_CLASS(bus->current);
    return k->send ? k->send(bus->current, data) : 1;
}
uint8_t i2c_recv(I2CBus *bus)
{
    I2CSlaveClass *k;
    if (!bus->current) return 0xff;
    k = I2C_SLAVE_GET_CLASS(bus->current);
    return k->recv ? k->recv(bus->current) : 0xff;
}
bool i2c_bus_busy(I2CBus *bus) { return bus->current != NULL; }
bool i2c_slave_realize_and_unref(I2CSlave *dev, I2CBus *bus, Error **errp)
{
    if (bus->n_slaves < 16) bus->slaves[bus->n_slaves++] = dev;
    return qdev_realize(DEVICE(dev), BUS(bus), errp);
}
I2CSlave *i2c_slave_new(const char *name, uint8_t addr)
{
    I2CSlave *s = (I2CSlave *)qdev_new(name);
    s->address = addr;
    return s;
}
I2CSlave *i2c_slave_create_simple(I2CBus *bus, const char *name, uint8_t addr)
{
    I2CSlave *s = (I2CSlave *)qdev_new(name);
    s->address = addr;
    i2c_slave_realize_and_unref(s, bus, &error_fatal);
    return s;
}
static const Property i2c_slave_props[] = { DEFINE_PROP_UINT8("address", I2CSlave, address, 0) };
static void i2c_slave_class_init(ObjectClass *oc, const void *data)
{
    (void)data;
    device_class_set_props(DEVICE_CLASS(oc), i2c_slave_props);
}
static const TypeInfo i2c_slave_type = { .name = TYPE_I2C_SLAVE, .parent = TYPE_DEVICE, .instance_size = sizeof(I2CSlave),
                                         .class_size = sizeof(I2CSlaveClass), .abstract = true, .class_init = i2c_slave_class_init };
static void i2c_register(void) { type_register_static(&i2c_slave_type); }
type_init(i2c_register)

/* ---------------------------------------------------------------- console, input */
QemuConsole *shim_console;
QemuConsole *qemu_graphic_console_create(DeviceState *dev, uint32_t head, const GraphicHwOps *ops, void *opaque)
{
    QemuConsole *c = g_new0(QemuConsole, 1);
    (void)head;
    c->dev = dev; c->ops = ops; c->opaque = opaque;
    if (!shim_console) shim_console = c;
    return c;
}
void qemu_console_resize(QemuConsole *con, int w, int h)
{
    g_free(con->surface.data);
    con->surface.width = w; con->surface.height = h; con->surface.stride = w * 4;
    con->surface.data = g_malloc0((size_t)w * h * 4);
}
DisplaySurface *qemu_console_surface(QemuConsole *con) { return &con->surface; }
void qemu_console_update_full(QemuConsole *con) { con->updates++; }
void dpy_gfx_update(QemuConsole *con, int x, int y, int w, int h) { (void)x; (void)y; (void)w; (void)h; con->updates++; }
void dpy_gfx_update_full(QemuConsole *con) { con->updates++; }

static QemuInputHandlerState *input_handlers[8];
static int n_input;
QemuInputHandlerState *qemu_input_handler_register(DeviceState *dev, const QemuInputHandler *handler)
{
    QemuInputHandlerState *s = g_new0(QemuInputHandlerState, 1);
    s->dev = dev; s->handler = handler;
    if (n_input < 8) input_handlers[n_input++] = s;
    return s;
}
void qemu_input_handler_activate(QemuInputHandlerState *s) { s->active = true; }
/* the lite build passes qcodes directly as "linux" codes */
int qemu_input_linux_to_qcode(int lnx) { return lnx; }
void shim_input_key(int qcode, bool down)
{
    QemuInputEvent e = { .type = 0, .key = { qcode, down } };
    for (int i = 0; i < n_input; i++)
        if (input_handlers[i]->active) input_handlers[i]->handler->event(input_handlers[i]->dev, shim_console, &e);
}

/* ---------------------------------------------------------------- loader */
typedef struct Rom { void *data; size_t len; hwaddr addr; struct Rom *next; } Rom;
static Rom *roms;
int rom_add_blob_fixed(const char *name, const void *blob, size_t len, hwaddr addr)
{
    Rom *r = g_new0(Rom, 1);
    (void)name;
    r->data = g_malloc(len);
    memcpy(r->data, blob, len);
    r->len = len;
    r->addr = addr;
    r->next = roms;
    roms = r;
    return 0;
}
const void *shim_kernel_blob;
size_t shim_kernel_len;

int rom_add_file_fixed(const char *file, hwaddr addr, int index)
{
    FILE *f;
    long n;
    void *b;
    int r;
    (void)index;
    if (!strcmp(file, "blob:"))
        return shim_kernel_blob ? rom_add_blob_fixed(file, shim_kernel_blob, shim_kernel_len, addr) : -1;
    f = fopen(file, "rb");
    if (!f) return -1;
    fseek(f, 0, SEEK_END); n = ftell(f); fseek(f, 0, SEEK_SET);
    b = g_malloc(n > 0 ? n : 1);
    if (n < 0 || fread(b, 1, n, f) != (size_t)n) { fclose(f); g_free(b); return -1; }
    fclose(f);
    r = rom_add_blob_fixed(file, b, n, addr);
    g_free(b);
    return r;
}

void shim_rom_reset(void)
{
    for (Rom *r = roms; r; r = r->next)
        address_space_write_rom(&address_space_memory, r->addr, MEMTXATTRS_UNSPECIFIED, r->data, r->len);
}

/* ---------------------------------------------------------------- CPU */
static ArmCpu the_core;
static void cpu_irq_in(void *opaque, int n, int level)
{
    (void)opaque;
    if (n == ARM_CPU_IRQ) arm_set_irq(&the_core, level);
    else if (n == ARM_CPU_FIQ) arm_set_fiq(&the_core, level);
}
static void tlb_flush_hook(void) { arm_tlb_flush(&the_core); }
extern void (*shim_on_memory_change)(void);
static const TypeInfo cpu_type = { .name = "cortex-a9-arm-cpu", .parent = TYPE_DEVICE, .instance_size = sizeof(ARMCPU) };
static void cpu_register(void) { type_register_static(&cpu_type); }
type_init(cpu_register)

CPUState *cpu_create(const char *typename)
{
    CPUState *cs = (CPUState *)qdev_new(typename);
    ArmBus bus = { NULL, shim_bus_read, shim_bus_write };
    shim_memory_commit();
    arm_init(&the_core, shim_pmap_r, shim_pmap_w, bus);
    cs->core = &the_core;
    qdev_init_gpio_in(DEVICE(cs), cpu_irq_in, 4);
    qdev_realize(DEVICE(cs), NULL, &error_fatal);
    shim_on_memory_change = tlb_flush_hook;
    shim_cpu = cs;
    return cs;
}
void cpu_reset(CPUState *cpu)
{
    int irq = cpu->core->irq_line, fiq = cpu->core->fiq_line;
    arm_reset(cpu->core);
    cpu->core->irq_line = irq;
    cpu->core->fiq_line = fiq;
}
void cpu_set_pc(CPUState *cpu, uint64_t pc) { cpu->core->r[15] = (uint32_t)pc; }

/* ---------------------------------------------------------------- machines, reset */
typedef struct MachineReg { const char *name; void (*init)(MachineClass *); struct MachineReg *next; } MachineReg;
static MachineReg *machines;
void shim_register_machine(const char *name, void (*machine_init)(MachineClass *mc))
{
    MachineReg *m = calloc(1, sizeof(*m));
    m->name = name; m->init = machine_init; m->next = machines; machines = m;
}

typedef struct ResetEntry { QEMUResetHandler *fn; void *opaque; struct ResetEntry *next; } ResetEntry;
static ResetEntry *resets, **resets_tail = &resets;
void qemu_register_reset(QEMUResetHandler *func, void *opaque)
{
    ResetEntry *e = g_new0(ResetEntry, 1);
    e->fn = func; e->opaque = opaque;
    *resets_tail = e;
    resets_tail = &e->next;
}
int shim_reset_requested;
/* as QEMU: the CPU stops at once (the firmware loops on SWRST until the reset takes) */
void qemu_system_reset_request(int reason)
{
    (void)reason;
    shim_reset_requested = 1;
    if (shim_cpu) shim_cpu->core->stop_req = 1;
}
void qemu_system_shutdown_request(int reason)
{
    (void)reason;
    shim_reset_requested = 2;
    if (shim_cpu) shim_cpu->core->stop_req = 1;
}
extern void shim_devices_reset(void);
void shim_system_reset(void)
{
    shim_devices_reset();
    shim_rom_reset();
    for (ResetEntry *e = resets; e; e = e->next) e->fn(e->opaque);
    shim_reset_requested = 0;
}

const char *shim_kernel_filename;

MachineState *shim_machine_create(const char *name)
{
    MachineReg *m;
    MachineClass *mc;
    MachineState *ms;
    for (m = machines; m; m = m->next) if (!strcmp(m->name, name)) break;
    if (!m) return NULL;
    mc = g_new0(MachineClass, 1);
    mc->name = name;
    m->init(mc);
    ms = (MachineState *)object_new("machine");
    object_property_add_child(NULL, "machine", OBJECT(ms));
    ms->cpu_type = mc->default_cpu_type;
    ms->kernel_filename = shim_kernel_filename;
    ms->ram_size = mc->default_ram_size;
    ms->ram = g_new0(MemoryRegion, 1);
    memory_region_init_ram(ms->ram, NULL, mc->default_ram_id ? mc->default_ram_id : "ram", ms->ram_size, &error_fatal);
    mc->init(ms);
    shim_memory_commit();
    shim_system_reset();
    return ms;
}

/* ---------------------------------------------------------------- sockets: none */
int qemu_socket(int domain, int type, int protocol) { (void)domain; (void)type; (void)protocol; errno = ENOSYS; return -1; }
bool qemu_set_blocking(int fd, bool block, Error **errp) { (void)fd; (void)block; (void)errp; return true; }
int socket_set_nodelay(int fd) { (void)fd; return 0; }

/* thd74.h thd7x_pc(): the guest PC for device logs */
uint32_t thd7x_lite_pc(void)
{
    return the_core.r[15];
}

/* exec/icount.h: the raw instruction count (QEMU's -icount counter) */
int64_t icount_get_raw(void) { return shim_cpu ? (int64_t)shim_cpu->core->insns : 0; }
