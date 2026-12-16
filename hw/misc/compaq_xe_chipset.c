/*
 * Compaq Deskpro XE 466 system board chipset (proprietary ASIC)
 *
 * Register semantics are reconstructed from the 10/31/94 system ROM
 * (see bios-remake/docs/chipset-analysis.md) and measurements on real
 * hardware. Registers without known semantics behave as plain storage;
 * every access is traced so the ROM's expectations can be followed with
 * -trace 'compaq_xe_*'.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "hw/misc/compaq_xe_chipset.h"
#include "qapi/error.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/qdev-properties-system.h"
#include "qemu/timer.h"
#include "qemu/error-report.h"
#include "system/block-backend.h"
#include "migration/vmstate.h"
#include "trace.h"

/* Paged register file: bank select at 0x820, data at 0x800 + (reg % 4) */

static unsigned paged_index(CompaqXeChipsetState *s, hwaddr offset)
{
    return ((s->bank * 4) + offset) % COMPAQ_XE_PAGED_REGS;
}

static uint64_t paged_data_read(void *opaque, hwaddr offset, unsigned size)
{
    CompaqXeChipsetState *s = opaque;
    unsigned reg = paged_index(s, offset);

    trace_compaq_xe_paged_read(reg, s->paged[reg]);
    return s->paged[reg];
}

static void paged_data_write(void *opaque, hwaddr offset, uint64_t value,
                             unsigned size)
{
    CompaqXeChipsetState *s = opaque;
    unsigned reg = paged_index(s, offset);

    trace_compaq_xe_paged_write(reg, value);
    s->paged[reg] = value;
}

static uint64_t paged_bank_read(void *opaque, hwaddr offset, unsigned size)
{
    CompaqXeChipsetState *s = opaque;

    return s->bank;
}

static void paged_bank_write(void *opaque, hwaddr offset, uint64_t value,
                             unsigned size)
{
    CompaqXeChipsetState *s = opaque;

    s->bank = value;
}

static void update_video_rom(CompaqXeChipsetState *s)
{
    uint8_t ctl = s->board[COMPAQ_XE_REG_VIDEO_CTL - COMPAQ_XE_BOARD_BASE];

    memory_region_set_enabled(&s->video_rom, ctl & COMPAQ_XE_VIDEO_ROM_MAP);
}

/* Memory controller address translation programming */

static uint16_t memctl_latch(CompaqXeChipsetState *s)
{
    unsigned data = COMPAQ_XE_REG_MEMCTL_DATA - COMPAQ_XE_BOARD_BASE;

    return s->board[data] | (s->board[data + 1] << 8);
}

static void update_memctl(CompaqXeChipsetState *s)
{
    uint8_t ctl = s->board[COMPAQ_XE_REG_MEMCTL_CTL - COMPAQ_XE_BOARD_BASE];
    bool program = ctl & COMPAQ_XE_MEMCTL_PROGRAM;

    memory_region_transaction_begin();
    memory_region_set_enabled(&s->memctl_latch_low, program);
    memory_region_set_enabled(&s->memctl_latch_high, program);
    memory_region_transaction_commit();
}

static void memctl_program(CompaqXeChipsetState *s, hwaddr addr)
{
    unsigned block = addr >> COMPAQ_XE_MEMCTL_BLOCK_BITS;
    uint16_t entry = memctl_latch(s);

    trace_compaq_xe_memctl_program(addr, block, entry);
    s->memctl_map[block] = entry;
}

/*
 * Only writes latch an entry; reads in program mode reach the DRAM as usual
 * (the CPU keeps fetching instructions). The holes A0000-EFFFF read as ~0.
 */
static uint64_t memctl_latch_read(CompaqXeChipsetState *s, hwaddr addr,
                                  unsigned size)
{
    if (!s->ram || (addr >= 0xA0000 && addr < 0x100000) ||
        addr + size > memory_region_size(s->ram)) {
        return ~0ULL;
    }
    return ldn_le_p((uint8_t *)memory_region_get_ram_ptr(s->ram) + addr, size);
}

static uint64_t memctl_latch_low_read(void *opaque, hwaddr offset,
                                      unsigned size)
{
    return memctl_latch_read(opaque, offset, size);
}

static uint64_t memctl_latch_high_read(void *opaque, hwaddr offset,
                                       unsigned size)
{
    return memctl_latch_read(opaque, 0x100000 + offset, size);
}

static void memctl_latch_low_write(void *opaque, hwaddr offset,
                                   uint64_t value, unsigned size)
{
    memctl_program(opaque, offset);
}

static void memctl_latch_high_write(void *opaque, hwaddr offset,
                                    uint64_t value, unsigned size)
{
    memctl_program(opaque, 0x100000 + offset);
}

static const MemoryRegionOps memctl_latch_low_ops = {
    .read = memctl_latch_low_read,
    .write = memctl_latch_low_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
};

static const MemoryRegionOps memctl_latch_high_ops = {
    .read = memctl_latch_high_read,
    .write = memctl_latch_high_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
};

/* System board registers 0xC40-0xC7F and EISA slot 0 space 0xC80-0xCFF */

static uint64_t board_read(void *opaque, hwaddr offset, unsigned size)
{
    CompaqXeChipsetState *s = opaque;

    trace_compaq_xe_board_read(COMPAQ_XE_BOARD_BASE + offset,
                               s->board[offset]);
    return s->board[offset];
}

static void board_write(void *opaque, hwaddr offset, uint64_t value,
                        unsigned size)
{
    CompaqXeChipsetState *s = opaque;

    trace_compaq_xe_board_write(COMPAQ_XE_BOARD_BASE + offset, value);
    s->board[offset] = value;

    switch (COMPAQ_XE_BOARD_BASE + offset) {
    case COMPAQ_XE_REG_VIDEO_CTL:
        update_video_rom(s);
        break;
    case COMPAQ_XE_REG_MEMCTL_CTL:
        update_memctl(s);
        break;
    }
}

/* Battery-backed CMOS and paged registers */

static void nvram_snapshot(CompaqXeChipsetState *s, uint8_t *buf)
{
    int i;

    for (i = 0; i < COMPAQ_XE_NVRAM_CMOS_SIZE; i++) {
        buf[COMPAQ_XE_NVRAM_CMOS + i] =
            mc146818rtc_get_cmos_data(s->rtc, i);
    }
    memcpy(buf + COMPAQ_XE_NVRAM_PAGED, s->paged, COMPAQ_XE_PAGED_REGS);
}

static void nvram_sync(void *opaque)
{
    CompaqXeChipsetState *s = opaque;
    uint8_t now[COMPAQ_XE_NVRAM_SIZE];

    nvram_snapshot(s, now);
    /* the clock registers change every second and are not restored */
    memcpy(now, s->nvram_saved, COMPAQ_XE_NVRAM_CMOS_FIRST);

    if (memcmp(now, s->nvram_saved, sizeof(now))) {
        if (blk_pwrite(s->blk, 0, sizeof(now), now, 0) < 0) {
            error_report("compaq-xe-chipset: failed to write NVRAM image");
        } else {
            memcpy(s->nvram_saved, now, sizeof(now));
        }
    }
    timer_mod(s->nvram_timer, qemu_clock_get_ms(QEMU_CLOCK_REALTIME) +
              COMPAQ_XE_NVRAM_SYNC_MS);
}

static void nvram_load(CompaqXeChipsetState *s)
{
    int i;

    for (i = COMPAQ_XE_NVRAM_CMOS_FIRST; i < COMPAQ_XE_NVRAM_CMOS_SIZE; i++) {
        mc146818rtc_set_cmos_data(s->rtc, i,
                                  s->nvram_saved[COMPAQ_XE_NVRAM_CMOS + i]);
    }
    memcpy(s->paged, s->nvram_saved + COMPAQ_XE_NVRAM_PAGED,
           COMPAQ_XE_PAGED_REGS);
}

static bool nvram_init(CompaqXeChipsetState *s, Error **errp)
{
    if (!s->blk) {
        return true;
    }
    if (blk_getlength(s->blk) < COMPAQ_XE_NVRAM_SIZE) {
        error_setg(errp, "compaq-xe-chipset: NVRAM image must be at least "
                   "%d bytes", COMPAQ_XE_NVRAM_SIZE);
        return false;
    }
    if (!blk_supports_write_perm(s->blk)) {
        error_setg(errp, "compaq-xe-chipset: NVRAM image is read-only");
        return false;
    }
    if (blk_set_perm(s->blk, BLK_PERM_CONSISTENT_READ | BLK_PERM_WRITE,
                     BLK_PERM_ALL, errp) < 0) {
        return false;
    }
    if (blk_pread(s->blk, 0, COMPAQ_XE_NVRAM_SIZE, s->nvram_saved, 0) < 0) {
        error_setg(errp, "compaq-xe-chipset: failed to read NVRAM image");
        return false;
    }
    s->nvram_timer = timer_new_ms(QEMU_CLOCK_REALTIME, nvram_sync, s);
    return true;
}

/* Shadow RAM for E0000-FFFFF, controlled by the relocation register */

static void update_shadow(CompaqXeChipsetState *s)
{
    uint8_t reloc = s->window[COMPAQ_XE_REG_RELOC - COMPAQ_XE_WINDOW_BASE];
    bool read_rom = reloc & COMPAQ_XE_RELOC_READ_ROM;
    int i;

    memory_region_transaction_begin();
    for (i = 0; i < COMPAQ_XE_SHADOW_SEGS; i++) {
        CompaqXeShadowSeg *seg = &s->shadow[i];
        bool writable = (reloc & COMPAQ_XE_RELOC_WRITE) ||
                        (i == 0 && !(reloc & COMPAQ_XE_RELOC_E000_WP));

        if (read_rom && writable && !seg->copy.enabled) {
            /* the BIOS image is loaded at reset, so refresh the ROM view */
            memcpy(memory_region_get_ram_ptr(&seg->copy),
                   (uint8_t *)memory_region_get_ram_ptr(s->bios) +
                   seg->rom_offset, COMPAQ_XE_SHADOW_SEG_SIZE);
        }
        /*
         * Interim: on real hardware the ROM copies itself to 0x20000-0x3FFFF
         * and the memory controller (0xC60/0xC62 address translation, not
         * modelled yet) remaps that RAM to FE0000, which 0x878 relocates to
         * E0000-FFFFF. Until the translation table is emulated, fill the
         * shadow with the ROM image the first time it is mapped.
         */
        if (!read_rom && !seg->ram.enabled && !s->shadow_filled[i]) {
            memcpy(memory_region_get_ram_ptr(&seg->ram),
                   (uint8_t *)memory_region_get_ram_ptr(s->bios) +
                   seg->rom_offset, COMPAQ_XE_SHADOW_SEG_SIZE);
            s->shadow_filled[i] = true;
        }
        memory_region_set_readonly(&seg->ram, !writable);
        memory_region_set_enabled(&seg->ram, !read_rom);
        memory_region_set_enabled(&seg->copy, read_rom && writable);
    }
    memory_region_transaction_commit();
}

static uint64_t shadow_copy_read(void *opaque, hwaddr offset, unsigned size)
{
    CompaqXeShadowSeg *seg = opaque;
    uint8_t *rom = memory_region_get_ram_ptr(&seg->copy);

    return ldn_le_p(rom + offset, size);
}

static void shadow_copy_write(void *opaque, hwaddr offset, uint64_t value,
                              unsigned size)
{
    CompaqXeShadowSeg *seg = opaque;
    uint8_t *ram = memory_region_get_ram_ptr(&seg->ram);

    stn_le_p(ram + offset, size, value);
}

static const MemoryRegionOps shadow_copy_ops = {
    .read = shadow_copy_read,
    .write = shadow_copy_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
};

static bool shadow_init(CompaqXeChipsetState *s, MemoryRegion *sysmem,
                        Error **errp)
{
    uint64_t bios_size = memory_region_size(s->bios);
    int i;

    for (i = 0; i < COMPAQ_XE_SHADOW_SEGS; i++) {
        CompaqXeShadowSeg *seg = &s->shadow[i];
        seg->base = COMPAQ_XE_SHADOW_BASE + i * COMPAQ_XE_SHADOW_SEG_SIZE;
        seg->rom_offset = bios_size - 2 * COMPAQ_XE_SHADOW_SEG_SIZE +
                     i * COMPAQ_XE_SHADOW_SEG_SIZE;

        if (!memory_region_init_ram(&seg->ram, OBJECT(s),
                                    i ? "compaq-xe-shadow-f000"
                                      : "compaq-xe-shadow-e000",
                                    COMPAQ_XE_SHADOW_SEG_SIZE, errp)) {
            return false;
        }
        if (!memory_region_init_rom_device(&seg->copy, OBJECT(s),
                                           &shadow_copy_ops, seg,
                                           i ? "compaq-xe-romcopy-f000"
                                             : "compaq-xe-romcopy-e000",
                                           COMPAQ_XE_SHADOW_SEG_SIZE, errp)) {
            return false;
        }
        memory_region_add_subregion_overlap(sysmem, seg->base, &seg->ram, 3);
        memory_region_add_subregion_overlap(sysmem, seg->base, &seg->copy, 3);
    }
    return true;
}

/* Memory/DMA window control 0x878-0x87B */

static uint64_t window_read(void *opaque, hwaddr offset, unsigned size)
{
    CompaqXeChipsetState *s = opaque;

    trace_compaq_xe_board_read(COMPAQ_XE_WINDOW_BASE + offset,
                               s->window[offset]);
    return s->window[offset];
}

static void window_write(void *opaque, hwaddr offset, uint64_t value,
                         unsigned size)
{
    CompaqXeChipsetState *s = opaque;

    trace_compaq_xe_board_write(COMPAQ_XE_WINDOW_BASE + offset, value);
    s->window[offset] = value;

    if (COMPAQ_XE_WINDOW_BASE + offset == COMPAQ_XE_REG_RELOC) {
        update_shadow(s);
    }
}

/* POST checkpoint ports 0x84/0x85 */

static uint64_t post_read(void *opaque, hwaddr offset, unsigned size)
{
    CompaqXeChipsetState *s = opaque;

    return s->post[offset];
}

static void post_write(void *opaque, hwaddr offset, uint64_t value,
                       unsigned size)
{
    CompaqXeChipsetState *s = opaque;

    trace_compaq_xe_post_code(COMPAQ_XE_POST_BASE + offset, value);
    s->post[offset] = value;
}

#define BYTE_IO_OPS(name)                                   \
    static const MemoryRegionOps name##_ops = {             \
        .read = name##_read,                                \
        .write = name##_write,                              \
        .endianness = DEVICE_LITTLE_ENDIAN,                 \
        .valid = { .min_access_size = 1, .max_access_size = 4 }, \
        .impl = { .min_access_size = 1, .max_access_size = 1 }, \
    }

BYTE_IO_OPS(paged_data);
BYTE_IO_OPS(paged_bank);
BYTE_IO_OPS(board);
BYTE_IO_OPS(window);
BYTE_IO_OPS(post);

static void compaq_xe_chipset_reset(DeviceState *dev)
{
    CompaqXeChipsetState *s = COMPAQ_XE_CHIPSET(dev);

    s->bank = 0;
    memset(s->board, 0, sizeof(s->board));
    memset(s->window, 0, sizeof(s->window));
    s->window[COMPAQ_XE_REG_RELOC - COMPAQ_XE_WINDOW_BASE] =
        COMPAQ_XE_RELOC_READ_ROM | COMPAQ_XE_RELOC_E000_WP;
    memset(s->post, 0, sizeof(s->post));
    memset(s->shadow_filled, 0, sizeof(s->shadow_filled));
    /* battery-backed: restore only at power-on, not on CPU/system resets */
    if (s->blk && !s->nvram_loaded) {
        nvram_load(s);
        s->nvram_loaded = true;
        timer_mod(s->nvram_timer, qemu_clock_get_ms(QEMU_CLOCK_REALTIME) +
                  COMPAQ_XE_NVRAM_SYNC_MS);
    }
    update_video_rom(s);
    update_shadow(s);
    update_memctl(s);
}

static void compaq_xe_chipset_realize(DeviceState *dev, Error **errp)
{
    CompaqXeChipsetState *s = COMPAQ_XE_CHIPSET(dev);
    ISADevice *isa = ISA_DEVICE(dev);
    Object *obj = OBJECT(dev);

    memory_region_init_io(&s->paged_data_io, obj, &paged_data_ops, s,
                          "compaq-xe-paged-data", 4);
    memory_region_init_io(&s->paged_bank_io, obj, &paged_bank_ops, s,
                          "compaq-xe-paged-bank", 1);
    memory_region_init_io(&s->board_io, obj, &board_ops, s,
                          "compaq-xe-board", COMPAQ_XE_BOARD_SIZE);
    memory_region_init_io(&s->window_io, obj, &window_ops, s,
                          "compaq-xe-window", COMPAQ_XE_WINDOW_SIZE);
    memory_region_init_io(&s->post_io, obj, &post_ops, s,
                          "compaq-xe-post", COMPAQ_XE_POST_SIZE);

    isa_register_ioport(isa, &s->paged_data_io, 0x800);
    isa_register_ioport(isa, &s->paged_bank_io, 0x820);
    isa_register_ioport(isa, &s->board_io, COMPAQ_XE_BOARD_BASE);
    isa_register_ioport(isa, &s->window_io, COMPAQ_XE_WINDOW_BASE);
    isa_register_ioport(isa, &s->post_io, COMPAQ_XE_POST_BASE);

    if (!s->bios || !s->rtc) {
        error_setg(errp, "compaq-xe-chipset: 'bios' and 'rtc' links required");
        return;
    }
    if (!nvram_init(s, errp)) {
        return;
    }
    memory_region_init_alias(&s->video_rom, obj, "compaq-xe-video-rom",
                             s->bios, 0, COMPAQ_XE_VIDEO_ROM_SIZE);
    memory_region_set_enabled(&s->video_rom, false);
    memory_region_add_subregion_overlap(isa_address_space(isa),
                                        COMPAQ_XE_VIDEO_ROM_BASE,
                                        &s->video_rom, 2);

    /* F0000-FFFFF stays mapped: the programming code runs from there */
    memory_region_init_io(&s->memctl_latch_low, obj, &memctl_latch_low_ops,
                          s, "compaq-xe-memctl-latch-low", 0xF0000);
    memory_region_init_io(&s->memctl_latch_high, obj, &memctl_latch_high_ops,
                          s, "compaq-xe-memctl-latch-high",
                          COMPAQ_XE_MEMCTL_LIMIT - 0x100000);
    memory_region_add_subregion_overlap(isa_address_space(isa), 0,
                                        &s->memctl_latch_low, 10);
    memory_region_add_subregion_overlap(isa_address_space(isa), 0x100000,
                                        &s->memctl_latch_high, 10);

    if (!shadow_init(s, isa_address_space(isa), errp)) {
        return;
    }
    update_shadow(s);

    /* paged registers are battery-backed; keep contents across resets */
    memset(s->paged, 0, sizeof(s->paged));
}

static int compaq_xe_chipset_post_load(void *opaque, int version_id)
{
    update_video_rom(opaque);
    update_shadow(opaque);
    return 0;
}

static const VMStateDescription vmstate_compaq_xe_chipset = {
    .name = TYPE_COMPAQ_XE_CHIPSET,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT8(bank, CompaqXeChipsetState),
        VMSTATE_UINT8_ARRAY(paged, CompaqXeChipsetState,
                            COMPAQ_XE_PAGED_REGS),
        VMSTATE_UINT8_ARRAY(board, CompaqXeChipsetState,
                            COMPAQ_XE_BOARD_SIZE),
        VMSTATE_UINT8_ARRAY(window, CompaqXeChipsetState,
                            COMPAQ_XE_WINDOW_SIZE),
        VMSTATE_UINT8_ARRAY(post, CompaqXeChipsetState, COMPAQ_XE_POST_SIZE),
        VMSTATE_UINT16_ARRAY(memctl_map, CompaqXeChipsetState,
                             COMPAQ_XE_MEMCTL_ENTRIES),
        VMSTATE_END_OF_LIST()
    },
    .post_load = compaq_xe_chipset_post_load,
};

static const Property compaq_xe_chipset_properties[] = {
    DEFINE_PROP_LINK("ram", CompaqXeChipsetState, ram, TYPE_MEMORY_REGION,
                     MemoryRegion *),
    DEFINE_PROP_LINK("bios", CompaqXeChipsetState, bios, TYPE_MEMORY_REGION,
                     MemoryRegion *),
    DEFINE_PROP_LINK("rtc", CompaqXeChipsetState, rtc, TYPE_MC146818_RTC,
                     MC146818RtcState *),
    DEFINE_PROP_DRIVE("drive", CompaqXeChipsetState, blk),
};

static void compaq_xe_chipset_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->realize = compaq_xe_chipset_realize;
    device_class_set_legacy_reset(dc, compaq_xe_chipset_reset);
    dc->vmsd = &vmstate_compaq_xe_chipset;
    device_class_set_props(dc, compaq_xe_chipset_properties);
    dc->desc = "Compaq Deskpro XE system board chipset";
    dc->user_creatable = false;
    set_bit(DEVICE_CATEGORY_MISC, dc->categories);
}

static const TypeInfo compaq_xe_chipset_info = {
    .name          = TYPE_COMPAQ_XE_CHIPSET,
    .parent        = TYPE_ISA_DEVICE,
    .instance_size = sizeof(CompaqXeChipsetState),
    .class_init    = compaq_xe_chipset_class_init,
};

static void compaq_xe_chipset_register_types(void)
{
    type_register_static(&compaq_xe_chipset_info);
}

type_init(compaq_xe_chipset_register_types)
