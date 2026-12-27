/* SPDX-License-Identifier: GPL-2.0-or-later */
/* qemu-shim, part 2: chardev, I2C, SD, block, console, input, loader, boards, CPU, fifo8, sockets. */
#ifndef QEMU_SHIM_HW_H
#define QEMU_SHIM_HW_H

#include "qemu-shim.h"

/* ---------------------------------------------------------------- chardev */
typedef struct Chardev Chardev;
typedef struct CharBackend CharBackend;
typedef struct CharBackend CharFrontend;      /* QEMU 11 name */
typedef struct ChardevBackend { int dummy; } ChardevBackend;
typedef enum { CHR_EVENT_BREAK, CHR_EVENT_OPENED, CHR_EVENT_MUX_IN, CHR_EVENT_MUX_OUT, CHR_EVENT_CLOSED } QEMUChrEvent;
typedef int IOCanReadHandler(void *opaque);
typedef void IOReadHandler(void *opaque, const uint8_t *buf, int size);
typedef void IOEventHandler(void *opaque, QEMUChrEvent event);
typedef int BackendChangeHandler(void *opaque);
typedef struct GMainContext GMainContext;

struct Chardev {
    Object parent_obj;
    char *label;
    CharBackend *be;
    /* host sink (lite): bytes written by the guest side */
    void (*host_write)(void *opaque, const uint8_t *buf, int len);
    void *host_opaque;
};
typedef struct ChardevClass {
    ObjectClass parent_class;
    bool internal;
    bool (*chr_open)(Chardev *chr, ChardevBackend *backend, Error **errp);
    int (*chr_write)(Chardev *s, const uint8_t *buf, int len);
    void (*chr_accept_input)(Chardev *chr);
} ChardevClass;
struct CharBackend {
    Chardev *chr;
    IOCanReadHandler *chr_can_read;
    IOReadHandler *chr_read;
    IOEventHandler *chr_event;
    void *opaque;
};
#define TYPE_CHARDEV "chardev"
/* named chardevs (-chardev id=...): none in the lite engines */
static inline Chardev *qemu_chr_find(const char *name) { (void)name; return NULL; }
#define CHARDEV(obj) ((Chardev *)(obj))
#define CHARDEV_CLASS(klass) ((ChardevClass *)(klass))
#define CHARDEV_GET_CLASS(obj) ((ChardevClass *)object_get_class(OBJECT(obj)))
Chardev *qemu_chardev_new(const char *id, const char *typename, ChardevBackend *backend, GMainContext *ctx, Error **errp);
Chardev *qemu_chr_fe_get_driver(CharBackend *be);
bool qemu_chr_fe_backend_connected(CharBackend *be);
void qemu_chr_fe_set_handlers(CharBackend *b, IOCanReadHandler *fd_can_read, IOReadHandler *fd_read,
                              IOEventHandler *fd_event, BackendChangeHandler *be_change, void *opaque,
                              GMainContext *context, bool set_open);
int qemu_chr_fe_write_all(CharBackend *be, const uint8_t *buf, int len);
int qemu_chr_fe_write(CharBackend *be, const uint8_t *buf, int len);
void qemu_chr_fe_accept_input(CharBackend *be);
int qemu_chr_be_can_write(Chardev *s);
void qemu_chr_be_write(Chardev *s, const uint8_t *buf, int len);
void qdev_prop_set_chr(DeviceState *dev, const char *name, Chardev *value);
Chardev *serial_hd(int i);
/* lite: a plain host chardev (guest output to a callback, host input with shim_chr_input) */
Chardev *shim_chardev_host(const char *label, void (*write)(void *, const uint8_t *, int), void *opaque);
int shim_chr_input(Chardev *chr, const uint8_t *buf, int len);   /* returns bytes taken */
extern Chardev *shim_serial[4];

/* ---------------------------------------------------------------- block */
typedef struct BlockBackend {
    uint8_t *data;          /* flat drive, or NULL for a sparse one (chunk[]) */
    uint64_t size;
    bool dirty;
    char *name;
    /* sparse drive (the web microSD card): 64 KB chunks made on first write, read as zeros until then */
    uint8_t **chunk;
    uint8_t *chunk_dirty;   /* per chunk: written since the host last took it */
    uint32_t nchunk;
} BlockBackend;
#define SHIM_CHUNK_SHIFT 16
#define SHIM_CHUNK (1u << SHIM_CHUNK_SHIFT)
typedef enum { IF_NONE, IF_IDE, IF_SCSI, IF_FLOPPY, IF_PFLASH, IF_MTD, IF_SD, IF_VIRTIO, IF_XEN, IF_COUNT } BlockInterfaceType;
typedef struct DriveInfo { BlockBackend *blk; } DriveInfo;
DriveInfo *drive_get(BlockInterfaceType type, int bus, int unit);
BlockBackend *blk_by_legacy_dinfo(DriveInfo *dinfo);
BlockBackend *shim_drive_attach_sparse(BlockInterfaceType type, int unit, uint64_t size, const char *name);
uint8_t *shim_blk_chunk(BlockBackend *blk, uint32_t i, bool create);
int blk_pread(BlockBackend *blk, int64_t offset, int64_t bytes, void *buf, int flags);
int blk_pwrite(BlockBackend *blk, int64_t offset, int64_t bytes, const void *buf, int flags);
int64_t blk_getlength(BlockBackend *blk);
bool blk_is_read_only(BlockBackend *blk);
bool qdev_prop_set_drive_err(DeviceState *dev, const char *name, BlockBackend *value, Error **errp);
#define qdev_prop_set_drive(dev, name, value) qdev_prop_set_drive_err(dev, name, value, error_abort)
/* lite: attach host buffers as drives (the buffer stays owned by the caller) */
BlockBackend *shim_drive_attach(BlockInterfaceType type, int unit, uint8_t *data, uint64_t size, const char *name);

/* ---------------------------------------------------------------- bottom halves */
/* A bottom half runs as soon as the CPU leaves its current slice: a virtual-clock timer due now. */
typedef struct QEMUBH QEMUBH;
typedef void QEMUBHFunc(void *opaque);
QEMUBH *qemu_bh_new(QEMUBHFunc *cb, void *opaque);
#define qemu_bh_new_guarded(cb, opaque, guard) qemu_bh_new((cb), (opaque))
void qemu_bh_schedule(QEMUBH *bh);
void qemu_bh_cancel(QEMUBH *bh);
void qemu_bh_delete(QEMUBH *bh);
/* -drive by name: none in the lite engines */
static inline BlockBackend *blk_by_name(const char *name) { (void)name; return NULL; }

/* ---------------------------------------------------------------- I2C */
enum i2c_event { I2C_START_RECV, I2C_START_SEND, I2C_START_SEND_ASYNC, I2C_FINISH, I2C_NACK };
typedef struct I2CSlave I2CSlave;
typedef struct I2CBus {
    BusState qbus;
    I2CSlave *slaves[16];
    int n_slaves;
    I2CSlave *current;
    bool recv;
} I2CBus;
struct I2CSlave {
    DeviceState qdev;
    uint8_t address;
};
typedef struct I2CSlaveClass {
    DeviceClass parent_class;
    int (*send)(I2CSlave *s, uint8_t data);
    void (*send_async)(I2CSlave *s, uint8_t data);
    uint8_t (*recv)(I2CSlave *s);
    int (*event)(I2CSlave *s, enum i2c_event event);
    bool (*match_and_add)(I2CSlave *candidate, uint8_t address, bool broadcast, void *current_devs);
} I2CSlaveClass;
#define TYPE_I2C_SLAVE "i2c-slave"
#define TYPE_I2C_BUS "i2c-bus"
#define I2C_SLAVE(obj) ((I2CSlave *)(obj))
#define I2C_SLAVE_CLASS(klass) ((I2CSlaveClass *)(klass))
#define I2C_SLAVE_GET_CLASS(obj) ((I2CSlaveClass *)object_get_class(OBJECT(obj)))
#define I2C_BUS(obj) ((I2CBus *)(obj))
I2CBus *i2c_init_bus(DeviceState *parent, const char *name);
int i2c_start_transfer(I2CBus *bus, uint8_t address, bool is_recv);
int i2c_start_send(I2CBus *bus, uint8_t address);
int i2c_start_recv(I2CBus *bus, uint8_t address);
void i2c_end_transfer(I2CBus *bus);
void i2c_nack(I2CBus *bus);
int i2c_send(I2CBus *bus, uint8_t data);
uint8_t i2c_recv(I2CBus *bus);
bool i2c_bus_busy(I2CBus *bus);
bool i2c_slave_realize_and_unref(I2CSlave *dev, I2CBus *bus, Error **errp);
I2CSlave *i2c_slave_create_simple(I2CBus *bus, const char *name, uint8_t addr);
I2CSlave *i2c_slave_new(const char *name, uint8_t addr);

/* ---------------------------------------------------------------- SD */
typedef struct SDRequest { uint32_t cmd; uint32_t arg; uint8_t crc; } SDRequest;
typedef struct SDState SDState;
typedef struct SDBus { BusState qbus; SDState *card; } SDBus;
#define TYPE_SD_BUS "sd-bus"
/* the bus class hooks a controller can set (sdhi.c: card-detect); the lite SD card calls them when present */
typedef struct SDBusClass {
    ObjectClass parent_class;
    void (*set_inserted)(DeviceState *dev, bool inserted);
    void (*set_readonly)(DeviceState *dev, bool readonly);
} SDBusClass;
#define SD_BUS_CLASS(klass) ((SDBusClass *)(klass))
#define TYPE_SD_CARD "sd-card"
#define SD_BUS(obj) ((SDBus *)(obj))
int sdbus_do_command(SDBus *sd, SDRequest *req, uint8_t *response, size_t respsz);
void sdbus_write_byte(SDBus *sd, uint8_t value);
uint8_t sdbus_read_byte(SDBus *sd);
void sdbus_write_data(SDBus *sdbus, const void *buf, size_t length);
void sdbus_read_data(SDBus *sdbus, void *buf, size_t length);
bool sdbus_data_ready(SDBus *sd);
bool sdbus_get_inserted(SDBus *sd);
bool sdbus_get_readonly(SDBus *sd);

/* ---------------------------------------------------------------- display */
typedef struct DisplaySurface { int width, height, stride; uint8_t *data; } DisplaySurface;
typedef struct QemuConsole QemuConsole;
typedef struct GraphicHwOps {
    void (*invalidate)(void *opaque);
    bool (*gfx_update)(void *opaque);   /* QEMU 11: returns bool */
    bool gfx_update_async;
    void (*text_update)(void *opaque, uint32_t *text);
    void (*ui_info)(void *opaque, uint32_t head, void *info);
    void (*gl_block)(void *opaque, bool block);
} GraphicHwOps;
struct QemuConsole {
    DisplaySurface surface;
    const GraphicHwOps *ops;
    void *opaque;
    DeviceState *dev;
    uint64_t updates;          /* counts qemu_console_update_full / dpy_gfx_update */
};
QemuConsole *qemu_graphic_console_create(DeviceState *dev, uint32_t head, const GraphicHwOps *ops, void *opaque);
void qemu_console_resize(QemuConsole *con, int width, int height);
DisplaySurface *qemu_console_surface(QemuConsole *con);
void qemu_console_update_full(QemuConsole *con);
void dpy_gfx_update(QemuConsole *con, int x, int y, int w, int h);
void dpy_gfx_update_full(QemuConsole *con);
static inline void *surface_data(DisplaySurface *s) { return s->data; }
static inline int surface_stride(DisplaySurface *s) { return s->stride; }
static inline int surface_width(DisplaySurface *s) { return s->width; }
static inline int surface_height(DisplaySurface *s) { return s->height; }
static inline int surface_bytes_per_pixel(DisplaySurface *s) { (void)s; return 4; }
static inline int surface_bits_per_pixel(DisplaySurface *s) { (void)s; return 32; }
extern QemuConsole *shim_console;      /* the first graphic console */

/* ---------------------------------------------------------------- input */
typedef enum {
    Q_KEY_CODE_UNMAPPED = 0,
    Q_KEY_CODE_SHIFT, Q_KEY_CODE_SHIFT_R, Q_KEY_CODE_ALT, Q_KEY_CODE_ALT_R, Q_KEY_CODE_CTRL, Q_KEY_CODE_CTRL_R,
    Q_KEY_CODE_MENU, Q_KEY_CODE_ESC,
    Q_KEY_CODE_1, Q_KEY_CODE_2, Q_KEY_CODE_3, Q_KEY_CODE_4, Q_KEY_CODE_5, Q_KEY_CODE_6, Q_KEY_CODE_7,
    Q_KEY_CODE_8, Q_KEY_CODE_9, Q_KEY_CODE_0, Q_KEY_CODE_MINUS, Q_KEY_CODE_EQUAL, Q_KEY_CODE_BACKSPACE,
    Q_KEY_CODE_TAB, Q_KEY_CODE_Q, Q_KEY_CODE_W, Q_KEY_CODE_E, Q_KEY_CODE_R, Q_KEY_CODE_T, Q_KEY_CODE_Y,
    Q_KEY_CODE_U, Q_KEY_CODE_I, Q_KEY_CODE_O, Q_KEY_CODE_P, Q_KEY_CODE_BRACKET_LEFT, Q_KEY_CODE_BRACKET_RIGHT,
    Q_KEY_CODE_RET, Q_KEY_CODE_A, Q_KEY_CODE_S, Q_KEY_CODE_D, Q_KEY_CODE_F, Q_KEY_CODE_G, Q_KEY_CODE_H,
    Q_KEY_CODE_J, Q_KEY_CODE_K, Q_KEY_CODE_L, Q_KEY_CODE_SEMICOLON, Q_KEY_CODE_APOSTROPHE, Q_KEY_CODE_GRAVE_ACCENT,
    Q_KEY_CODE_BACKSLASH, Q_KEY_CODE_Z, Q_KEY_CODE_X, Q_KEY_CODE_C, Q_KEY_CODE_V, Q_KEY_CODE_B, Q_KEY_CODE_N,
    Q_KEY_CODE_M, Q_KEY_CODE_COMMA, Q_KEY_CODE_DOT, Q_KEY_CODE_SLASH, Q_KEY_CODE_ASTERISK, Q_KEY_CODE_SPC,
    Q_KEY_CODE_CAPS_LOCK, Q_KEY_CODE_F1, Q_KEY_CODE_F2, Q_KEY_CODE_F3, Q_KEY_CODE_F4, Q_KEY_CODE_F5,
    Q_KEY_CODE_F6, Q_KEY_CODE_F7, Q_KEY_CODE_F8, Q_KEY_CODE_F9, Q_KEY_CODE_F10, Q_KEY_CODE_F11, Q_KEY_CODE_F12,
    Q_KEY_CODE_UP, Q_KEY_CODE_DOWN, Q_KEY_CODE_LEFT, Q_KEY_CODE_RIGHT, Q_KEY_CODE_HOME, Q_KEY_CODE_END,
    Q_KEY_CODE_PGUP, Q_KEY_CODE_PGDN, Q_KEY_CODE_INSERT, Q_KEY_CODE_DELETE,
    Q_KEY_CODE_KP_0, Q_KEY_CODE_KP_1, Q_KEY_CODE_KP_2, Q_KEY_CODE_KP_3, Q_KEY_CODE_KP_4, Q_KEY_CODE_KP_5,
    Q_KEY_CODE_KP_6, Q_KEY_CODE_KP_7, Q_KEY_CODE_KP_8, Q_KEY_CODE_KP_9, Q_KEY_CODE_KP_ENTER,
    Q_KEY_CODE_KP_MULTIPLY, Q_KEY_CODE_KP_DIVIDE, Q_KEY_CODE_KP_ADD, Q_KEY_CODE_KP_SUBTRACT, Q_KEY_CODE_KP_DECIMAL,
    Q_KEY_CODE__MAX
} QKeyCode;
#define INPUT_EVENT_MASK_KEY 1
#define INPUT_EVENT_MASK_BTN 2
#define INPUT_EVENT_MASK_REL 4
#define INPUT_EVENT_MASK_ABS 8
enum { INPUT_EVENT_KIND_KEY = 0, INPUT_EVENT_KIND_BTN = 1, INPUT_EVENT_KIND_REL = 2, INPUT_EVENT_KIND_ABS = 3 };
enum { INPUT_AXIS_X = 0, INPUT_AXIS_Y = 1 };
typedef enum { INPUT_BUTTON_LEFT = 0, INPUT_BUTTON_MIDDLE = 1, INPUT_BUTTON_RIGHT = 2,
       INPUT_BUTTON_WHEEL_UP = 3, INPUT_BUTTON_WHEEL_DOWN = 4 } InputButton;
#define INPUT_EVENT_ABS_MIN 0x0000
#define INPUT_EVENT_ABS_MAX 0x7FFF
typedef struct QemuInputEvent {
    int type;
    struct { int key; bool down; } key;          /* KEY (the lite build's key code, a QKeyCode) */
    struct { int button; bool down; } btn;       /* BTN */
    struct { int axis; int64_t value; } abs;     /* ABS, REL */
} QemuInputEvent;
static inline int qemu_input_scale_axis(int value, int min_in, int max_in, int min_out, int max_out)
{
    int64_t range_in = (int64_t)max_in - min_in, range_out = (int64_t)max_out - min_out;
    if (range_in < 1) return min_out + range_out / 2;
    return (int)(((int64_t)value - min_in) * range_out / range_in + min_out);
}
static inline bool qemu_input_is_absolute(QemuConsole *con) { (void)con; return true; }
typedef struct QemuInputHandler {
    const char *name;
    uint32_t mask;
    void (*event)(DeviceState *dev, QemuConsole *src, QemuInputEvent *evt);
    void (*sync)(DeviceState *dev);
} QemuInputHandler;
typedef struct QemuInputHandlerState { DeviceState *dev; const QemuInputHandler *handler; bool active; } QemuInputHandlerState;
QemuInputHandlerState *qemu_input_handler_register(DeviceState *dev, const QemuInputHandler *handler);
void qemu_input_handler_activate(QemuInputHandlerState *s);
int qemu_input_linux_to_qcode(int lnx);

/* ---------------------------------------------------------------- loader */
int rom_add_blob_fixed(const char *name, const void *blob, size_t len, hwaddr addr);
/* the file, or with the name "blob:" the image the engine was handed (shim_kernel_blob/len); index ignored */
int rom_add_file_fixed(const char *file, hwaddr addr, int index);
extern const void *shim_kernel_blob;
extern size_t shim_kernel_len;
void shim_rom_reset(void);

/* ---------------------------------------------------------------- CPU and boards */
typedef struct CPUState { DeviceState parent_obj; struct ArmCpu *core; } CPUState;
typedef struct ARMCPU { CPUState parent_obj; struct { uint32_t regs[16]; } env; } ARMCPU;   /* env: never filled (debug lines only) */
#define CPU(obj) ((CPUState *)(obj))
#define ARM_CPU(obj) ((ARMCPU *)(obj))
#define ARM_CPU_TYPE_NAME(name) (name "-arm-cpu")
#define TYPE_ARM_CPU "arm-cpu"
enum { ARM_CPU_IRQ = 0, ARM_CPU_FIQ = 1, ARM_CPU_VIRQ = 2, ARM_CPU_VFIQ = 3 };
CPUState *cpu_create(const char *typename);
void cpu_reset(CPUState *cpu);
void cpu_set_pc(CPUState *cpu, uint64_t pc);
extern CPUState *shim_cpu;

typedef struct MachineState {
    Object parent_obj;
    MemoryRegion *ram;
    uint64_t ram_size;
    const char *cpu_type;
    const char *kernel_filename;   /* -kernel; the web engine passes "blob:" and sets shim_kernel_blob */
} MachineState;
typedef struct MachineClass {
    ObjectClass parent_class;
    const char *name, *desc, *alias;
    void (*init)(MachineState *state);
    const char *default_cpu_type;
    int max_cpus, min_cpus, default_cpus;
    uint64_t default_ram_size;
    const char *default_ram_id;
    bool ignore_memory_transaction_failures;
    int block_default_type;
    bool no_parallel, no_floppy, no_cdrom, no_sdcard;
    const char **valid_cpu_types;
} MachineClass;
#define MACHINE(obj) ((MachineState *)(obj))
void shim_register_machine(const char *name, void (*machine_init)(MachineClass *mc));
#define DEFINE_MACHINE_ARM(namestr, machine_initfn) \
    static void __attribute__((constructor)) shim_machine_reg_##machine_initfn(void) \
    { shim_register_machine(namestr, machine_initfn); }
#define DEFINE_MACHINE(namestr, machine_initfn) DEFINE_MACHINE_ARM(namestr, machine_initfn)
/* create and initialise the named machine; returns NULL if unknown */
MachineState *shim_machine_create(const char *name);

/* ---------------------------------------------------------------- fifo8 */
typedef struct Fifo8 { uint8_t *data; uint32_t capacity, head, num; } Fifo8;
static inline void fifo8_create(Fifo8 *f, uint32_t capacity) { f->data = g_malloc0(capacity); f->capacity = capacity; f->head = f->num = 0; }
static inline void fifo8_destroy(Fifo8 *f) { g_free(f->data); f->data = NULL; }
static inline void fifo8_reset(Fifo8 *f) { f->head = f->num = 0; }
static inline bool fifo8_is_empty(Fifo8 *f) { return f->num == 0; }
static inline bool fifo8_is_full(Fifo8 *f) { return f->num == f->capacity; }
static inline uint32_t fifo8_num_used(Fifo8 *f) { return f->num; }
static inline uint32_t fifo8_num_free(Fifo8 *f) { return f->capacity - f->num; }
static inline void fifo8_push(Fifo8 *f, uint8_t v) { if (f->num < f->capacity) { f->data[(f->head + f->num) % f->capacity] = v; f->num++; } }
static inline uint8_t fifo8_pop(Fifo8 *f) { uint8_t v = 0; if (f->num) { v = f->data[f->head]; f->head = (f->head + 1) % f->capacity; f->num--; } return v; }
static inline uint8_t fifo8_peek(Fifo8 *f) { return f->num ? f->data[f->head] : 0; }

/* ---------------------------------------------------------------- flash */
typedef struct PFlashCFI02 PFlashCFI02;
PFlashCFI02 *pflash_cfi02_register(hwaddr base, const char *name, hwaddr size, BlockBackend *blk,
                                   uint32_t sector_len, int nb_mappings, int width,
                                   uint16_t id0, uint16_t id1, uint16_t id2, uint16_t id3,
                                   uint16_t unlock_addr0, uint16_t unlock_addr1, int be);

/* ---------------------------------------------------------------- misc system */
typedef struct RTCState RTCState;
#define TYPE_UNIMPLEMENTED_DEVICE "unimplemented-device"
void qemu_system_shutdown_request(int reason);

/* sockets: none in the lite build (the page never connects anywhere) */
#if defined(__wasi__)
/* WASI: the web build never opens sockets; these keep the desktop audio-socket code compiling, inert */
#include <sys/socket.h>
#include <netinet/in.h>
#ifndef SOL_SOCKET
#define SOL_SOCKET 1
#endif
#ifndef SO_RCVBUF
#define SO_RCVBUF 8
#endif
#ifndef TCP_NODELAY
#define TCP_NODELAY 1
#endif
static inline int shim_sock_fail(void) { errno = ENOSYS; return -1; }
#define setsockopt(...) shim_sock_fail()
#define connect(...) shim_sock_fail()
#define inet_pton(...) 0
#define inet_aton(...) 0
#elif !defined(SHIM_NO_SOCKETS)
#include <sys/socket.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#endif
int qemu_socket(int domain, int type, int protocol);
bool qemu_set_blocking(int fd, bool block, Error **errp);
int socket_set_nodelay(int fd);

#endif
