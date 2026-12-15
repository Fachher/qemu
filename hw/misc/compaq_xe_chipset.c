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

    if (COMPAQ_XE_BOARD_BASE + offset == COMPAQ_XE_REG_VIDEO_CTL) {
        update_video_rom(s);
    }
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
    memset(s->post, 0, sizeof(s->post));
    update_video_rom(s);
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

    if (!s->bios) {
        error_setg(errp, "compaq-xe-chipset: 'bios' link not set");
        return;
    }
    memory_region_init_alias(&s->video_rom, obj, "compaq-xe-video-rom",
                             s->bios, 0, COMPAQ_XE_VIDEO_ROM_SIZE);
    memory_region_set_enabled(&s->video_rom, false);
    memory_region_add_subregion_overlap(isa_address_space(isa),
                                        COMPAQ_XE_VIDEO_ROM_BASE,
                                        &s->video_rom, 2);

    /* paged registers are battery-backed; keep contents across resets */
    memset(s->paged, 0, sizeof(s->paged));
}

static int compaq_xe_chipset_post_load(void *opaque, int version_id)
{
    update_video_rom(opaque);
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
        VMSTATE_END_OF_LIST()
    },
    .post_load = compaq_xe_chipset_post_load,
};

static const Property compaq_xe_chipset_properties[] = {
    DEFINE_PROP_LINK("bios", CompaqXeChipsetState, bios, TYPE_MEMORY_REGION,
                     MemoryRegion *),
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
