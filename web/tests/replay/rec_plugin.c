/* SPDX-License-Identifier: GPL-2.0-or-later */
/* QEMU plugin for web/tests/replay: writes the PC of every executed instruction (one word, bit 0 clear) and every
 * I/O load (three words: 1 | size_shift << 1, physical address, value) to $REC_OUT; exits QEMU after $REC_LIMIT
 * instructions. Build: gcc -O2 -shared -fPIC -I QEMU/include/plugins $(pkg-config --cflags glib-2.0) */
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <glib.h>
#include <qemu-plugin.h>
QEMU_PLUGIN_EXPORT int qemu_plugin_version = QEMU_PLUGIN_VERSION;
static FILE *out; static uint64_t n, limit = 20000000;
static void put(uint32_t w) { fwrite(&w, 4, 1, out); }
static int io_only;      /* $REC_IO_ONLY: no PCs; loads and stores (bit 3 = store) */
static void exec_cb(unsigned int vcpu, void *ud)
{
    if (!io_only) put((uint32_t)(uintptr_t)ud);
    if (++n >= limit) { fflush(out); fclose(out); fprintf(stderr, "recorder: %" PRIu64 " insns\n", n); _exit(0); }
}
static void mem_cb(unsigned int vcpu, qemu_plugin_meminfo_t info, uint64_t va, void *ud)
{
    struct qemu_plugin_hwaddr *hw = qemu_plugin_get_hwaddr(info, va);
    qemu_plugin_mem_value v;
    uint32_t val;
    uint32_t pa;
    if (!hw) return;
    pa = (uint32_t)qemu_plugin_hwaddr_phys_addr(hw);
    /* qemu_plugin_hwaddr_is_io() reports 0 for this machine's I/O under -icount: decide by address.
     * Not recorded: flash window, RAM, and the CPG (plain RAM in the machine too). */
    if ((pa >= 0x18000000u && pa < 0x1c000000u) || (pa >= 0x20000000u && pa < 0x20a00000u)
        || (pa >= 0xfcfe0000u && pa < 0xfcfe0500u) || (pa >= 0xfcff1800u && pa < 0xfcff1820u))
        return;
    v = qemu_plugin_mem_get_value(info);
    switch (v.type) {
    case QEMU_PLUGIN_MEM_VALUE_U8: val = v.data.u8; break;
    case QEMU_PLUGIN_MEM_VALUE_U16: val = v.data.u16; break;
    case QEMU_PLUGIN_MEM_VALUE_U32: val = v.data.u32; break;
    default: val = (uint32_t)v.data.u64; break;
    }
    put(1 | (qemu_plugin_mem_size_shift(info) << 1) | (qemu_plugin_mem_is_store(info) ? 8 : 0));
    put(pa);
    put(val);
}
static void tb_trans(struct qemu_plugin_tb *tb, void *ud)
{
    size_t i, k = qemu_plugin_tb_n_insns(tb);
    for (i = 0; i < k; i++) {
        struct qemu_plugin_insn *in = qemu_plugin_tb_get_insn(tb, i);
        qemu_plugin_register_vcpu_insn_exec_cb(in, exec_cb, QEMU_PLUGIN_CB_NO_REGS, (void *)(uintptr_t)qemu_plugin_insn_vaddr(in));
        qemu_plugin_register_vcpu_mem_cb(in, mem_cb, QEMU_PLUGIN_CB_NO_REGS, io_only ? QEMU_PLUGIN_MEM_RW : QEMU_PLUGIN_MEM_R, NULL);
    }
}
QEMU_PLUGIN_EXPORT int qemu_plugin_install(qemu_plugin_id_t id, const qemu_info_t *info, int argc, char **argv)
{
    const char *f = getenv("REC_OUT") ? getenv("REC_OUT") : "rec.bin";
    if (getenv("REC_LIMIT")) limit = strtoull(getenv("REC_LIMIT"), NULL, 0);
    io_only = getenv("REC_IO_ONLY") != NULL;
    out = fopen(f, "wb");
    setvbuf(out, NULL, _IOFBF, 1 << 22);
    qemu_plugin_register_vcpu_tb_trans_cb(id, tb_trans, NULL);
    return 0;
}
