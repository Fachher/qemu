/*
 * Tseng Labs ET4000/W32 ISA graphics card
 *
 * Standard VGA core plus the extensions the video BIOS and the drivers use
 * for the packed 256 colour modes: memory banks, extended CRTC, sequencer
 * and attribute registers. The accelerator, the CRTCB/sprite and the
 * HiColor modes are not modelled. The card needs its own video BIOS
 * (romfile=).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/datadir.h"
#include "qapi/error.h"
#include "hw/isa/isa.h"
#include "hw/core/loader.h"
#include "hw/core/qdev-properties.h"
#include "migration/vmstate.h"
#include "ui/console.h"
#include "vga_int.h"
#include "vga_regs.h"
#include "trace.h"
#include "qom/object.h"

#define TYPE_ET4000 "et4000-w32"
OBJECT_DECLARE_SIMPLE_TYPE(ET4000State, ET4000)

#define ET4000_ROM_BASE     0xC0000
#define ET4000_ROM_SIZE     0x8000
#define ET4000_WINDOW_SIZE  0x10000

#define ET4000_IO_BASE      0x3B0
#define ET4000_IO_SIZE      0x30
#define ET4000_SEG_EXT      0x3CB   /* bits 1-0 write bank, 5-4 read bank */
#define ET4000_SEG          0x3CD   /* bits 3-0 write bank, 7-4 read bank */
#define ET4000_CRTCB_BASE   0x217A
#define ET4000_CRTCB_ID     0xEC    /* bits 7-4: chip, 0 = W32 */

#define ET4000_SEQ_EXT      6       /* first extended register */
#define ET4000_AR_MISC      0x16
#define ET4000_CR_START     0x33
#define ET4000_CR_OVERFLOW  0x35
#define ET4000_CR_HOVERFLOW 0x3F

struct ET4000State {
    ISADevice parent_obj;

    VGACommonState vga;
    MemoryRegion io;
    MemoryRegion crtcb_io;
    MemoryRegion rom;
    MemoryRegion window;
    char *romfile;
    void (*vga_get_resolution)(VGACommonState *vga, int *width, int *height);
    void (*vga_get_params)(VGACommonState *vga, VGADisplayParams *params);
    uint8_t seg;
    uint8_t seg_ext;
    uint8_t seq_index;
    uint8_t seq_ext[256];
    uint8_t ar_misc;
    uint8_t crtcb_index;
    uint8_t crtcb[256];
};

static bool et4000_packed(ET4000State *s)
{
    return (s->vga.sr[VGA_SEQ_MEMORY_MODE] & VGA_SR04_CHN_4M) &&
           !(s->vga.ar[VGA_ATC_MODE] & 0x40);
}

/* Read and write bank can differ on the card; here the write bank counts. */
static void et4000_update_window(ET4000State *s)
{
    hwaddr offset = ((s->seg_ext & 3) << 4 | (s->seg & 0xf)) *
                    ET4000_WINDOW_SIZE;
    bool a0000 = ((s->vga.gr[VGA_GFX_MISC] >> 2) & 3) == 1;

    memory_region_transaction_begin();
    memory_region_set_alias_offset(&s->window,
                                   offset & (s->vga.vram_size - 1));
    memory_region_set_enabled(&s->window, a0000 &&
        (s->vga.sr[VGA_SEQ_MEMORY_MODE] & VGA_SR04_CHN_4M) &&
        (s->vga.sr[VGA_SEQ_PLANE_WRITE] & 0xf) == 0xf);
    memory_region_transaction_commit();
}

static int et4000_get_bpp(VGACommonState *vga)
{
    return et4000_packed(container_of(vga, ET4000State, vga)) ? 8 : 0;
}

static void et4000_get_resolution(VGACommonState *vga, int *width, int *height)
{
    ET4000State *s = container_of(vga, ET4000State, vga);

    s->vga_get_resolution(vga, width, height);
    if (vga->cr[ET4000_CR_OVERFLOW] & 0x04) {
        *height += 0x400;
    }
    if (vga->cr[ET4000_CR_OVERFLOW] & 0x80) {
        *height *= 2;       /* interlaced */
    }
}

static void et4000_get_params(VGACommonState *vga, VGADisplayParams *params)
{
    ET4000State *s = container_of(vga, ET4000State, vga);

    s->vga_get_params(vga, params);
    params->line_offset |= (vga->cr[ET4000_CR_HOVERFLOW] & 0x80) << 4;
    params->start_addr |= (vga->cr[ET4000_CR_START] & 0x0f) << 16;
    params->line_compare |= (vga->cr[ET4000_CR_OVERFLOW] & 0x10) << 6;
}

static uint64_t et4000_io_read(void *opaque, hwaddr offset, unsigned size)
{
    ET4000State *s = opaque;
    uint32_t port = ET4000_IO_BASE + offset;
    uint8_t val;

    switch (port) {
    case ET4000_SEG:
        val = s->seg;
        break;
    case ET4000_SEG_EXT:
        val = s->seg_ext;
        break;
    case VGA_SEQ_I:
        val = s->seq_index;
        break;
    case VGA_SEQ_D:
        if (s->seq_index >= ET4000_SEQ_EXT) {
            val = s->seq_ext[s->seq_index];
            break;
        }
        val = vga_ioport_read(&s->vga, port);
        break;
    case VGA_ATT_R:
        if ((s->vga.ar_index & 0x1f) == ET4000_AR_MISC) {
            val = s->ar_misc;
            break;
        }
        /* fall through */
    default:
        val = vga_ioport_read(&s->vga, port);
        break;
    }
    return val;
}

static void et4000_io_write(void *opaque, hwaddr offset, uint64_t value,
                            unsigned size)
{
    ET4000State *s = opaque;
    uint32_t port = ET4000_IO_BASE + offset;

    trace_et4000_write(port, value);
    switch (port) {
    case ET4000_SEG:
        s->seg = value;
        break;
    case ET4000_SEG_EXT:
        s->seg_ext = value;
        break;
    case VGA_SEQ_I:
        s->seq_index = value;
        vga_ioport_write(&s->vga, port, value);
        break;
    case VGA_SEQ_D:
        if (s->seq_index >= ET4000_SEQ_EXT) {
            s->seq_ext[s->seq_index] = value;
            return;
        }
        vga_ioport_write(&s->vga, port, value);
        break;
    case VGA_ATT_W:
        if (s->vga.ar_flip_flop &&
            (s->vga.ar_index & 0x1f) == ET4000_AR_MISC) {
            s->ar_misc = value;
        }
        /* fall through */
    default:
        vga_ioport_write(&s->vga, port, value);
        break;
    }
    et4000_update_window(s);
}

static const MemoryRegionOps et4000_io_ops = {
    .read = et4000_io_read,
    .write = et4000_io_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 2 },
    .impl = { .min_access_size = 1, .max_access_size = 1 },
};

static uint64_t et4000_crtcb_read(void *opaque, hwaddr offset, unsigned size)
{
    ET4000State *s = opaque;

    return offset ? s->crtcb[s->crtcb_index] : s->crtcb_index;
}

static void et4000_crtcb_write(void *opaque, hwaddr offset, uint64_t value,
                               unsigned size)
{
    ET4000State *s = opaque;

    trace_et4000_write(ET4000_CRTCB_BASE + offset, value);
    if (!offset) {
        s->crtcb_index = value;
    } else if (s->crtcb_index == ET4000_CRTCB_ID) {
        s->crtcb[ET4000_CRTCB_ID] = value & 0x0f;
    } else {
        s->crtcb[s->crtcb_index] = value;
    }
}

static const MemoryRegionOps et4000_crtcb_ops = {
    .read = et4000_crtcb_read,
    .write = et4000_crtcb_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 2 },
    .impl = { .min_access_size = 1, .max_access_size = 1 },
};

static void et4000_reset(DeviceState *dev)
{
    ET4000State *s = ET4000(dev);

    vga_common_reset(&s->vga);
    s->seg = 0;
    s->seg_ext = 0;
    s->seq_index = 0;
    s->ar_misc = 0;
    s->crtcb_index = 0;
    memset(s->seq_ext, 0, sizeof(s->seq_ext));
    memset(s->crtcb, 0, sizeof(s->crtcb));
    et4000_update_window(s);
}

static bool et4000_load_rom(ET4000State *s, Error **errp)
{
    g_autofree char *path = NULL;

    if (!s->romfile || !*s->romfile) {
        error_setg(errp, "romfile= with the video BIOS of the card is needed");
        return false;
    }
    path = qemu_find_file(QEMU_FILE_TYPE_BIOS, s->romfile);
    if (!path || get_image_size(path, NULL) != ET4000_ROM_SIZE ||
        load_image_size(path, memory_region_get_ram_ptr(&s->rom),
                        ET4000_ROM_SIZE) != ET4000_ROM_SIZE) {
        error_setg(errp, "%s: missing, or not 32 KB", s->romfile);
        return false;
    }
    return true;
}

static void et4000_realize(DeviceState *dev, Error **errp)
{
    ET4000State *s = ET4000(dev);
    ISADevice *isa = ISA_DEVICE(dev);
    VGACommonState *vga = &s->vga;
    const MemoryRegionPortio *vga_ports, *vbe_ports;
    MemoryRegion *vga_mem;

    if (!memory_region_init_rom(&s->rom, OBJECT(dev), "et4000.rom",
                                ET4000_ROM_SIZE, errp) ||
        !et4000_load_rom(s, errp) ||
        !vga_common_init(vga, OBJECT(dev), errp)) {
        return;
    }
    vga->legacy_address_space = isa_address_space(isa);

    /* only the memory window is used; port I/O goes through et4000_io_ops */
    vga_mem = vga_init_io(vga, OBJECT(dev), &vga_ports, &vbe_ports);
    memory_region_add_subregion_overlap(isa_address_space(isa), 0xa0000,
                                        vga_mem, 1);
    memory_region_set_coalescing(vga_mem);
    memory_region_add_subregion_overlap(isa_address_space(isa),
                                        ET4000_ROM_BASE, &s->rom, 2);

    memory_region_init_alias(&s->window, OBJECT(dev), "et4000-window",
                             &vga->vram, 0, ET4000_WINDOW_SIZE);
    memory_region_set_enabled(&s->window, false);
    memory_region_add_subregion_overlap(isa_address_space(isa), 0xa0000,
                                        &s->window, 3);

    memory_region_init_io(&s->io, OBJECT(dev), &et4000_io_ops, s, "et4000",
                          ET4000_IO_SIZE);
    isa_register_ioport(isa, &s->io, ET4000_IO_BASE);
    memory_region_init_io(&s->crtcb_io, OBJECT(dev), &et4000_crtcb_ops, s,
                          "et4000-crtcb", 2);
    isa_register_ioport(isa, &s->crtcb_io, ET4000_CRTCB_BASE);

    vga->get_bpp = et4000_get_bpp;
    s->vga_get_resolution = vga->get_resolution;
    vga->get_resolution = et4000_get_resolution;
    s->vga_get_params = vga->get_params;
    vga->get_params = et4000_get_params;
    vga->con = qemu_graphic_console_create(dev, 0, vga->hw_ops, vga);
}

static int et4000_post_load(void *opaque, int version_id)
{
    et4000_update_window(opaque);
    return 0;
}

static const VMStateDescription vmstate_et4000 = {
    .name = TYPE_ET4000,
    .version_id = 1,
    .minimum_version_id = 1,
    .post_load = et4000_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_STRUCT(vga, ET4000State, 0, vmstate_vga_common,
                       VGACommonState),
        VMSTATE_UINT8(seg, ET4000State),
        VMSTATE_UINT8(seg_ext, ET4000State),
        VMSTATE_UINT8(seq_index, ET4000State),
        VMSTATE_UINT8_ARRAY(seq_ext, ET4000State, 256),
        VMSTATE_UINT8(ar_misc, ET4000State),
        VMSTATE_UINT8(crtcb_index, ET4000State),
        VMSTATE_UINT8_ARRAY(crtcb, ET4000State, 256),
        VMSTATE_END_OF_LIST()
    }
};

static const Property et4000_properties[] = {
    DEFINE_PROP_STRING("romfile", ET4000State, romfile),
    DEFINE_PROP_UINT32("vgamem_mb", ET4000State, vga.vram_size_mb, 1),
};

static void et4000_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->realize = et4000_realize;
    device_class_set_legacy_reset(dc, et4000_reset);
    dc->vmsd = &vmstate_et4000;
    dc->desc = "Tseng Labs ET4000/W32 (ISA)";
    device_class_set_props(dc, et4000_properties);
    set_bit(DEVICE_CATEGORY_DISPLAY, dc->categories);
}

static const TypeInfo et4000_info = {
    .name          = TYPE_ET4000,
    .parent        = TYPE_ISA_DEVICE,
    .instance_size = sizeof(ET4000State),
    .class_init    = et4000_class_init,
};

static void et4000_register_types(void)
{
    type_register_static(&et4000_info);
}

type_init(et4000_register_types)
