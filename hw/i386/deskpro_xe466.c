/*
 * Compaq Deskpro XE 466 (486DX2/66, ISA/EISA, Compaq proprietary chipset)
 *
 * Runs the original Compaq system ROM (10/31/94) via -bios.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"

#include "qemu/units.h"
#include "qemu/error-report.h"
#include "qapi/error.h"
#include "hw/char/parallel-isa.h"
#include "hw/display/compaq_qvision.h"
#include "hw/dma/i8257.h"
#include "hw/i386/pc.h"
#include "hw/ide/isa.h"
#include "hw/input/i8042.h"
#include "hw/ide/ide-bus.h"
#include "hw/misc/compaq_xe_chipset.h"
#include "hw/rtc/mc146818rtc.h"
#include "target/i386/cpu.h"

#define DESKPRO_XE466_DEFAULT_RAM   (32 * MiB)  /* 4x 8 MB parity SIMMs */
#define DESKPRO_XE466_MAX_RAM       (64 * MiB)

static GlobalProperty deskpro_xe466_props[] = {
    /* DRAM refresh bit of port 0x61 is polled with timeouts */
    { "isa-pcspk", "timed-refresh", "on" },
    /*
     * KBC input port P1 as measured on the real machine without add-in VGA:
     * bit 4 = on-board video enabled, bit 6 = flash write enable (switch 6),
     * bit 2 = F1 in the POST configuration-update box saves (E000:9BFA)
     */
    { "i8042", "inport", "0xdf" },
    /* CPU ID 0435h (486DX2), as the real machine reports it after a reset */
    { X86_CPU_TYPE_NAME("486"), "model", "3" },
    { X86_CPU_TYPE_NAME("486"), "stepping", "5" },
};

/* An add-in graphics card: the board reports its own video as disabled */
#define DESKPRO_XE466_INPORT_NO_VIDEO   "0xcf"

static bool onboard_video = true;

static const int ide_iobase[MAX_IDE_BUS] = { 0x1f0, 0x170 };
static const int ide_iobase2[MAX_IDE_BUS] = { 0x3f6, 0x376 };
static const int ide_irq[MAX_IDE_BUS] = { 14, 15 };

static void deskpro_xe466_smi(void *opaque, int n, int level)
{
    CPUState *cs = CPU(opaque);

    if (level) {
        cpu_interrupt(cs, CPU_INTERRUPT_SMI);
    } else {
        cpu_reset_interrupt(cs, CPU_INTERRUPT_SMI);
    }
}

static void deskpro_xe466_init(MachineState *machine)
{
    PCMachineState *pcms = PC_MACHINE(machine);
    PCMachineClass *pcmc = PC_MACHINE_GET_CLASS(pcms);
    X86MachineState *x86ms = X86_MACHINE(machine);
    MemoryRegion *system_memory = get_system_memory();
    MemoryRegion *ram_below_4g;
    ISABus *isa_bus;
    ISADevice *chipset, *qvision = NULL;
    Object *kbc;
    GSIState *gsi_state;
    DriveInfo *hd[MAX_IDE_BUS * MAX_IDE_DEVS];
    uint32_t irq;
    int i;

    if (machine->ram_size > DESKPRO_XE466_MAX_RAM) {
        error_report("Too much memory for this machine: %" PRId64 " MiB, "
                     "maximum %" PRId64 " MiB", machine->ram_size / MiB,
                     (int64_t)(DESKPRO_XE466_MAX_RAM / MiB));
        exit(1);
    }

    pcms->max_ram_below_4g = DESKPRO_XE466_MAX_RAM;
    x86ms->above_4g_mem_size = 0;
    x86ms->below_4g_mem_size = machine->ram_size;

    x86_cpus_init(x86ms, pcmc->default_cpu_version);
    pc_memory_init(pcms, system_memory, system_memory, 0);
    /* RAM is mapped by the chipset's address translation, not 1:1 */
    QTAILQ_FOREACH(ram_below_4g, &system_memory->subregions, subregions_link) {
        if (!strcmp(memory_region_name(ram_below_4g), "ram-below-4g")) {
            memory_region_del_subregion(system_memory, ram_below_4g);
            break;
        }
    }
    /* system ROM is a real ROM; shadow RAM is controlled by the chipset */
    memory_region_set_readonly(&x86ms->bios, true);

    gsi_state = pc_gsi_create(&x86ms->gsi, false);
    isa_bus = isa_bus_new(NULL, system_memory, get_system_io(), &error_abort);
    isa_bus_register_input_irqs(isa_bus, x86ms->gsi);

    x86ms->rtc = isa_new(TYPE_MC146818_RTC);
    qdev_prop_set_int32(DEVICE(x86ms->rtc), "base_year", 2000);
    /* CMOS 37h holds a password checksum here, not the century */
    qdev_prop_set_bit(DEVICE(x86ms->rtc), "x-ps2-century", false);
    isa_realize_and_unref(x86ms->rtc, isa_bus, &error_fatal);
    irq = object_property_get_uint(OBJECT(x86ms->rtc), "irq", &error_fatal);
    isa_connect_gpio_out(ISA_DEVICE(x86ms->rtc), 0, irq);

    i8257_dma_init(OBJECT(machine), isa_bus, 0);
    pcms->hpet_enabled = false;
    pc_i8259_create(isa_bus, gsi_state->i8259_irq);
    x86_register_ferr_irq(x86ms->gsi[13]);

    chipset = isa_new(TYPE_COMPAQ_XE_CHIPSET);
    object_property_set_link(OBJECT(chipset), "ram", OBJECT(machine->ram),
                             &error_fatal);
    object_property_set_link(OBJECT(chipset), "bios", OBJECT(&x86ms->bios),
                             &error_fatal);
    object_property_set_link(OBJECT(chipset), "rtc", OBJECT(x86ms->rtc),
                             &error_fatal);
    qdev_prop_set_bit(DEVICE(chipset), "smm",
                      x86_machine_is_smm_enabled(x86ms));
    isa_realize_and_unref(chipset, isa_bus, &error_fatal);
    qdev_connect_gpio_out_named(DEVICE(chipset), "smi", 0,
                                qemu_allocate_irq(deskpro_xe466_smi,
                                                  first_cpu, 0));

    /*
     * The chipset watches the interrupt lines for activity. Not the timer,
     * the cascade, and the lines connected above (RTC, FPU).
     */
    for (i = 1; i < ISA_NUM_IRQS; i++) {
        if (i == 2 || i == irq || i == 13) {
            continue;
        }
        qdev_connect_gpio_out_named(DEVICE(chipset), "irq-out", i,
                                    x86ms->gsi[i]);
        x86ms->gsi[i] = qdev_get_gpio_in_named(DEVICE(chipset), "irq-in", i);
    }

    if (onboard_video) {
        qvision = isa_create_simple(isa_bus, TYPE_COMPAQ_QVISION);
    } else {
        object_register_sugar_prop(TYPE_I8042, "inport",
                                   DESKPRO_XE466_INPORT_NO_VIDEO, true);
    }

    pc_basic_device_init(pcms, isa_bus, x86ms->gsi, x86ms->rtc,
                         !MACHINE_CLASS(pcmc)->no_floppy, 0x4);
    kbc = object_resolve_path_type("", TYPE_I8042, NULL);
    if (kbc && qvision) {
        qdev_connect_gpio_out_named(DEVICE(kbc), I8042_BLANK_LINE, 0,
                                    qdev_get_gpio_in_named(DEVICE(qvision),
                                                           "blank", 0));
    }

    ide_drive_get(hd, ARRAY_SIZE(hd));
    for (i = 0; i < MAX_IDE_BUS; i++) {
        ISADevice *dev;
        char busname[] = "ide.0";

        dev = isa_ide_init(isa_bus, ide_iobase[i], ide_iobase2[i], ide_irq[i],
                           hd[MAX_IDE_DEVS * i], hd[MAX_IDE_DEVS * i + 1]);
        busname[4] = '0' + i;
        pcms->idebus[i] = qdev_get_child_bus(DEVICE(dev), busname);
    }
}

static bool deskpro_xe466_get_onboard_video(Object *obj, Error **errp)
{
    return onboard_video;
}

static void deskpro_xe466_set_onboard_video(Object *obj, bool value,
                                            Error **errp)
{
    onboard_video = value;
}

static void deskpro_xe466_machine_options(MachineClass *m)
{
    PCMachineClass *pcmc = PC_MACHINE_CLASS(m);

    m->desc = "Compaq Deskpro XE 466 (486DX2/66, EISA)";
    m->max_cpus = 1;
    m->option_rom_has_mr = true;
    m->rom_file_has_mr = false;
    m->default_ram_size = DESKPRO_XE466_DEFAULT_RAM;
    m->default_cpu_type = X86_CPU_TYPE_NAME("486");
    m->default_nic = NULL;
    m->no_floppy = !module_object_class_by_name(TYPE_ISA_FDC);
    m->no_parallel = !module_object_class_by_name(TYPE_ISA_PARALLEL);
    pcmc->pci_enabled = false;
    pcmc->has_acpi_build = false;
    pcmc->smbios_defaults = false;
    pcmc->gigabyte_align = false;
    pcmc->smbios_legacy_mode = true;
    pcmc->has_reserved_memory = false;
    object_class_property_add_bool(OBJECT_CLASS(m), "onboard-video",
                                   deskpro_xe466_get_onboard_video,
                                   deskpro_xe466_set_onboard_video);
    object_class_property_set_description(OBJECT_CLASS(m), "onboard-video",
        "on-board QVision; off for an add-in graphics card");
    compat_props_add(m->compat_props, deskpro_xe466_props,
                     G_N_ELEMENTS(deskpro_xe466_props));
}

DEFINE_PC_MACHINE(deskpro_xe466, "deskpro-xe466", deskpro_xe466_init,
                  deskpro_xe466_machine_options);
