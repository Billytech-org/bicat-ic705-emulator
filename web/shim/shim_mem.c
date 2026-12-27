/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * qemu-shim: memory regions, the flat view of the system address space, device dispatch, and the
 * page maps the ARM core reads RAM through. Overlap rules as QEMU: among siblings the higher
 * priority wins, at equal priority the region added last.
 */
#include "qemu-shim-hw.h"

typedef struct FlatRange {
    uint64_t start, end;        /* [start, end) in the address space */
    MemoryRegion *mr;           /* terminal region */
    uint64_t offset;            /* offset of start within mr */
} FlatRange;

static MemoryRegion system_memory;
AddressSpace address_space_memory = { &system_memory, "memory" };
static FlatRange *flat;
static int n_flat, cap_flat;
static bool dirty_layout = true;
uint8_t **shim_pmap_r, **shim_pmap_w;
void (*shim_on_memory_change)(void);

MemoryRegion *get_system_memory(void)
{
    if (!system_memory.is_container) {
        system_memory.is_container = true;
        system_memory.size = 1ULL << 32;
        system_memory.name = g_strdup("system");
        system_memory.enabled = true;
    }
    return &system_memory;
}

/* ---------------------------------------------------------------- regions */
void memory_region_init(MemoryRegion *mr, Object *owner, const char *name, uint64_t size)
{
    memset(mr, 0, sizeof(*mr));
    mr->owner = owner;
    mr->name = g_strdup(name ? name : "anon");
    mr->size = size;
    mr->is_container = true;
    mr->enabled = true;
}

void memory_region_init_io(MemoryRegion *mr, Object *owner, const MemoryRegionOps *ops, void *opaque,
                           const char *name, uint64_t size)
{
    memory_region_init(mr, owner, name, size);
    mr->is_container = false;
    mr->ops = ops;
    mr->opaque = opaque;
}

bool memory_region_init_ram(MemoryRegion *mr, Object *owner, const char *name, uint64_t size, Error **errp)
{
    (void)errp;
    memory_region_init(mr, owner, name, size);
    mr->is_container = false;
    mr->ram = g_malloc0(size);
    return true;
}
bool memory_region_init_ram_nomigrate(MemoryRegion *mr, Object *owner, const char *name, uint64_t size, Error **errp)
{
    return memory_region_init_ram(mr, owner, name, size, errp);
}
bool memory_region_init_rom(MemoryRegion *mr, Object *owner, const char *name, uint64_t size, Error **errp)
{
    memory_region_init_ram(mr, owner, name, size, errp);
    mr->readonly = true;
    return true;
}
bool memory_region_init_rom_device(MemoryRegion *mr, Object *owner, const MemoryRegionOps *ops, void *opaque,
                                   const char *name, uint64_t size, Error **errp)
{
    memory_region_init_ram(mr, owner, name, size, errp);
    mr->ops = ops;
    mr->opaque = opaque;
    mr->romd_mode = true;
    return true;
}
void memory_region_init_alias(MemoryRegion *mr, Object *owner, const char *name, MemoryRegion *orig,
                              hwaddr offset, uint64_t size)
{
    memory_region_init(mr, owner, name, size);
    mr->is_container = false;
    mr->alias = orig;
    mr->alias_offset = offset;
}

void memory_region_add_subregion_overlap(MemoryRegion *mr, hwaddr offset, MemoryRegion *sub, int priority)
{
    MemoryRegion **pp = &mr->subregions;
    sub->container = mr;
    sub->addr = offset;
    sub->priority = priority;
    while (*pp && (*pp)->priority > priority) pp = &(*pp)->next_sub;
    sub->next_sub = *pp;          /* equal priority: the newest goes first and wins */
    *pp = sub;
    dirty_layout = true;
}
void memory_region_add_subregion(MemoryRegion *mr, hwaddr offset, MemoryRegion *sub)
{
    memory_region_add_subregion_overlap(mr, offset, sub, 0);
}
void memory_region_del_subregion(MemoryRegion *mr, MemoryRegion *sub)
{
    for (MemoryRegion **pp = &mr->subregions; *pp; pp = &(*pp)->next_sub)
        if (*pp == sub) { *pp = sub->next_sub; break; }
    sub->container = NULL;
    dirty_layout = true;
}
void memory_region_set_enabled(MemoryRegion *mr, bool enabled)
{
    if (mr->enabled != enabled) { mr->enabled = enabled; dirty_layout = true; }
}
void memory_region_rom_device_set_romd(MemoryRegion *mr, bool romd_mode)
{
    if (mr->romd_mode != romd_mode) {
        mr->romd_mode = romd_mode;
        dirty_layout = true;
        shim_memory_commit();
    }
}
void *memory_region_get_ram_ptr(MemoryRegion *mr) { return mr->alias ? mr->alias->ram + mr->alias_offset : mr->ram; }
uint64_t memory_region_size(MemoryRegion *mr) { return mr->size; }
bool memory_region_is_ram(MemoryRegion *mr) { return mr->ram && !mr->ops; }
void memory_region_set_dirty(MemoryRegion *mr, hwaddr addr, hwaddr size) { (void)mr; (void)addr; (void)size; }
void memory_region_flush_rom_device(MemoryRegion *mr, hwaddr addr, hwaddr size) { (void)mr; (void)addr; (void)size; }
void memory_region_unref(MemoryRegion *mr) { (void)mr; }
void memory_region_ref(MemoryRegion *mr) { (void)mr; }
const char *memory_region_name(const MemoryRegion *mr) { return mr->name; }

/* ---------------------------------------------------------------- flat view */
static void flat_add(uint64_t s, uint64_t e, MemoryRegion *mr, uint64_t off)
{
    if (n_flat == cap_flat) {
        cap_flat = cap_flat ? cap_flat * 2 : 256;
        flat = g_renew(FlatRange, flat, cap_flat);
    }
    flat[n_flat++] = (FlatRange){ s, e, mr, off };
}

/* claim [s,e) for mr minus what is already claimed (flat holds claimed ranges, unsorted while rendering) */
static void claim(uint64_t s, uint64_t e, MemoryRegion *mr, uint64_t off)
{
    /* collect overlapping claimed ranges, then fill the gaps */
    int n0 = n_flat;
    uint64_t cur = s;
    while (cur < e) {
        uint64_t next_start = e, next_end = 0;
        bool inside = false;
        for (int i = 0; i < n0; i++) {
            if (flat[i].start <= cur && cur < flat[i].end) { inside = true; next_end = flat[i].end; break; }
            if (flat[i].start > cur && flat[i].start < next_start) next_start = flat[i].start;
        }
        if (inside) { cur = next_end; continue; }
        flat_add(cur, next_start, mr, off + (cur - s));
        cur = next_start;
    }
}

static void render(MemoryRegion *mr, uint64_t base, uint64_t clip_s, uint64_t clip_e)
{
    uint64_t s = base, e = base + mr->size;
    if (!mr->enabled) return;
    if (s < clip_s) s = clip_s;
    if (e > clip_e) e = clip_e;
    if (s >= e) return;
    if (mr->is_container) {
        for (MemoryRegion *c = mr->subregions; c; c = c->next_sub)
            render(c, base + c->addr, s, e);
        return;
    }
    if (mr->alias) {
        /* render the alias target shifted */
        MemoryRegion *t = mr->alias;
        claim(s, e, t, mr->alias_offset + (s - base));
        return;
    }
    claim(s, e, mr, s - base);
}

static int cmp_fr(const void *a, const void *b)
{
    const FlatRange *x = a, *y = b;
    return x->start < y->start ? -1 : x->start > y->start;
}

void shim_memory_commit(void)
{
    if (!dirty_layout && shim_pmap_r) return;
    dirty_layout = false;
    n_flat = 0;
    render(get_system_memory(), 0, 0, 1ULL << 32);
    qsort(flat, n_flat, sizeof(*flat), cmp_fr);
    if (!shim_pmap_r) {
        shim_pmap_r = g_malloc0(sizeof(uint8_t *) << 20);
        shim_pmap_w = g_malloc0(sizeof(uint8_t *) << 20);
    } else {
        memset(shim_pmap_r, 0, sizeof(uint8_t *) << 20);
        memset(shim_pmap_w, 0, sizeof(uint8_t *) << 20);
    }
    for (int i = 0; i < n_flat; i++) {
        FlatRange *f = &flat[i];
        MemoryRegion *mr = f->mr;
        if (!mr->ram) continue;
        bool rd = !mr->ops || mr->romd_mode;
        bool wr = !mr->ops && !mr->readonly;
        uint64_t p0 = (f->start + 0xfff) >> 12, p1 = f->end >> 12;
        if (((f->start ^ f->offset) & 0xfff)) continue;      /* not page-aligned: slow path */
        for (uint64_t p = p0; p < p1; p++) {
            uint8_t *h = mr->ram + f->offset + ((p << 12) - f->start);
            if (rd) shim_pmap_r[p] = h;
            if (wr) shim_pmap_w[p] = h;
        }
    }
    if (shim_on_memory_change) shim_on_memory_change();
}

static FlatRange *flat_find(uint64_t a)
{
    int lo = 0, hi = n_flat - 1;
    if (dirty_layout) shim_memory_commit();
    while (lo <= hi) {
        int m = (lo + hi) / 2;
        if (a < flat[m].start) hi = m - 1;
        else if (a >= flat[m].end) lo = m + 1;
        else return &flat[m];
    }
    return NULL;
}

/* ---------------------------------------------------------------- dispatch */
static uint64_t io_read1(MemoryRegion *mr, hwaddr off, unsigned size)
{
    const MemoryRegionOps *ops = mr->ops;
    if (ops->read_with_attrs) {
        uint64_t d = 0;
        ops->read_with_attrs(mr->opaque, off, &d, size, MEMTXATTRS_UNSPECIFIED);
        return d;
    }
    return ops->read ? ops->read(mr->opaque, off, size) : 0;
}

static void io_write1(MemoryRegion *mr, hwaddr off, uint64_t v, unsigned size)
{
    const MemoryRegionOps *ops = mr->ops;
    if (ops->write_with_attrs) ops->write_with_attrs(mr->opaque, off, v, size, MEMTXATTRS_UNSPECIFIED);
    else if (ops->write) ops->write(mr->opaque, off, v, size);
}

static void impl_sizes(const MemoryRegionOps *ops, unsigned *mn, unsigned *mx)
{
    *mn = ops->impl.min_access_size ? ops->impl.min_access_size : 1;
    *mx = ops->impl.max_access_size ? ops->impl.max_access_size : 4;
}

/* as QEMU's access_with_adjusted_size (little-endian) */
static uint64_t io_read(MemoryRegion *mr, hwaddr off, unsigned size)
{
    unsigned mn, mx;
    impl_sizes(mr->ops, &mn, &mx);
    if (size < mn) {
        hwaddr a = off & ~(hwaddr)(mn - 1);
        uint64_t v = io_read1(mr, a, mn);
        return (v >> ((off - a) * 8)) & (size == 8 ? ~0ULL : ((1ULL << (size * 8)) - 1));
    }
    if (size > mx) {
        uint64_t v = 0;
        for (unsigned i = 0; i < size; i += mx) v |= io_read1(mr, off + i, mx) << (i * 8);
        return v;
    }
    return io_read1(mr, off, size);
}

static void io_write(MemoryRegion *mr, hwaddr off, uint64_t v, unsigned size)
{
    unsigned mn, mx;
    impl_sizes(mr->ops, &mn, &mx);
    if (size < mn) {
        hwaddr a = off & ~(hwaddr)(mn - 1);
        io_write1(mr, a, v << ((off - a) * 8), mn);
        return;
    }
    if (size > mx) {
        for (unsigned i = 0; i < size; i += mx) io_write1(mr, off + i, v >> (i * 8), mx);
        return;
    }
    io_write1(mr, off, v, size);
}

static uint64_t phys_read(uint64_t a, unsigned size)
{
    FlatRange *f = flat_find(a);
    uint64_t off;
    if (!f) return 0;
    off = f->offset + (a - f->start);
    if (a + size > f->end) {            /* straddles ranges: byte-wise */
        uint64_t v = 0;
        for (unsigned i = 0; i < size; i++) v |= phys_read(a + i, 1) << (8 * i);
        return v;
    }
    if (f->mr->ram && (!f->mr->ops || f->mr->romd_mode)) {
        uint64_t v = 0;
        memcpy(&v, f->mr->ram + off, size);
        return v;
    }
    if (!f->mr->ops) return 0;
    return io_read(f->mr, off, size);
}

static void phys_write(uint64_t a, uint64_t v, unsigned size)
{
    FlatRange *f = flat_find(a);
    uint64_t off;
    if (!f) return;
    off = f->offset + (a - f->start);
    if (a + size > f->end) {
        for (unsigned i = 0; i < size; i++) phys_write(a + i, v >> (8 * i), 1);
        return;
    }
    if (f->mr->ops) { io_write(f->mr, off, v, size); return; }
    if (f->mr->ram && !f->mr->readonly) memcpy(f->mr->ram + off, &v, size);
}

uint32_t shim_bus_read(void *opaque, uint32_t pa, int size) { (void)opaque; return phys_read(pa, size); }
void shim_bus_write(void *opaque, uint32_t pa, uint32_t v, int size) { (void)opaque; phys_write(pa, v, size); }

MemTxResult address_space_rw(AddressSpace *as, hwaddr addr, MemTxAttrs attrs, void *buf, hwaddr len, bool is_write)
{
    uint8_t *b = buf;
    (void)as; (void)attrs;
    while (len) {
        FlatRange *f = flat_find(addr);
        if (!f) { if (!is_write) memset(b, 0, len); return MEMTX_DECODE_ERROR; }
        uint64_t n = MIN(len, f->end - addr), off = f->offset + (addr - f->start);
        if (f->mr->ram && (is_write ? !f->mr->ops && !f->mr->readonly : (!f->mr->ops || f->mr->romd_mode))) {
            if (is_write) memcpy(f->mr->ram + off, b, n); else memcpy(b, f->mr->ram + off, n);
        } else {
            /* device: natural-size chunks */
            uint64_t done = 0;
            while (done < n) {
                unsigned sz = ((addr + done) & 3) == 0 && n - done >= 4 ? 4 : ((addr + done) & 1) == 0 && n - done >= 2 ? 2 : 1;
                if (is_write) {
                    uint32_t v = 0;
                    memcpy(&v, b + done, sz);
                    phys_write(addr + done, v, sz);
                } else {
                    uint32_t v = phys_read(addr + done, sz);
                    memcpy(b + done, &v, sz);
                }
                done += sz;
            }
        }
        addr += n; b += n; len -= n;
    }
    return MEMTX_OK;
}
MemTxResult address_space_read(AddressSpace *as, hwaddr addr, MemTxAttrs attrs, void *buf, hwaddr len)
{
    return address_space_rw(as, addr, attrs, buf, len, false);
}
MemTxResult address_space_write(AddressSpace *as, hwaddr addr, MemTxAttrs attrs, const void *buf, hwaddr len)
{
    return address_space_rw(as, addr, attrs, (void *)buf, len, true);
}
MemTxResult address_space_write_rom(AddressSpace *as, hwaddr addr, MemTxAttrs attrs, const void *buf, hwaddr len)
{
    const uint8_t *b = buf;
    while (len) {
        hwaddr n = 0x1000 - (addr & 0xfff);
        uint8_t *h = shim_pmap_r[(uint32_t)addr >> 12];
        if (n > len) n = len;
        if (h) memcpy(h + (addr & 0xfff), b, n);
        else address_space_write(as, addr, attrs, b, n);
        addr += n; b += n; len -= n;
    }
    return MEMTX_OK;
}
uint32_t address_space_ldl_le(AddressSpace *as, hwaddr addr, MemTxAttrs attrs, MemTxResult *result)
{
    uint32_t v = 0;
    MemTxResult r = address_space_read(as, addr, attrs, &v, 4);
    if (result) *result = r;
    return v;
}
void address_space_stl_le(AddressSpace *as, hwaddr addr, uint32_t val, MemTxAttrs attrs, MemTxResult *result)
{
    MemTxResult r = address_space_write(as, addr, attrs, &val, 4);
    if (result) *result = r;
}
void cpu_physical_memory_read(hwaddr addr, void *buf, hwaddr len) { address_space_read(&address_space_memory, addr, MEMTXATTRS_UNSPECIFIED, buf, len); }
void cpu_physical_memory_write(hwaddr addr, const void *buf, hwaddr len) { address_space_write(&address_space_memory, addr, MEMTXATTRS_UNSPECIFIED, buf, len); }

MemoryRegionSection memory_region_find(MemoryRegion *mr, hwaddr addr, uint64_t size)
{
    MemoryRegionSection s = { 0 };
    FlatRange *f;
    (void)size;
    if (mr != &system_memory) {
        s.mr = mr; s.offset_within_region = addr; s.size = size;
        return s;
    }
    f = flat_find(addr);
    if (f) {
        s.mr = f->mr;
        s.offset_within_region = f->offset + (addr - f->start);
        s.offset_within_address_space = addr;
        s.size = MIN(size, f->end - addr);
    }
    return s;
}

/* debug: print the flat view */
void shim_memory_dump(FILE *fp)
{
    if (dirty_layout) shim_memory_commit();
    for (int i = 0; i < n_flat; i++)
        fprintf(fp, "%08" PRIx64 "-%08" PRIx64 " %s+%" PRIx64 "%s\n", flat[i].start, flat[i].end - 1, flat[i].mr->name,
                flat[i].offset, flat[i].mr->ram ? (flat[i].mr->ops ? " romd" : " ram") : "");
}
