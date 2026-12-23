/*
 * Compaq QVision on-board VGA (Compaq Deskpro XE)
 *
 * Standard VGA core plus Compaq's extended graphics controller registers
 * (index >= 0x09, unlocked through GR0F). The video BIOS lives in the
 * system ROM (E000 segment), so unlike isa-vga no option ROM is loaded:
 * an option ROM at C000 makes the system ROM disable the on-board VGA.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "hw/isa/isa.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/irq.h"
#include "hw/display/compaq_qvision.h"
#include "migration/vmstate.h"
#include "ui/console.h"
#include "vga_int.h"
#include "vga_regs.h"
#include "trace.h"

#define QVISION_VGA_BASE    0x3B0
#define QVISION_VGA_SIZE    0x30
#define QVISION_GR_STD_REGS 9
#define QVISION_AR_ENABLE   0x20
#define QVISION_IS0_SENSE   0x10
/* 6-bit DAC level the sense comparator trips at on a terminated output */
#define QVISION_SENSE_LEVEL 0x20

OBJECT_DECLARE_SIMPLE_TYPE(CompaqQVisionState, COMPAQ_QVISION)

struct CompaqQVisionState {
    ISADevice parent_obj;

    VGACommonState vga;
    MemoryRegion io;
    uint8_t gr_index;
    uint8_t gr_ext[256];
    bool blank;         /* QuickBlank, from the keyboard controller */
};

/*
 * How the blanking reaches the video output is not known; here it acts like
 * the attribute controller's palette enable bit.
 */
static uint8_t qvision_blank_begin(VGACommonState *vga)
{
    CompaqQVisionState *s = container_of(vga, CompaqQVisionState, vga);
    uint8_t ar_index = vga->ar_index;

    if (s->blank) {
        vga->ar_index &= ~QVISION_AR_ENABLE;
    }
    return ar_index;
}

static bool qvision_gfx_update(void *opaque)
{
    VGACommonState *vga = opaque;
    uint8_t ar_index = qvision_blank_begin(vga);
    bool done = vga->hw_ops->gfx_update(vga);

    vga->ar_index = ar_index;
    return done;
}

static void qvision_text_update(void *opaque, uint32_t *chardata)
{
    VGACommonState *vga = opaque;
    uint8_t ar_index = qvision_blank_begin(vga);

    vga->hw_ops->text_update(vga, chardata);
    vga->ar_index = ar_index;
}

static void qvision_invalidate(void *opaque)
{
    VGACommonState *vga = opaque;

    vga->hw_ops->invalidate(vga);
}

static const GraphicHwOps qvision_hw_ops = {
    .invalidate = qvision_invalidate,
    .gfx_update = qvision_gfx_update,
    .text_update = qvision_text_update,
};

static void qvision_set_blank(void *opaque, int n, int level)
{
    CompaqQVisionState *s = opaque;

    s->blank = level;
}

static bool qvision_gr_is_ext(CompaqQVisionState *s)
{
    return s->gr_index >= QVISION_GR_STD_REGS;
}

/*
 * Input status 0 bit 4 (switch sense) with a colour monitor attached: set
 * while every output of the colour being shown (DAC entry 0 during the
 * BIOS test) stays below the comparator level. The video POST
 * (detect_monitor, E000:74A3) loads 05h, 0Fh, 12h and 32h per channel and
 * expects set, set, set, clear for a terminated channel; QEMU's 0 made it
 * report a monochrome monitor (INT 10h AX=1A00h: BL=07h).
 */
static uint8_t qvision_monitor_sense(CompaqQVisionState *s)
{
    int i;

    for (i = 0; i < 3; i++) {
        if (s->vga.palette[i] >= QVISION_SENSE_LEVEL) {
            return 0;
        }
    }
    return QVISION_IS0_SENSE;
}

static uint64_t qvision_io_read(void *opaque, hwaddr offset, unsigned size)
{
    CompaqQVisionState *s = opaque;
    uint32_t port = QVISION_VGA_BASE + offset;

    switch (port) {
    case VGA_GFX_I:
        return s->gr_index;
    case VGA_GFX_D:
        if (qvision_gr_is_ext(s)) {
            trace_compaq_qvision_gr_read(s->gr_index, s->gr_ext[s->gr_index]);
            return s->gr_ext[s->gr_index];
        }
        break;
    case VGA_MIS_W:     /* read: input status 0 */
        return (vga_ioport_read(&s->vga, port) & ~QVISION_IS0_SENSE) |
               qvision_monitor_sense(s);
    }
    return vga_ioport_read(&s->vga, port);
}

static void qvision_io_write(void *opaque, hwaddr offset, uint64_t value,
                             unsigned size)
{
    CompaqQVisionState *s = opaque;
    uint32_t port = QVISION_VGA_BASE + offset;

    switch (port) {
    case VGA_GFX_I:
        s->gr_index = value;
        break;
    case VGA_GFX_D:
        if (qvision_gr_is_ext(s)) {
            trace_compaq_qvision_gr_write(s->gr_index, value);
            s->gr_ext[s->gr_index] = value;
            return;
        }
        break;
    }
    vga_ioport_write(&s->vga, port, value);
}

static const MemoryRegionOps qvision_io_ops = {
    .read = qvision_io_read,
    .write = qvision_io_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 2 },
    .impl = { .min_access_size = 1, .max_access_size = 1 },
};

static void qvision_reset(DeviceState *dev)
{
    CompaqQVisionState *s = COMPAQ_QVISION(dev);

    vga_common_reset(&s->vga);
    s->gr_index = 0;
    memset(s->gr_ext, 0, sizeof(s->gr_ext));
}

static void qvision_realize(DeviceState *dev, Error **errp)
{
    CompaqQVisionState *s = COMPAQ_QVISION(dev);
    ISADevice *isa = ISA_DEVICE(dev);
    VGACommonState *vga = &s->vga;
    const MemoryRegionPortio *vga_ports, *vbe_ports;
    MemoryRegion *vga_mem;

    if (!vga_common_init(vga, OBJECT(dev), errp)) {
        return;
    }
    vga->legacy_address_space = isa_address_space(isa);

    /* only the A0000 window is used; port I/O goes through qvision_io_ops */
    vga_mem = vga_init_io(vga, OBJECT(dev), &vga_ports, &vbe_ports);
    memory_region_add_subregion_overlap(isa_address_space(isa), 0xa0000,
                                        vga_mem, 1);
    memory_region_set_coalescing(vga_mem);

    memory_region_init_io(&s->io, OBJECT(dev), &qvision_io_ops, s,
                          "compaq-qvision", QVISION_VGA_SIZE);
    isa_register_ioport(isa, &s->io, QVISION_VGA_BASE);

    vga->con = qemu_graphic_console_create(dev, 0, &qvision_hw_ops, vga);
    qdev_init_gpio_in_named(dev, qvision_set_blank, "blank", 1);
}

static const VMStateDescription vmstate_qvision = {
    .name = TYPE_COMPAQ_QVISION,
    .version_id = 2,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_STRUCT(vga, CompaqQVisionState, 0, vmstate_vga_common,
                       VGACommonState),
        VMSTATE_UINT8(gr_index, CompaqQVisionState),
        VMSTATE_UINT8_ARRAY(gr_ext, CompaqQVisionState, 256),
        VMSTATE_BOOL_V(blank, CompaqQVisionState, 2),
        VMSTATE_END_OF_LIST()
    }
};

static const Property qvision_properties[] = {
    DEFINE_PROP_UINT32("vgamem_mb", CompaqQVisionState, vga.vram_size_mb, 1),
};

static void qvision_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->realize = qvision_realize;
    device_class_set_legacy_reset(dc, qvision_reset);
    dc->vmsd = &vmstate_qvision;
    dc->desc = "Compaq QVision on-board VGA";
    device_class_set_props(dc, qvision_properties);
    set_bit(DEVICE_CATEGORY_DISPLAY, dc->categories);
}

static const TypeInfo qvision_info = {
    .name          = TYPE_COMPAQ_QVISION,
    .parent        = TYPE_ISA_DEVICE,
    .instance_size = sizeof(CompaqQVisionState),
    .class_init    = qvision_class_init,
};

static void qvision_register_types(void)
{
    type_register_static(&qvision_info);
}

type_init(qvision_register_types)
