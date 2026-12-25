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
#include "qemu/units.h"
#include "hw/core/boards.h"
#include "hw/core/irq.h"
#include "qemu/error-report.h"
#include "system/block-backend.h"
#include "migration/vmstate.h"
#include "hw/core/nmi.h"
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

/* Memory controller address translation */

static void update_shadow(CompaqXeChipsetState *s);

/* DRAM address of the block an entry selects; false if there is none */
static bool memctl_dram_addr(CompaqXeChipsetState *s, uint16_t entry,
                             hwaddr *addr)
{
    unsigned nibble = (entry >> COMPAQ_XE_MEMCTL_BANK_SHIFT) &
                      COMPAQ_XE_MEMCTL_BANK_MASK;
    /*
     * Eight banks: nibble 0 is the first, then F, E, ... 9; lower nibbles
     * wrap around. SIMM detection probes nibbles F-8 (40:108, 2 bits each)
     * and POST maps at most eight banks. With all eight populated
     * (4 x 8 MB) the real machine finds 4 MB at nibble 8 as well
     * (40:108 = AAAA), so it aliases the first bank there. With fewer banks
     * POST would map nibble 8 as a further bank, so it must read empty
     * then (no measurement for that case).
     */
    unsigned bank = (16 - nibble) % COMPAQ_XE_DRAM_BANKS;

    if (entry & COMPAQ_XE_MEMCTL_UNMAPPED) {
        return false;
    }
    if (nibble == 8 && memory_region_size(s->ram) <
        (uint64_t)COMPAQ_XE_DRAM_BANKS * COMPAQ_XE_DRAM_BANK_SIZE) {
        return false;
    }
    *addr = (hwaddr)bank * COMPAQ_XE_DRAM_BANK_SIZE +
            (entry & COMPAQ_XE_MEMCTL_INDEX_MASK) * COMPAQ_XE_MEMCTL_BLOCK_SIZE;
    return *addr + COMPAQ_XE_MEMCTL_BLOCK_SIZE <= memory_region_size(s->ram);
}

static void update_memctl_block(CompaqXeChipsetState *s, unsigned block)
{
    MemoryRegion *mr = &s->memctl_block[block];
    uint16_t entry = s->memctl_map[block];
    hwaddr addr;
    bool mapped = memctl_dram_addr(s, entry, &addr);

    if (mapped) {
        memory_region_set_alias_offset(mr, addr);
    }
    memory_region_set_readonly(mr, entry & COMPAQ_XE_MEMCTL_READONLY);
    memory_region_set_enabled(mr, mapped);
}

static void update_memctl_map(CompaqXeChipsetState *s)
{
    unsigned block;

    memory_region_transaction_begin();
    for (block = 0; block < COMPAQ_XE_MEMCTL_MAPPABLE; block++) {
        update_memctl_block(s, block);
    }
    memory_region_transaction_commit();
}

/* power-on state: the first bank mapped 1:1 */
static void memctl_power_on(CompaqXeChipsetState *s)
{
    unsigned block;

    for (block = 0; block < COMPAQ_XE_MEMCTL_ENTRIES; block++) {
        s->memctl_map[block] = block <= COMPAQ_XE_MEMCTL_INDEX_MASK ?
                               block : COMPAQ_XE_MEMCTL_UNMAPPED;
    }

}

static uint16_t memctl_latch(CompaqXeChipsetState *s)
{
    unsigned data = COMPAQ_XE_REG_MEMCTL_DATA - COMPAQ_XE_BOARD_BASE;

    return s->board[data] | (s->board[data + 1] << 8);
}

static void update_memctl(CompaqXeChipsetState *s)
{
    uint8_t ctl = s->board[COMPAQ_XE_REG_MEMCTL_CTL - COMPAQ_XE_BOARD_BASE];
    bool program = ctl & COMPAQ_XE_MEMCTL_PROGRAM;

    if (!program) {
        /* 0xC60 reads 0000 outside program mode on the real machine */
        s->board[COMPAQ_XE_REG_MEMCTL_DATA - COMPAQ_XE_BOARD_BASE] = 0;
        s->board[COMPAQ_XE_REG_MEMCTL_DATA - COMPAQ_XE_BOARD_BASE + 1] = 0;
    }
    memory_region_transaction_begin();
    memory_region_set_enabled(&s->memctl_latch_low, program);
    memory_region_set_enabled(&s->memctl_latch_high, program);
    memory_region_transaction_commit();
}

static void memctl_access(CompaqXeChipsetState *s, hwaddr addr)
{
    unsigned block = addr >> COMPAQ_XE_MEMCTL_BLOCK_BITS;
    unsigned data = COMPAQ_XE_REG_MEMCTL_DATA - COMPAQ_XE_BOARD_BASE;
    uint16_t entry;

    if (addr & COMPAQ_XE_MEMCTL_QUERY) {
        entry = s->memctl_map[block];
        trace_compaq_xe_memctl_query(addr, block, entry);
        s->board[data] = entry;
        s->board[data + 1] = entry >> 8;
        return;
    }
    entry = memctl_latch(s);
    trace_compaq_xe_memctl_program(addr, block, entry);
    if (s->memctl_map[block] == entry) {
        return;
    }
    s->memctl_map[block] = entry;
    if (block >= COMPAQ_XE_MEMCTL_MAPPABLE) {
        return;
    }
    memory_region_transaction_begin();
    update_memctl_block(s, block);
    if (block == COMPAQ_XE_SHADOW_BLOCK) {
        update_shadow(s);
    }
    memory_region_transaction_commit();
}

/*
 * Only writes latch an entry; reads in program mode reach the DRAM as usual
 * (the CPU keeps fetching instructions). The real controller also loads the
 * block's entry into 0xC60 on a read; that is not modelled, because data
 * reads cannot be told apart from instruction fetches here.
 */
static uint64_t memctl_latch_read(CompaqXeChipsetState *s, hwaddr addr,
                                  unsigned size)
{
    unsigned block = addr >> COMPAQ_XE_MEMCTL_BLOCK_BITS;
    hwaddr dram;
    uint8_t buf[8];

    if ((addr >= 0xA0000 && addr < 0x100000) ||
        !memctl_dram_addr(s, s->memctl_map[block], &dram)) {
        return ~0ULL;
    }
    dram += addr & (COMPAQ_XE_MEMCTL_BLOCK_SIZE - 1);
    address_space_read(&s->dram_as, dram, MEMTXATTRS_UNSPECIFIED, buf, size);
    return ldn_le_p(buf, size);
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
    memctl_access(opaque, offset);
}

static void memctl_latch_high_write(void *opaque, hwaddr offset,
                                    uint64_t value, unsigned size)
{
    memctl_access(opaque, 0x100000 + offset);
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

/* Power management: idle timers, activity detection, SMI */

static uint8_t *board_reg(CompaqXeChipsetState *s, unsigned port)
{
    return &s->board[port - COMPAQ_XE_BOARD_BASE];
}

/* An SMI stays requested until the handler has cleared every status bit */
static void update_smi(CompaqXeChipsetState *s)
{
    uint8_t status = *board_reg(s, COMPAQ_XE_REG_SMI_STATUS) &
                     (COMPAQ_XE_SMI_REQUEST | COMPAQ_XE_SMI_COUNTDOWN);
    uint8_t events = *board_reg(s, COMPAQ_XE_REG_SMI_EVENTS);
    bool masked = *board_reg(s, COMPAQ_XE_REG_PM_CTRL) & COMPAQ_XE_PM_NO_SMM;

    if (s->smm && (status || events) && !masked) {
        trace_compaq_xe_smi(status, events);
        qemu_irq_raise(s->smi);
    } else {
        qemu_irq_lower(s->smi);
    }
}

static void pm_event(CompaqXeChipsetState *s, uint8_t event)
{
    trace_compaq_xe_pm_event(event);
    *board_reg(s, COMPAQ_XE_REG_SMI_EVENTS) |= event;
    update_smi(s);
}

static void pm_timer_start(CompaqXeChipsetState *s, QEMUTimer *timer,
                           unsigned minutes)
{
    if (minutes) {
        timer_mod(timer, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) +
                  (int64_t)minutes * s->pm_minute_ms);
    } else {
        timer_del(timer);
    }
}

static void pm_sys_start(CompaqXeChipsetState *s)
{
    uint8_t value = *board_reg(s, COMPAQ_XE_REG_PM_SYS + COMPAQ_XE_PM_TIMER);

    s->pm_sys_expired = false;
    pm_timer_start(s, s->pm_sys_timer, (value & COMPAQ_XE_PM_SYS_TIME) * 5);
}

static void pm_disp_start(CompaqXeChipsetState *s)
{
    uint8_t value = *board_reg(s, COMPAQ_XE_REG_PM_DISP + COMPAQ_XE_PM_TIMER);

    s->pm_disp_expired = false;
    pm_timer_start(s, s->pm_disp_timer, value & COMPAQ_XE_PM_DISP_TIME);
}

static void pm_sys_timeout(void *opaque)
{
    CompaqXeChipsetState *s = opaque;

    s->pm_sys_expired = true;
    pm_event(s, COMPAQ_XE_SMI_EV_IDE_STANDBY);
}

static void pm_disp_timeout(void *opaque)
{
    CompaqXeChipsetState *s = opaque;
    uint8_t value = *board_reg(s, COMPAQ_XE_REG_PM_DISP + COMPAQ_XE_PM_TIMER);

    if (s->pm_disp_expired) {
        pm_event(s, COMPAQ_XE_SMI_EV_CRTC_OFF);
        return;
    }
    s->pm_disp_expired = true;
    if (value & COMPAQ_XE_PM_DISP_CRTC_OFF) {
        pm_timer_start(s, s->pm_disp_timer, COMPAQ_XE_PM_CRTC_OFF_DELAY);
    }
    pm_event(s, COMPAQ_XE_SMI_EV_DISPLAY_OFF);
}

static bool pm_counts(CompaqXeChipsetState *s, unsigned group, uint16_t irqs,
                      uint8_t sources)
{
    uint16_t irq_mask = lduw_le_p(board_reg(s, group));

    return (irq_mask & irqs) ||
           (*board_reg(s, group + COMPAQ_XE_PM_SOURCES) & sources);
}

static void pm_activity(CompaqXeChipsetState *s, uint16_t irqs,
                        uint8_t sources)
{
    uint8_t event = 0;

    if (pm_counts(s, COMPAQ_XE_REG_PM_SYS, irqs, sources)) {
        if (s->pm_sys_expired) {
            event |= COMPAQ_XE_SMI_EV_IDLE_TIMERS;
        }
        pm_sys_start(s);
    }
    if (pm_counts(s, COMPAQ_XE_REG_PM_DISP, irqs, sources)) {
        if (s->pm_disp_expired) {
            event |= COMPAQ_XE_SMI_EV_DISPLAY_ON;
        }
        pm_disp_start(s);
    }
    if (event) {
        pm_event(s, event);
    }
}

static void pm_irq(void *opaque, int n, int level)
{
    CompaqXeChipsetState *s = opaque;
    uint16_t bit = 1 << n;

    if (level && !(s->irq_level & bit)) {
        pm_activity(s, bit, 0);
    }
    s->irq_level = level ? s->irq_level | bit : s->irq_level & ~bit;
    qemu_set_irq(s->irq_out[n], level);
}

/*
 * A tap sits on top of a port of another device, reports the activity and
 * passes the access on to the region that would have answered without it: the
 * device or, while the port is switched off, its *_off region.
 */
static MemoryRegion *pm_tap_target(CompaqXePMTap *tap)
{
    MemoryRegion *mr;

    /* sorted by priority */
    QTAILQ_FOREACH(mr, &tap->io.container->subregions, subregions_link) {
        if (mr != &tap->io && mr->enabled && mr->addr <= tap->io.addr &&
            tap->io.addr - mr->addr < memory_region_size(mr)) {
            return mr;
        }
    }
    return NULL;
}

static MemTxResult pm_tap_read(void *opaque, hwaddr offset, uint64_t *value,
                               unsigned size, MemTxAttrs attrs)
{
    CompaqXePMTap *tap = opaque;
    MemoryRegion *mr = pm_tap_target(tap);

    pm_activity(tap->chipset, 0, tap->source);
    if (!mr) {
        *value = ~0ULL;
        return MEMTX_OK;
    }
    return memory_region_dispatch_read(mr, tap->io.addr - mr->addr + offset,
                                       value, size_memop(size) | MO_LE, attrs);
}

static MemTxResult pm_tap_write(void *opaque, hwaddr offset, uint64_t value,
                                unsigned size, MemTxAttrs attrs)
{
    CompaqXePMTap *tap = opaque;
    MemoryRegion *mr = pm_tap_target(tap);

    pm_activity(tap->chipset, 0, tap->source);
    if (!mr) {
        return MEMTX_OK;
    }
    return memory_region_dispatch_write(mr, tap->io.addr - mr->addr + offset,
                                        value, size_memop(size) | MO_LE,
                                        attrs);
}

static const MemoryRegionOps pm_tap_ops = {
    .read_with_attrs = pm_tap_read,
    .write_with_attrs = pm_tap_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

static void pm_taps_init(CompaqXeChipsetState *s, MemoryRegion *io)
{
    static const struct {
        uint16_t port;
        uint8_t source;
    } taps[COMPAQ_XE_PM_TAPS] = {
        { 0x378, COMPAQ_XE_PM_SRC_LPT },
        { 0x3F2, COMPAQ_XE_PM_SRC_FDC },
        { 0x3F4, COMPAQ_XE_PM_SRC_FDC },
        { 0x1F7, COMPAQ_XE_PM_SRC_IDE },
    };
    int i;

    for (i = 0; i < COMPAQ_XE_PM_TAPS; i++) {
        CompaqXePMTap *tap = &s->pm_tap[i];

        tap->chipset = s;
        tap->source = taps[i].source;
        memory_region_init_io(&tap->io, OBJECT(s), &pm_tap_ops, tap,
                              "compaq-xe-pm-tap", 1);
        /* the *_off regions behind it belong to this device too */
        tap->io.disable_reentrancy_guard = true;
        memory_region_add_subregion_overlap(io, taps[i].port, &tap->io, 2);
    }
}

static MemTxResult fpu_error_read(void *opaque, hwaddr offset, uint64_t *value,
                                  unsigned size, MemTxAttrs attrs)
{
    CompaqXePMTap *tap = opaque;

    *value = tap->chipset->warm ? 0xFF : (uint8_t)~COMPAQ_XE_FPU_ERROR_WARM;
    return MEMTX_OK;
}

static MemTxResult fpu_error_write(void *opaque, hwaddr offset, uint64_t value,
                                   unsigned size, MemTxAttrs attrs)
{
    CompaqXePMTap *tap = opaque;

    tap->chipset->warm = true;
    return pm_tap_write(opaque, offset, value, size, attrs);
}

static const MemoryRegionOps fpu_error_ops = {
    .read_with_attrs = fpu_error_read,
    .write_with_attrs = fpu_error_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 1, .max_access_size = 1 },
};

static void fpu_error_init(CompaqXeChipsetState *s, MemoryRegion *io)
{
    s->fpu_error.chipset = s;
    memory_region_init_io(&s->fpu_error.io, OBJECT(s), &fpu_error_ops,
                          &s->fpu_error, "compaq-xe-fpu-error", 1);
    memory_region_add_subregion_overlap(io, COMPAQ_XE_FPU_ERROR,
                                        &s->fpu_error.io, 2);
}

static uint64_t joystick_read(void *opaque, hwaddr offset, unsigned size)
{
    pm_activity(opaque, 0, COMPAQ_XE_PM_SRC_JOYSTICK);
    return 0xFF;
}

static void joystick_write(void *opaque, hwaddr offset, uint64_t value,
                           unsigned size)
{
}

static void smi_countdown_start(CompaqXeChipsetState *s, int64_t now_us)
{
    uint8_t status = *board_reg(s, COMPAQ_XE_REG_SMI_STATUS);
    unsigned count = status & COMPAQ_XE_SMI_COUNT_MASK;

    if ((status & COMPAQ_XE_SMI_COUNT_ENABLE) && count) {
        s->smi_countdown_due = now_us + count * COMPAQ_XE_SMI_COUNT_US;
        timer_mod(s->smi_countdown_timer, s->smi_countdown_due);
    } else {
        timer_del(s->smi_countdown_timer);
    }
}

static void smi_countdown_timeout(void *opaque)
{
    CompaqXeChipsetState *s = opaque;

    *board_reg(s, COMPAQ_XE_REG_SMI_STATUS) |= COMPAQ_XE_SMI_COUNTDOWN;
    /* from the due time, so that late callbacks do not add up */
    smi_countdown_start(s, s->smi_countdown_due);
    update_smi(s);
}

/* On-board diskette and IDE controllers, switched by EISA config index 3 */

static const uint16_t serial_bases[] = { 0x3F8, 0x2F8, 0x3E8, 0x2E8 };
static const uint16_t parallel_bases[] = { 0x3BC, 0x378, 0x278 };

/* Float the configured base of a disabled on-board serial/parallel port */
static void update_port_off(MemoryRegion *mr, const uint8_t *cfg,
                            const uint16_t *bases, size_t n)
{
    uint16_t base = cfg[0] | (cfg[1] << 8);
    bool known = false;
    size_t i;

    for (i = 0; i < n; i++) {
        known |= base == bases[i];
    }
    if (known && !(cfg[3] & COMPAQ_XE_PORT_ENABLE)) {
        memory_region_set_address(mr, base);
        memory_region_set_enabled(mr, true);
    } else {
        memory_region_set_enabled(mr, false);
    }
}

static void update_periph(CompaqXeChipsetState *s)
{
    const uint8_t *periph = s->cfg[COMPAQ_XE_CFG_PERIPH];
    bool fdc_on = periph[0] & COMPAQ_XE_PERIPH_FDC_ON;
    bool ide_on = periph[1] & COMPAQ_XE_PERIPH_IDE_ON;
    int i;

    for (i = 0; i < 2; i++) {
        memory_region_set_enabled(&s->fdc_off[i], !fdc_on);
        memory_region_set_enabled(&s->ide_off[i], !ide_on);
        update_port_off(&s->serial_off[i], s->cfg[COMPAQ_XE_CFG_SERIAL0 + i],
                        serial_bases, ARRAY_SIZE(serial_bases));
    }
    update_port_off(&s->parallel_off, s->cfg[COMPAQ_XE_CFG_PARALLEL],
                    parallel_bases, ARRAY_SIZE(parallel_bases));
}

static uint64_t periph_off_read(void *opaque, hwaddr offset, unsigned size)
{
    return ~0ULL;
}

static void periph_off_write(void *opaque, hwaddr offset, uint64_t value,
                             unsigned size)
{
}

static const MemoryRegionOps periph_off_ops = {
    .read = periph_off_read,
    .write = periph_off_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
};

static uint8_t *cfg_reg(CompaqXeChipsetState *s, hwaddr offset)
{
    hwaddr port = COMPAQ_XE_BOARD_BASE + offset;
    uint8_t index = s->board[COMPAQ_XE_REG_CFG_INDEX - COMPAQ_XE_BOARD_BASE];

    if (port >= COMPAQ_XE_REG_CFG_DATA && port < COMPAQ_XE_REG_CFG_DATA + 4 &&
        index < COMPAQ_XE_CFG_INDEXES) {
        return &s->cfg[index][port - COMPAQ_XE_REG_CFG_DATA];
    }
    return &s->board[offset];
}

/*
 * Values at the first instructions of POST after power-on, measured on the
 * real machine (bios-remake/hwtest/results/deskpro-cmos-start.txt). POST has
 * already ORed 01h into byte 3 of config index 0 there, so the bit may be
 * clear at power-on. Registers POST overwrites before that point are not
 * listed.
 */
static const struct {
    uint16_t port;
    uint8_t value;
} board_power_on[] = {
    { 0xC44, 0xFF }, { 0xC45, 0xFF }, { 0xC46, 0xFF }, { 0xC47, 0xFF },
    { 0xC49, 0x80 },
    { COMPAQ_XE_REG_PM_CTRL, COMPAQ_XE_PM_NO_SMM },
    { 0xC57, 0xF3 },
    { 0xC6A, 0xEF },
    { COMPAQ_XE_REG_VIDEO_CTL, 0x1C },
};

static const uint8_t cfg_power_on[][4] = {
    { 0xF8, 0x03, 0x38, 0x81 },     /* serial port A: 3F8h, on */
    { 0xF8, 0x02, 0x38, 0x03 },     /* serial port B: 2F8h, on */
    { 0xBC, 0x03, 0x3C, 0x13 },     /* parallel port: 3BCh, on */
    { 0x09, 0x21, 0x60, 0x40 },     /* diskette and IDE controller, on */
};

/* Ports without a register: FFh at power-on and under DOS */
static bool board_port_open(unsigned port)
{
    static const struct {
        uint16_t first, last;
    } open[] = {
        { 0xC40, 0xC43 }, { 0xC4B, 0xC4C }, { 0xC50, 0xC56 },
        { 0xC63, 0xC69 }, { 0xC6B, 0xC6B }, { 0xC6E, 0xC6E },
        { 0xC70, 0xC7A }, { 0xC7D, 0xC7F }, { 0xCD8, 0xCD8 },
    };
    int i;

    for (i = 0; i < ARRAY_SIZE(open); i++) {
        if (port >= open[i].first && port <= open[i].last) {
            return true;
        }
    }
    return false;
}

/* System board registers 0xC40-0xC7F and EISA slot 0 space 0xC80-0xCFF */

static uint64_t board_read(void *opaque, hwaddr offset, unsigned size)
{
    CompaqXeChipsetState *s = opaque;

    hwaddr port = COMPAQ_XE_BOARD_BASE + offset;
    uint8_t value = *cfg_reg(s, offset);

    if (port == COMPAQ_XE_REG_MEMCTL_CTL) {
        value |= COMPAQ_XE_MEMCTL_CTL_ONES;
    } else if (port == COMPAQ_XE_REG_PM_CTRL) {
        value &= ~COMPAQ_XE_PM_LED;
    } else if (port == COMPAQ_XE_REG_PM_SYS + COMPAQ_XE_PM_TIMER) {
        value &= ~COMPAQ_XE_PM_SYS_STANDBY;
    } else if (port == COMPAQ_XE_REG_BOARD_ID) {
        value = s->board_id;
    } else if (port >= COMPAQ_XE_REG_EISA_ID &&
               port < COMPAQ_XE_REG_EISA_ID + 4) {
        value = s->eisa_id >> (8 * (port - COMPAQ_XE_REG_EISA_ID));
    } else if (port == COMPAQ_XE_REG_IDE_DMA) {
        value |= COMPAQ_XE_IDE_DMA_ONES;
    } else if (board_port_open(port)) {
        value = 0xFF;
    }
    trace_compaq_xe_board_read(COMPAQ_XE_BOARD_BASE + offset, value);
    return value;
}

static void board_write(void *opaque, hwaddr offset, uint64_t value,
                        unsigned size)
{
    CompaqXeChipsetState *s = opaque;
    uint8_t old = s->board[offset];

    trace_compaq_xe_board_write(COMPAQ_XE_BOARD_BASE + offset, value);
    if (COMPAQ_XE_BOARD_BASE + offset == COMPAQ_XE_REG_SMI_STATUS) {
        /* the count is latched when the countdown is enabled */
        if ((old & COMPAQ_XE_SMI_COUNT_ENABLE) ||
            !(value & COMPAQ_XE_SMI_COUNT_ENABLE)) {
            value = (value & ~COMPAQ_XE_SMI_COUNT_MASK) |
                    (old & COMPAQ_XE_SMI_COUNT_MASK);
        }
    }
    *cfg_reg(s, offset) = value;
    update_periph(s);

    switch (COMPAQ_XE_BOARD_BASE + offset) {
    case COMPAQ_XE_REG_VIDEO_CTL:
        update_video_rom(s);
        break;
    case COMPAQ_XE_REG_MEMCTL_CTL:
        update_memctl(s);
        break;
    case COMPAQ_XE_REG_PM_SYS + COMPAQ_XE_PM_TIMER:
        pm_sys_start(s);
        break;
    case COMPAQ_XE_REG_PM_DISP + COMPAQ_XE_PM_TIMER:
        pm_disp_start(s);
        break;
    case COMPAQ_XE_REG_SMI_STATUS:
        /* the handler rewrites the register, the period keeps running */
        if ((old ^ value) & (COMPAQ_XE_SMI_COUNT_ENABLE |
                             COMPAQ_XE_SMI_COUNT_MASK)) {
            smi_countdown_start(s, qemu_clock_get_us(QEMU_CLOCK_VIRTUAL));
        }
        update_smi(s);
        break;
    case COMPAQ_XE_REG_PM_CTRL:
    case COMPAQ_XE_REG_SMI_EVENTS:
        update_smi(s);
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

/*
 * Shadow RAM for E0000-FFFFF, controlled by the relocation register 0x878:
 * it is the DRAM block the translation table assigns to logical block E0000.
 * POST copies itself to 0x30000 while block 0x20000 points at that DRAM
 * block, then remaps it to E0000 (see docs/qemu-emulation.md).
 */

static void update_shadow(CompaqXeChipsetState *s)
{
    uint8_t reloc = s->window[COMPAQ_XE_REG_RELOC - COMPAQ_XE_WINDOW_BASE];
    bool read_rom = reloc & COMPAQ_XE_RELOC_READ_ROM;
    hwaddr dram;
    bool mapped = memctl_dram_addr(s, s->memctl_map[COMPAQ_XE_SHADOW_BLOCK],
                                   &dram);
    int i;

    memory_region_transaction_begin();
    if (mapped) {
        memory_region_set_alias_offset(&s->smram, dram);
    }
    memory_region_set_enabled(&s->smram, mapped);
    for (i = 0; i < COMPAQ_XE_SHADOW_SEGS; i++) {
        CompaqXeShadowSeg *seg = &s->shadow[i];
        bool off = i == 0 && (reloc & COMPAQ_XE_RELOC_E000_OFF);
        bool writable = (reloc & COMPAQ_XE_RELOC_WRITE) ||
                        (i == 0 && !off);
        bool copy = read_rom && writable && mapped;

        if (copy && !seg->copy.enabled) {
            /* the BIOS image is loaded at reset, so refresh the ROM view */
            memcpy(memory_region_get_ram_ptr(&seg->copy),
                   (uint8_t *)memory_region_get_ram_ptr(s->bios) +
                   seg->rom_offset, COMPAQ_XE_SHADOW_SEG_SIZE);
        }
        if (mapped) {
            memory_region_set_alias_offset(&seg->ram,
                                           dram + i * COMPAQ_XE_SHADOW_SEG_SIZE);
        }
        memory_region_set_readonly(&seg->ram, !writable);
        memory_region_set_enabled(&seg->ram, !read_rom && !off && mapped);
        memory_region_set_enabled(&seg->copy, copy);
        if (i == 0) {
            memory_region_set_enabled(&seg->off, !read_rom && off);
        }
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
    CompaqXeChipsetState *s = COMPAQ_XE_CHIPSET(seg->ram.owner);
    hwaddr dram = seg->ram.alias_offset + offset;
    uint8_t buf[8];

    stn_le_p(buf, size, value);
    address_space_write(&s->dram_as, dram, MEMTXATTRS_UNSPECIFIED, buf, size);
}

static uint64_t shadow_off_read(void *opaque, hwaddr offset, unsigned size)
{
    return ~0ULL;
}

static void shadow_off_write(void *opaque, hwaddr offset, uint64_t value,
                             unsigned size)
{
}

static const MemoryRegionOps shadow_off_ops = {
    .read = shadow_off_read,
    .write = shadow_off_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
};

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

        memory_region_init_alias(&seg->ram, OBJECT(s),
                                 i ? "compaq-xe-shadow-f000"
                                   : "compaq-xe-shadow-e000",
                                 s->ram, 0, COMPAQ_XE_SHADOW_SEG_SIZE);
        if (!memory_region_init_rom_device(&seg->copy, OBJECT(s),
                                           &shadow_copy_ops, seg,
                                           i ? "compaq-xe-romcopy-f000"
                                             : "compaq-xe-romcopy-e000",
                                           COMPAQ_XE_SHADOW_SEG_SIZE, errp)) {
            return false;
        }
        memory_region_add_subregion_overlap(sysmem, seg->base, &seg->ram, 3);
        memory_region_add_subregion_overlap(sysmem, seg->base, &seg->copy, 3);
        if (i == 0) {
            memory_region_init_io(&seg->off, OBJECT(s), &shadow_off_ops, s,
                                  "compaq-xe-shadow-e000-off",
                                  COMPAQ_XE_SHADOW_SEG_SIZE);
            memory_region_set_enabled(&seg->off, false);
            memory_region_add_subregion_overlap(sysmem, seg->base,
                                                &seg->off, 3);
        }
    }
    return true;
}

/* Memory/DMA window control 0x878-0x87B */

static uint64_t window_read(void *opaque, hwaddr offset, unsigned size)
{
    CompaqXeChipsetState *s = opaque;
    hwaddr port = COMPAQ_XE_WINDOW_BASE + offset;
    uint8_t value = 0xFF;

    if (port == COMPAQ_XE_REG_RELOC || port == COMPAQ_XE_REG_CACHE_CTRL) {
        value = s->window[offset];
    }
    trace_compaq_xe_board_read(port, value);
    return value;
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

/* EISA extended NMI control 0x461 / software NMI 0x462 */

static uint64_t nmi_read(void *opaque, hwaddr offset, unsigned size)
{
    CompaqXeChipsetState *s = opaque;

    return offset ? 0 : s->nmi_ctl;
}

static void nmi_write(void *opaque, hwaddr offset, uint64_t value,
                      unsigned size)
{
    CompaqXeChipsetState *s = opaque;

    if (!offset) {
        s->nmi_ctl = value;
    } else if (s->nmi_ctl & COMPAQ_XE_NMI_SW_ENABLE) {
        trace_compaq_xe_sw_nmi();
        nmi_monitor_handle(0, NULL);
    }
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
BYTE_IO_OPS(nmi);
BYTE_IO_OPS(joystick);

static void compaq_xe_chipset_reset(DeviceState *dev)
{
    CompaqXeChipsetState *s = COMPAQ_XE_CHIPSET(dev);
    int i;

    s->bank = 0;
    memset(s->board, 0, sizeof(s->board));
    for (i = 0; i < ARRAY_SIZE(board_power_on); i++) {
        *board_reg(s, board_power_on[i].port) = board_power_on[i].value;
    }
    memset(s->cfg, 0, sizeof(s->cfg));
    memcpy(s->cfg, cfg_power_on, sizeof(cfg_power_on));
    update_periph(s);
    memset(s->window, 0, sizeof(s->window));
    s->window[COMPAQ_XE_REG_RELOC - COMPAQ_XE_WINDOW_BASE] =
        COMPAQ_XE_RELOC_READ_ROM | COMPAQ_XE_RELOC_E000_OFF;
    s->window[COMPAQ_XE_REG_CACHE_CTRL - COMPAQ_XE_WINDOW_BASE] = 0xBF;
    memset(s->post, 0, sizeof(s->post));
    s->nmi_ctl = 0;
    s->irq_level = 0;
    s->pm_sys_expired = false;
    s->pm_disp_expired = false;
    timer_del(s->smi_countdown_timer);
    timer_del(s->pm_sys_timer);
    timer_del(s->pm_disp_timer);
    /* the translation table is not cleared by the CPU resets POST performs */
    s->warm = s->memctl_powered;
    if (!s->memctl_powered) {
        memctl_power_on(s);
        s->memctl_powered = true;
    }
    update_memctl_map(s);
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
    unsigned i;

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
    memory_region_init_io(&s->nmi_io, obj, &nmi_ops, s,
                          "compaq-xe-nmi", COMPAQ_XE_NMI_SIZE);

    isa_register_ioport(isa, &s->paged_data_io, 0x800);
    isa_register_ioport(isa, &s->paged_bank_io, 0x820);
    isa_register_ioport(isa, &s->board_io, COMPAQ_XE_BOARD_BASE);
    isa_register_ioport(isa, &s->window_io, COMPAQ_XE_WINDOW_BASE);
    isa_register_ioport(isa, &s->post_io, COMPAQ_XE_POST_BASE);
    isa_register_ioport(isa, &s->nmi_io, COMPAQ_XE_NMI_BASE);

    memory_region_init_io(&s->joystick_io, obj, &joystick_ops, s,
                          "compaq-xe-joystick", 1);
    isa_register_ioport(isa, &s->joystick_io, COMPAQ_XE_JOYSTICK);
    qdev_init_gpio_in_named(dev, pm_irq, "irq-in", COMPAQ_XE_IRQS);
    qdev_init_gpio_out_named(dev, s->irq_out, "irq-out", COMPAQ_XE_IRQS);
    qdev_init_gpio_out_named(dev, &s->smi, "smi", 1);
    s->smi_countdown_timer = timer_new_us(QEMU_CLOCK_VIRTUAL,
                                          smi_countdown_timeout, s);
    s->pm_sys_timer = timer_new_ms(QEMU_CLOCK_VIRTUAL, pm_sys_timeout, s);
    s->pm_disp_timer = timer_new_ms(QEMU_CLOCK_VIRTUAL, pm_disp_timeout, s);

    {
        static const struct {
            const char *name;
            hwaddr base, size;
            bool ide;
        } off[] = {
            { "compaq-xe-fdc-off", 0x3F0, 6, false },
            { "compaq-xe-fdc-off-dir", 0x3F7, 1, false },
            { "compaq-xe-ide-off", 0x1F0, 8, true },
            { "compaq-xe-ide-off-ctl", 0x3F6, 1, true },
        };
        MemoryRegion *io = isa_address_space_io(isa);
        int i;

        for (i = 0; i < ARRAY_SIZE(off); i++) {
            MemoryRegion *mr = off[i].ide ? &s->ide_off[i & 1]
                                          : &s->fdc_off[i & 1];

            memory_region_init_io(mr, obj, &periph_off_ops, s, off[i].name,
                                  off[i].size);
            memory_region_set_enabled(mr, false);
            memory_region_add_subregion_overlap(io, off[i].base, mr, 1);
        }
        for (i = 0; i < 2; i++) {
            memory_region_init_io(&s->serial_off[i], obj, &periph_off_ops, s,
                                  i ? "compaq-xe-serial-b-off"
                                    : "compaq-xe-serial-a-off", 8);
            memory_region_set_enabled(&s->serial_off[i], false);
            memory_region_add_subregion_overlap(io, serial_bases[i],
                                                &s->serial_off[i], 1);
        }
        memory_region_init_io(&s->parallel_off, obj, &periph_off_ops, s,
                              "compaq-xe-parallel-off", 3);
        memory_region_set_enabled(&s->parallel_off, false);
        memory_region_add_subregion_overlap(io, parallel_bases[1],
                                            &s->parallel_off, 1);
        pm_taps_init(s, io);
        fpu_error_init(s, io);
    }

    if (!s->bios || !s->rtc || !s->ram) {
        error_setg(errp, "compaq-xe-chipset: 'ram', 'bios' and 'rtc' links "
                   "required");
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

    /* the logical address space below 64 MB, one alias per 128 KB block */
    address_space_init(&s->dram_as, s->ram, "compaq-xe-dram");
    for (i = 0; i < COMPAQ_XE_MEMCTL_MAPPABLE; i++) {
        g_autofree char *name = g_strdup_printf("compaq-xe-block-%03x", i);

        memory_region_init_alias(&s->memctl_block[i], obj, name, s->ram, 0,
                                 COMPAQ_XE_MEMCTL_BLOCK_SIZE);
        memory_region_set_enabled(&s->memctl_block[i], false);
        memory_region_add_subregion(isa_address_space(isa),
                                    (hwaddr)i * COMPAQ_XE_MEMCTL_BLOCK_SIZE,
                                    &s->memctl_block[i]);
    }
    /*
     * Unmapped blocks float: a read returns the bus's last data, FFFF after
     * the write of FFFF that mem_probe (F000:53B8) does before each
     * probe. Reading 0 there would size the memory above 16 MB at 16 MB
     * whatever is installed (201-Memory Error at the first missing block).
     */
    memory_region_init_io(&s->memctl_open_bus, obj, &periph_off_ops, s,
                          "compaq-xe-memctl-open-bus",
                          ((hwaddr)COMPAQ_XE_MEMCTL_MAPPABLE *
                           COMPAQ_XE_MEMCTL_BLOCK_SIZE) - 0x100000);
    memory_region_add_subregion_overlap(isa_address_space(isa), 0x100000,
                                        &s->memctl_open_bus, -1);

    if (!shadow_init(s, isa_address_space(isa), errp)) {
        return;
    }

    memory_region_init(&s->smram_root, obj, "compaq-xe-smram-root", 4 * GiB);
    memory_region_init_alias(&s->smram, obj, "compaq-xe-smram", s->ram, 0,
                             COMPAQ_XE_SHADOW_SEG_SIZE);
    memory_region_set_enabled(&s->smram, false);
    memory_region_add_subregion(&s->smram_root, COMPAQ_XE_SHADOW_BASE,
                                &s->smram);
    if (s->smm) {
        object_property_add_const_link(qdev_get_machine(), "smram",
                                       OBJECT(&s->smram_root));
    }

    /* paged registers are battery-backed; keep contents across resets */
    memset(s->paged, 0, sizeof(s->paged));
}

static int compaq_xe_chipset_post_load(void *opaque, int version_id)
{
    update_video_rom(opaque);
    update_memctl_map(opaque);
    update_shadow(opaque);
    update_periph(opaque);
    return 0;
}

static const VMStateDescription vmstate_compaq_xe_chipset = {
    .name = TYPE_COMPAQ_XE_CHIPSET,
    .version_id = 5,
    .minimum_version_id = 5,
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
        VMSTATE_BOOL(memctl_powered, CompaqXeChipsetState),
        VMSTATE_BOOL(warm, CompaqXeChipsetState),
        VMSTATE_UINT8(nmi_ctl, CompaqXeChipsetState),
        VMSTATE_UINT8_2DARRAY(cfg, CompaqXeChipsetState,
                              COMPAQ_XE_CFG_INDEXES, 4),
        VMSTATE_UINT16(irq_level, CompaqXeChipsetState),
        VMSTATE_TIMER_PTR(smi_countdown_timer, CompaqXeChipsetState),
        VMSTATE_INT64(smi_countdown_due, CompaqXeChipsetState),
        VMSTATE_TIMER_PTR(pm_sys_timer, CompaqXeChipsetState),
        VMSTATE_TIMER_PTR(pm_disp_timer, CompaqXeChipsetState),
        VMSTATE_BOOL(pm_sys_expired, CompaqXeChipsetState),
        VMSTATE_BOOL(pm_disp_expired, CompaqXeChipsetState),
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
    DEFINE_PROP_UINT8("board-id", CompaqXeChipsetState, board_id,
                      COMPAQ_XE_BOARD_ID_DEFAULT),
    DEFINE_PROP_UINT32("eisa-id", CompaqXeChipsetState, eisa_id,
                       COMPAQ_XE_EISA_ID_DEFAULT),
    DEFINE_PROP_BOOL("smm", CompaqXeChipsetState, smm, true),
    /* shortened to test the idle timers */
    DEFINE_PROP_UINT32("x-pm-minute-ms", CompaqXeChipsetState, pm_minute_ms,
                       60000),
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
