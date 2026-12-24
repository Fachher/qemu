/*
 * 3Com EtherLink III 3C509B (ISA) emulation
 *
 * Written from the "EtherLink III Parallel Tasking ... Drivers" technical
 * reference. Covered: ID sequence on the ports 1x0h, EEPROM, register
 * windows 0-6, programmed I/O FIFOs, interrupts, loopback, boot PROM window.
 * Not covered: Plug and Play, EISA mode, AUI/coax transceivers, early
 * receive (a frame becomes visible when it is complete).
 *
 * The delays that software has to respect are modelled: EEPROM accesses,
 * the reset time and the Command-in-Progress bit.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "qemu/datadir.h"
#include "qemu/error-report.h"
#include "qapi/error.h"
#include "exec/cpu-common.h"
#include "hw/isa/isa.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/loader.h"
#include "migration/vmstate.h"
#include "net/net.h"
#include "net/eth.h"
#include "qom/object.h"

#define TYPE_TC509 "3c509b"
OBJECT_DECLARE_SIMPLE_TYPE(TC509State, TC509)

#define EEPROM_WORDS    64
#define EEPROM_READ_NS  (162 * SCALE_US)
#define EEPROM_WRITE_NS (11 * SCALE_MS)
#define EEPROM_EWEN_NS  (60 * SCALE_US)
#define RESET_NS        (310 * SCALE_US)

#define TX_FIFO_MAX     32768
#define RX_FRAMES       32
#define RX_FRAME_MAX    1792
#define TX_STATUS_MAX   31
#define ID_PORTS        7           /* 100h-160h; 170h and 1F0h are IDE */
#define ROM_MAX         0x10000
#define ROM_PAGE        0x4000

/* EEPROM words */
#define EE_PRODUCT      0x03
#define EE_MANUFACTURER 0x07
#define EE_ADDRESS      0x08
#define EE_RESOURCE     0x09
#define EE_OEM_ADDR     0x0A
#define EE_SOFTINFO     0x0D
#define EE_CHECKSUM     0x0F
#define EE_INTERNAL     0x12
#define EE_CHECKSUM2    0x17

/* status register and the masks of the same layout */
#define ST_LATCH        0x01
#define ST_FAILURE      0x02
#define ST_TX_COMPLETE  0x04
#define ST_TX_AVAIL     0x08
#define ST_RX_COMPLETE  0x10
#define ST_RX_EARLY     0x20
#define ST_REQUESTED    0x40
#define ST_STATS        0x80
#define ST_BUSY         0x1000

#define CONFIG_POR      0x9F00      /* ISA, 10BASE-T only, internal VCO */
#define CONFIG_ENABLE   0x0001
#define CONFIG_RESET    0x0004

#define MEDIA_TP        0x8000
#define MEDIA_ALWAYS    0x2000
#define MEDIA_LINK      0x0800
#define MEDIA_LINK_EN   0x0080
#define MEDIA_WRITABLE  0x00CC

#define DIAG_LOOPBACK   0xF000
#define DIAG_FIFO_LOOP  0x1000      /* in front of the Ethernet controller */
#define DIAG_TX_ON      0x0800
#define DIAG_RX_ON      0x0400
#define DIAG_STATS_ON   0x0080
#define DIAG_REVISION   0x0004

#define FIFO_RX_UNDER   0x2000
#define FIFO_TX_OVER    0x0400

#define THRESHOLD_OFF   0x7FC

typedef enum { ID_WAIT, ID_COMMAND } IdState;

typedef struct {
    uint32_t len;
    uint32_t pos;
    uint8_t data[RX_FRAME_MAX];
} RxFrame;

struct TC509State {
    ISADevice parent_obj;

    MemoryRegion io;
    MemoryRegion id_io[ID_PORTS];
    MemoryRegion rom;
    MemoryRegion rom_window;
    NICState *nic;
    NICConf conf;
    qemu_irq irq[ISA_NUM_IRQS];

    uint32_t iobase;
    uint32_t irqnum;
    uint32_t rom_addr;
    char *romfile;
    uint32_t rom_size;

    uint16_t eeprom[EEPROM_WORDS];
    uint16_t ee_command, ee_data;
    bool ee_write_enable;
    int64_t ee_ready;
    int64_t reset_done;

    uint32_t id_state;
    uint32_t id_port;               /* 0 = none selected */
    uint32_t id_count;
    uint8_t id_value;
    uint8_t tag;
    bool active;

    uint8_t window;
    uint8_t busy_reads;
    uint16_t config, address, resource;
    uint16_t internal[2];
    uint8_t rom_page;
    uint8_t station[8];
    uint16_t media, diag, fifo_diag;
    uint8_t status;
    uint16_t int_mask, read_mask;
    uint8_t rx_filter;
    uint16_t rx_early, tx_avail, tx_start;
    int64_t timer_start;
    uint8_t stats[14];

    uint8_t tx_fifo[TX_FIFO_MAX];
    uint32_t tx_len;
    uint8_t tx_status[TX_STATUS_MAX];
    uint32_t tx_status_count;
    RxFrame rx[RX_FRAMES];
    uint32_t rx_head, rx_count;
};

static int64_t now(void)
{
    return qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
}

static uint32_t tc509_ram_size(TC509State *s)
{
    return 8192 << (s->internal[0] & 7 ? 2 : 0);
}

static uint32_t tc509_tx_size(TC509State *s)
{
    uint32_t ram = tc509_ram_size(s);

    switch (s->internal[1] & 3) {
    case 0:
        return ram / 8 * 3;
    case 1:
        return ram / 4;
    default:
        return ram / 2;
    }
}

static uint32_t tc509_tx_free(TC509State *s)
{
    uint32_t size = tc509_tx_size(s) - 4;

    return s->tx_len < size ? size - s->tx_len : 0;
}

static uint32_t tc509_rx_free(TC509State *s)
{
    uint32_t size = tc509_ram_size(s) - tc509_tx_size(s) - 4;
    uint32_t used = 0;

    for (uint32_t i = 0; i < s->rx_count; i++) {
        RxFrame *f = &s->rx[(s->rx_head + i) % RX_FRAMES];
        used += ROUND_UP(f->len, 4) + 4;
    }
    return used < size ? size - used : 0;
}

/* Status without latch and Command-in-Progress, before the read zero mask */
static uint8_t tc509_reasons(TC509State *s)
{
    uint8_t reasons = s->status & (ST_TX_AVAIL | ST_REQUESTED);

    if (s->fifo_diag & (FIFO_RX_UNDER | FIFO_TX_OVER)) {
        reasons |= ST_FAILURE;
    }
    if (s->tx_status_count) {
        reasons |= ST_TX_COMPLETE;
    }
    if (s->rx_count) {
        reasons |= ST_RX_COMPLETE;
    }
    for (int i = 0; i < 10; i++) {
        static const uint8_t limit[] = { 8, 8, 32, 32, 128, 128, 128, 128, 128,
                                         0 };
        if (limit[i] && s->stats[i] >= limit[i]) {
            reasons |= ST_STATS;
        }
    }
    if (s->stats[11] >= 0xE0 || s->stats[13] >= 0xE0) {
        reasons |= ST_STATS;
    }
    return reasons;
}

static void tc509_update_irq(TC509State *s)
{
    int line = s->resource >> 12;
    bool level;

    if (tc509_tx_free(s) > s->tx_avail && s->tx_avail <= RX_FRAME_MAX) {
        s->status |= ST_TX_AVAIL;
    }
    if (!(s->status & ST_LATCH) &&
        (tc509_reasons(s) & s->read_mask & s->int_mask)) {
        s->status |= ST_LATCH;
        s->timer_start = now();
    }
    level = (s->status & ST_LATCH) && s->active && s->window != 0 &&
            (s->config & CONFIG_ENABLE);
    for (int i = 0; i < ISA_NUM_IRQS; i++) {
        if (s->irq[i]) {
            qemu_set_irq(s->irq[i], level && i == line);
        }
    }
}

static void tc509_update_mapping(TC509State *s)
{
    uint32_t base = 0x200 + (s->address & 0x1F) * 0x10;
    uint32_t rom_code = (s->address >> 8) & 0xF;
    uint32_t rom_size = 0x2000 << ((s->address >> 12) & 3);
    uint32_t rom_base = 0xC0000 + rom_code * 0x2000;

    memory_region_transaction_begin();
    /* 1Fh is EISA slot addressing */
    memory_region_set_enabled(&s->io, s->active && base <= 0x3E0);
    memory_region_set_address(&s->io, base);

    memory_region_set_enabled(&s->rom_window, s->rom_size && rom_code);
    memory_region_set_address(&s->rom_window,
                              QEMU_ALIGN_DOWN(rom_base,
                                              MIN(rom_size, ROM_PAGE)));
    memory_region_set_size(&s->rom_window, MIN(rom_size, ROM_PAGE));
    memory_region_set_alias_offset(&s->rom_window, rom_size > ROM_PAGE ?
                                   s->rom_page * ROM_PAGE : 0);
    memory_region_transaction_commit();
}

static void tc509_tx_reset(TC509State *s)
{
    s->tx_len = 0;
    s->tx_status_count = 0;
    s->tx_avail = THRESHOLD_OFF;
    s->tx_start = THRESHOLD_OFF;
    s->diag &= ~DIAG_TX_ON;
    s->fifo_diag &= ~FIFO_TX_OVER;
    s->status &= ~ST_TX_AVAIL;
}

static void tc509_rx_reset(TC509State *s)
{
    s->rx_head = 0;
    s->rx_count = 0;
    s->rx_filter = 0;
    s->rx_early = THRESHOLD_OFF;
    s->diag &= ~DIAG_RX_ON;
    s->fifo_diag &= ~FIFO_RX_UNDER;
}

/* Power-on state: everything comes from the EEPROM, card not activated */
static void tc509_global_reset(TC509State *s)
{
    s->reset_done = now() + RESET_NS;
    s->ee_ready = s->reset_done;
    s->ee_command = 0;
    s->ee_data = 0;
    s->ee_write_enable = false;
    s->id_state = ID_WAIT;
    s->id_port = 0;
    s->id_count = 0;
    s->tag = 0;
    s->active = false;
    s->window = 0;
    s->busy_reads = 0;
    s->config = CONFIG_POR;
    s->address = s->eeprom[EE_ADDRESS] & 0xFF1F;
    s->resource = s->eeprom[EE_RESOURCE];
    s->internal[0] = s->eeprom[EE_INTERNAL] & 0x0037;
    s->internal[1] = s->eeprom[EE_INTERNAL + 1] & 0x000F;
    s->rom_page = 0;
    memset(s->station, 0, sizeof(s->station));
    s->media = 0;
    s->diag = 0;
    s->fifo_diag = 0;
    s->status = 0;
    s->int_mask = 0;
    s->read_mask = 0;
    s->timer_start = now();
    memset(s->stats, 0, sizeof(s->stats));
    tc509_tx_reset(s);
    tc509_rx_reset(s);
    tc509_update_mapping(s);
    tc509_update_irq(s);
}

static void tc509_count(TC509State *s, int frames, int bytes, uint32_t len)
{
    if (!(s->diag & DIAG_STATS_ON)) {
        return;
    }
    s->stats[frames]++;
    stw_le_p(&s->stats[bytes], lduw_le_p(&s->stats[bytes]) + len);
}

static bool tc509_can_receive(NetClientState *nc)
{
    TC509State *s = qemu_get_nic_opaque(nc);

    return !(s->diag & DIAG_RX_ON) ||
           (s->rx_count < RX_FRAMES && tc509_rx_free(s) >= 1520);
}

static bool tc509_accepts(TC509State *s, const uint8_t *buf)
{
    if (s->rx_filter & 8) {
        return true;
    }
    if (is_broadcast_ether_addr(buf)) {
        return s->rx_filter & (4 | 2);
    }
    if (is_multicast_ether_addr(buf)) {
        return s->rx_filter & 2;
    }
    return (s->rx_filter & 1) && !memcmp(buf, s->station, ETH_ALEN);
}

static void tc509_queue_frame(TC509State *s, const uint8_t *buf, size_t size)
{
    RxFrame *f;
    bool fifo_loop = s->diag & DIAG_FIFO_LOOP;
    size_t len = fifo_loop ? size : MAX(size, ETH_ZLEN);

    if (!fifo_loop && (!(s->diag & DIAG_RX_ON) || size < ETH_HLEN ||
                       size > 1514 || !tc509_accepts(s, buf))) {
        return;
    }
    if (size > RX_FRAME_MAX || s->rx_count == RX_FRAMES ||
        tc509_rx_free(s) < len + 4) {
        return;
    }
    f = &s->rx[(s->rx_head + s->rx_count++) % RX_FRAMES];
    memset(f->data, 0, sizeof(f->data));
    memcpy(f->data, buf, size);
    f->len = len;
    f->pos = 0;
    tc509_count(s, 7, 10, len);
    tc509_update_irq(s);
}

static ssize_t tc509_receive(NetClientState *nc, const uint8_t *buf,
                             size_t size)
{
    TC509State *s = qemu_get_nic_opaque(nc);

    if (!(s->diag & DIAG_LOOPBACK) && (s->media & MEDIA_LINK_EN)) {
        tc509_queue_frame(s, buf, size);
    }
    return size;
}

static void tc509_transmit(TC509State *s)
{
    while ((s->diag & DIAG_TX_ON) && s->tx_len >= 4) {
        uint16_t preamble = lduw_le_p(s->tx_fifo);
        uint32_t len = preamble & 0x7FF;
        uint32_t total = 4 + ROUND_UP(len, 4);
        uint8_t frame[2048] = { 0 };

        if (s->tx_len < total) {
            break;
        }
        memcpy(frame, s->tx_fifo + 4, len);
        s->tx_len -= total;
        memmove(s->tx_fifo, s->tx_fifo + total, s->tx_len);
        if (!(s->diag & DIAG_FIFO_LOOP)) {
            len = MAX(len, ETH_ZLEN);
        }
        if (s->diag & DIAG_LOOPBACK) {
            tc509_queue_frame(s, frame, len);
        } else if (s->media & MEDIA_LINK_EN) {
            qemu_send_packet(qemu_get_queue(s->nic), frame, len);
        }
        tc509_count(s, 6, 12, len);
        if ((preamble & 0x8000) && s->tx_status_count < TX_STATUS_MAX) {
            s->tx_status[s->tx_status_count++] = 0xC0;
        }
    }
    tc509_update_irq(s);
}

static void tc509_tx_byte(TC509State *s, uint8_t value)
{
    if (s->tx_len >= tc509_tx_size(s)) {
        s->fifo_diag |= FIFO_TX_OVER;
        qemu_log_mask(LOG_GUEST_ERROR, "3c509b: TX FIFO overrun\n");
        return;
    }
    s->tx_fifo[s->tx_len++] = value;
}

static uint8_t tc509_rx_byte(TC509State *s)
{
    RxFrame *f = &s->rx[s->rx_head];

    if (!s->rx_count || f->pos >= ROUND_UP(f->len, 4)) {
        s->fifo_diag |= FIFO_RX_UNDER;
        qemu_log_mask(LOG_GUEST_ERROR, "3c509b: RX FIFO underrun\n");
        return 0xFF;
    }
    return f->data[f->pos++];
}

static void tc509_ee_command(TC509State *s, uint8_t command)
{
    uint8_t addr = command & 0x3F;
    int64_t duration = EEPROM_WRITE_NS;

    if (now() < s->ee_ready) {
        qemu_log_mask(LOG_GUEST_ERROR, "3c509b: EEPROM command while busy\n");
        return;
    }
    s->ee_command = command;
    switch (command >> 6) {
    case 2:
        s->ee_data = s->eeprom[addr];
        duration = EEPROM_READ_NS;
        break;
    case 1:
        if (s->ee_write_enable) {
            s->eeprom[addr] &= s->ee_data;
        }
        s->ee_write_enable = false;
        break;
    case 3:
        if (s->ee_write_enable) {
            s->eeprom[addr] = 0xFFFF;
        }
        s->ee_write_enable = false;
        break;
    default:
        if ((addr >> 4) == 3 || (addr >> 4) == 0) {
            s->ee_write_enable = (addr >> 4) == 3;
            duration = EEPROM_EWEN_NS;
        } else {
            qemu_log_mask(LOG_UNIMP, "3c509b: EEPROM command %02x\n", command);
        }
        break;
    }
    s->ee_ready = now() + duration;
}

static void tc509_command(TC509State *s, uint16_t value)
{
    uint16_t arg = value & 0x7FF;

    if (s->busy_reads) {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "3c509b: command %04x while one is in progress\n", value);
        return;
    }
    switch (value >> 11) {
    case 0:
        if (!(arg & 0x10)) {
            tc509_global_reset(s);
        } else {
            tc509_tx_reset(s);
            tc509_rx_reset(s);
        }
        return;
    case 1:
        s->window = arg & 7;
        break;
    case 2:                         /* coax transceiver on, off */
    case 23:
    case 27:                        /* power management */
    case 28:
    case 29:
        break;
    case 3:
        s->diag &= ~DIAG_RX_ON;
        break;
    case 4:
        s->diag |= DIAG_RX_ON;
        qemu_flush_queued_packets(qemu_get_queue(s->nic));
        break;
    case 5:
        tc509_rx_reset(s);
        s->busy_reads = 2;
        break;
    case 8:
        if (s->rx_count) {
            s->rx_head = (s->rx_head + 1) % RX_FRAMES;
            s->rx_count--;
        }
        s->busy_reads = 2;
        qemu_flush_queued_packets(qemu_get_queue(s->nic));
        break;
    case 9:
        s->diag |= DIAG_TX_ON;
        tc509_transmit(s);
        break;
    case 10:
        s->diag &= ~DIAG_TX_ON;
        break;
    case 11:
        tc509_tx_reset(s);
        s->busy_reads = 2;
        break;
    case 12:
        s->status |= ST_REQUESTED;
        break;
    case 13:
        s->status &= ~(arg & (ST_LATCH | ST_TX_AVAIL | ST_REQUESTED));
        if (arg & ST_TX_AVAIL) {
            s->tx_avail = THRESHOLD_OFF;
        }
        break;
    case 14:
        s->int_mask = arg & 0xFE;
        break;
    case 15:
        s->read_mask = arg & 0xFE;
        break;
    case 16:
        s->rx_filter = arg & 0xF;
        break;
    case 17:
        s->rx_early = arg & 0x7FC;
        break;
    case 18:
        s->tx_avail = arg & 0x7FC;
        break;
    case 19:
        s->tx_start = arg & 0x7FC;
        break;
    case 21:
        s->diag |= DIAG_STATS_ON;
        break;
    case 22:
        s->diag &= ~DIAG_STATS_ON;
        break;
    default:
        qemu_log_mask(LOG_UNIMP, "3c509b: command %04x\n", value);
        break;
    }
    tc509_update_irq(s);
}

static uint16_t tc509_read_window(TC509State *s, unsigned reg)
{
    RxFrame *f = &s->rx[s->rx_head];
    int64_t ticks;

    switch (s->window << 4 | reg) {
    case 0x00:
        return s->eeprom[EE_MANUFACTURER];
    case 0x02:
        return s->eeprom[EE_PRODUCT];
    case 0x04:
        return s->config;
    case 0x06:
        return s->address;
    case 0x08:
        return s->resource;
    case 0x0A:
        return (now() < s->ee_ready ? 0x8000 : 0) | s->tag << 8 | s->ee_command;
    case 0x0C:
        return now() < s->ee_ready ? 0xFFFF : s->ee_data;
    case 0x18:
        return s->rx_count ? (f->len - f->pos) & 0x7FF : 0x8000;
    case 0x1A:
        ticks = MIN((now() - s->timer_start) / 3200, 255);
        return (s->tx_status_count ? s->tx_status[0] << 8 : 0) | ticks;
    case 0x1C:
        return tc509_tx_free(s) & ~3;
    case 0x20 ... 0x26:
        return lduw_le_p(&s->station[reg]);
    case 0x30:
        return s->internal[0];
    case 0x32:
        return s->internal[1];
    case 0x34:
        return s->rom_page << 8;
    case 0x3A:
        return tc509_rx_free(s);
    case 0x3C:
        return tc509_tx_free(s);
    case 0x44:
        return s->fifo_diag;
    case 0x46:
        return s->diag | DIAG_REVISION;
    case 0x4A:
        return s->media | MEDIA_TP | MEDIA_ALWAYS |
               ((s->media & MEDIA_LINK_EN) &&
                !qemu_get_queue(s->nic)->link_down &&
                qemu_get_queue(s->nic)->peer ? MEDIA_LINK : 0);
    case 0x50:
        return s->tx_start;
    case 0x52:
        return s->tx_avail;
    case 0x56:
        return s->rx_early;
    case 0x58:
        return s->rx_filter;
    case 0x5A:
        return s->int_mask;
    case 0x5C:
        return s->read_mask;
    default:
        return 0;
    }
}

static uint64_t tc509_io_read(void *opaque, hwaddr addr, unsigned size)
{
    TC509State *s = opaque;
    uint16_t value;

    if (now() < s->reset_done) {
        return MAKE_64BIT_MASK(0, size * 8);
    }
    if (addr >= 0x0E) {
        value = (tc509_reasons(s) & s->read_mask) | (s->status & ST_LATCH) |
                s->window << 13;
        if (s->busy_reads) {
            value |= ST_BUSY;
            if (size == 2 || addr == 0x0F) {
                s->busy_reads--;
            }
        }
    } else if (s->window == 1 && addr < 4) {
        value = tc509_rx_byte(s);
        if (size == 2) {
            value |= tc509_rx_byte(s) << 8;
        }
        tc509_update_irq(s);
        return value;
    } else if (s->window == 6) {
        value = s->stats[addr];
        s->stats[addr] = 0;
        if (size == 2 && addr + 1 < sizeof(s->stats)) {
            value |= s->stats[addr + 1] << 8;
            s->stats[addr + 1] = 0;
        }
        tc509_update_irq(s);
        return value;
    } else {
        value = tc509_read_window(s, addr & ~1);
    }
    if (size == 1) {
        value = addr & 1 ? value >> 8 : value & 0xFF;
    }
    return value;
}

static void tc509_write_window(TC509State *s, unsigned reg, uint16_t value,
                               uint16_t mask)
{
#define MERGE(old, writable) \
    (((old) & ~(mask & (writable))) | (value & mask & (writable)))

    switch (s->window << 4 | reg) {
    case 0x04:
        if (value & mask & CONFIG_RESET) {
            tc509_global_reset(s);
            return;
        }
        s->config = MERGE(s->config, CONFIG_ENABLE);
        break;
    case 0x06:
        s->address = MERGE(s->address, 0xFF1F);
        tc509_update_mapping(s);
        break;
    case 0x08:
        s->resource = MERGE(s->resource, 0xFFFF);
        break;
    case 0x0A:
        if (mask & 0xFF) {
            tc509_ee_command(s, value);
        }
        break;
    case 0x0C:
        s->ee_data = MERGE(s->ee_data, 0xFFFF);
        break;
    case 0x1A:
        if ((mask & 0xFF00) && s->tx_status_count) {
            memmove(s->tx_status, s->tx_status + 1, --s->tx_status_count);
        }
        break;
    case 0x20 ... 0x26:
        stw_le_p(&s->station[reg], MERGE(lduw_le_p(&s->station[reg]), 0xFFFF));
        break;
    case 0x30:
        s->internal[0] = MERGE(s->internal[0], 0x0037);
        break;
    case 0x32:
        s->internal[1] = MERGE(s->internal[1], 0x000F);
        break;
    case 0x34:
        if (mask & 0xFF00) {
            s->rom_page = (value >> 8) & 3;
            tc509_update_mapping(s);
        }
        break;
    case 0x44:
        s->fifo_diag = MERGE(s->fifo_diag, FIFO_RX_UNDER | FIFO_TX_OVER);
        break;
    case 0x46:
        s->diag = MERGE(s->diag, DIAG_LOOPBACK);
        break;
    case 0x4A:
        s->media = MERGE(s->media, MEDIA_WRITABLE);
        break;
    default:
        qemu_log_mask(LOG_GUEST_ERROR, "3c509b: write %04x to window %d, %x\n",
                      value, s->window, reg);
        break;
    }
    tc509_update_irq(s);
#undef MERGE
}

static void tc509_io_write(void *opaque, hwaddr addr, uint64_t value,
                           unsigned size)
{
    TC509State *s = opaque;

    if (now() < s->reset_done) {
        qemu_log_mask(LOG_GUEST_ERROR, "3c509b: access during the reset\n");
        return;
    }
    if (addr >= 0x0E) {
        if (size == 2) {
            tc509_command(s, value);
        } else if (addr == 0x0F) {
            tc509_command(s, value << 8);
        }
    } else if (s->window == 1 && addr < 4) {
        tc509_tx_byte(s, value);
        if (size == 2) {
            tc509_tx_byte(s, value >> 8);
        }
        tc509_transmit(s);
    } else if (s->window == 6) {
        s->stats[addr] += value;
        if (size == 2 && addr + 1 < sizeof(s->stats)) {
            s->stats[addr + 1] += value >> 8;
        }
        tc509_update_irq(s);
    } else if (size == 1 && (addr & 1)) {
        tc509_write_window(s, addr & ~1, value << 8, 0xFF00);
    } else {
        tc509_write_window(s, addr & ~1, value, size == 2 ? 0xFFFF : 0x00FF);
    }
}

static const MemoryRegionOps tc509_io_ops = {
    .read = tc509_io_read,
    .write = tc509_io_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .impl = { .min_access_size = 1, .max_access_size = 2 },
    .valid = { .min_access_size = 1, .max_access_size = 4, .unaligned = true },
};

static void tc509_id_command(TC509State *s, uint8_t value)
{
    switch (value) {
    case 0x80 ... 0xBF:
        tc509_ee_command(s, value);
        return;
    case 0xC0 ... 0xCF:
        tc509_global_reset(s);
        return;
    case 0xD0:
        s->tag = 0;
        return;
    case 0xD1 ... 0xD7:
        if (!s->tag) {
            s->tag = value & 7;
        }
        return;
    case 0xD8 ... 0xDF:
        if (s->tag == (value & 7)) {
            return;
        }
        break;
    case 0xE0 ... 0xFE:
        s->address = (s->address & ~0x1F) | (value & 0x1F);
        /* fall through */
    case 0xFF:
        s->active = true;
        tc509_update_mapping(s);
        break;
    }
    s->id_state = ID_WAIT;
    s->id_count = 0;
}

static uint64_t tc509_id_read(void *opaque, hwaddr addr, unsigned size)
{
    MemoryRegion *mr = opaque;
    TC509State *s = TC509(memory_region_owner(mr));
    uint64_t value = MAKE_64BIT_MASK(0, size * 8);

    if (mr->addr != s->id_port || s->id_state != ID_COMMAND || s->tag) {
        return value;
    }
    if (now() < s->ee_ready) {
        qemu_log_mask(LOG_GUEST_ERROR, "3c509b: ID read before EEPROM ready\n");
        return value;
    }
    if (!(s->ee_data & 0x8000)) {
        value &= ~1ULL;
    }
    s->ee_data <<= 1;
    return value;
}

static void tc509_id_write(void *opaque, hwaddr addr, uint64_t data,
                           unsigned size)
{
    MemoryRegion *mr = opaque;
    TC509State *s = TC509(memory_region_owner(mr));
    uint8_t value = data;

    if (now() < s->reset_done) {
        return;
    }
    if (value == 0 && (s->id_state == ID_WAIT || mr->addr == s->id_port)) {
        s->id_port = mr->addr;
        s->id_state = ID_WAIT;
        s->id_count = 0;
        s->id_value = 0xFF;
        return;
    }
    if (mr->addr != s->id_port) {
        return;
    }
    if (s->id_state == ID_COMMAND) {
        tc509_id_command(s, value);
        return;
    }
    if (value != s->id_value) {
        s->id_count = 0;
        s->id_value = 0xFF;
        return;
    }
    s->id_value = value << 1 ^ (value & 0x80 ? 0xCF : 0);
    if (++s->id_count == 255) {
        s->id_state = ID_COMMAND;
    }
}

static const MemoryRegionOps tc509_id_ops = {
    .read = tc509_id_read,
    .write = tc509_id_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .impl = { .min_access_size = 1, .max_access_size = 2 },
};

static void tc509_link_status(NetClientState *nc)
{
}

static NetClientInfo tc509_net_info = {
    .type = NET_CLIENT_DRIVER_NIC,
    .size = sizeof(NICState),
    .can_receive = tc509_can_receive,
    .receive = tc509_receive,
    .link_status_changed = tc509_link_status,
};

static void tc509_reset(DeviceState *dev)
{
    TC509State *s = TC509(dev);

    tc509_global_reset(s);
}

/*
 * Contents of a real 3C509B-Combo in ISA mode; the caller fills in
 * the station address and the checksums.
 */
static void tc509_init_eeprom(TC509State *s)
{
    static const uint16_t image[] = {
        [EE_PRODUCT] = 0x9450, 0xC050, 0x0036, 0x5A42,
        [EE_MANUFACTURER] = 0x6D50,
        [EE_SOFTINFO] = 0x3F20,
        [0x10] = 0x2083,
        [EE_INTERNAL] = 0x0000, 0x0004, 0x0001,
        /* Plug and Play resource data; 1Ah-1Ch: address and checksum */
        [0x18] = 0x6D50, 0x9450, 0, 0, 0x0A00, 0x1010, 0x1982, 0x3300,
        0x6F43, 0x206D, 0x4333, 0x3035, 0x4239, 0x4520, 0x6874, 0x7265,
        0x694C, 0x6B6E, 0x4920, 0x4949, 0x5015, 0x506D, 0x0294, 0x411C,
        0x80D0, 0x22F7, 0x9EA8, 0x0147, 0x0210, 0x03E0, 0x1010, 0x3879,
    };
    const uint8_t *mac = s->conf.macaddr.a;
    uint16_t sum = 0;
    uint8_t lfsr = 0x6A;

    memcpy(s->eeprom, image, sizeof(image));
    for (int i = 0; i < 3; i++) {
        s->eeprom[i] = s->eeprom[EE_OEM_ADDR + i] = lduw_be_p(mac + i * 2);
    }
    s->eeprom[EE_ADDRESS] = (s->iobase - 0x200) >> 4;
    if (s->rom_size) {
        s->eeprom[EE_ADDRESS] |= ((s->rom_addr - 0xC0000) / 0x2000) << 8 |
                                 (ctz32(s->rom_size) - 13) << 12;
    }
    s->eeprom[EE_RESOURCE] = s->irqnum << 12;
    for (int i = 0; i < EE_CHECKSUM; i++) {
        uint16_t w = s->eeprom[i];
        uint8_t x = w ^ w >> 8;

        sum ^= i == EE_ADDRESS || i == EE_RESOURCE || i == EE_SOFTINFO ?
               x : x << 8;
    }
    s->eeprom[EE_CHECKSUM] = sum;

    s->eeprom[0x1A] = mac[4] << 8 | mac[5];
    s->eeprom[0x1B] = mac[2] << 8 | mac[3];
    for (int i = 0; i < 64; i++) {
        bool bit = s->eeprom[0x18 + i / 16] >> (i % 16) & 1;

        lfsr = lfsr >> 1 | ((lfsr ^ lfsr >> 1 ^ bit) & 1) << 7;
    }
    s->eeprom[0x1C] |= lfsr;
    sum = 0;
    for (int i = 0x10; i < EEPROM_WORDS; i++) {
        uint8_t x = s->eeprom[i] ^ s->eeprom[i] >> 8;

        /* from 18h on a real card, the manual says 20h */
        if (i <= 0x12 || i >= 0x18) {
            sum ^= x << 8;
        } else if (i <= 0x16) {
            sum ^= x;
        }
    }
    s->eeprom[EE_CHECKSUM2] = sum;
}

static bool tc509_load_rom(TC509State *s, Error **errp)
{
    g_autofree char *path = NULL;
    int64_t size;

    if (!s->romfile || !*s->romfile) {
        return true;
    }
    path = qemu_find_file(QEMU_FILE_TYPE_BIOS, s->romfile);
    size = path ? get_image_size(path, NULL) : -1;
    if (size < 0x2000 || size > ROM_MAX || !is_power_of_2(size)) {
        error_setg(errp, "%s: missing, or not 8, 16, 32 or 64 KB", s->romfile);
        return false;
    }
    if (s->rom_addr < 0xC2000 || s->rom_addr > 0xDE000 ||
        s->rom_addr % 0x2000) {
        error_setg(errp, "romaddr must be C2000-DE000 in steps of 2000");
        return false;
    }
    if (load_image_size(path, memory_region_get_ram_ptr(&s->rom), size) !=
        size) {
        error_setg(errp, "cannot read %s", s->romfile);
        return false;
    }
    s->rom_size = size;
    return true;
}

static void tc509_realize(DeviceState *dev, Error **errp)
{
    ISADevice *isadev = ISA_DEVICE(dev);
    TC509State *s = TC509(dev);

    if (s->iobase < 0x200 || s->iobase > 0x3E0 || s->iobase % 0x10) {
        error_setg(errp, "iobase must be 200-3E0 in steps of 10");
        return;
    }
    if (s->irqnum >= ISA_NUM_IRQS) {
        error_setg(errp, "irq must be below %d", ISA_NUM_IRQS);
        return;
    }
    if (!memory_region_init_rom(&s->rom, OBJECT(dev), "3c509b.rom", ROM_MAX,
                                errp) || !tc509_load_rom(s, errp)) {
        return;
    }
    qemu_macaddr_default_if_unset(&s->conf.macaddr);
    tc509_init_eeprom(s);

    memory_region_init_io(&s->io, OBJECT(dev), &tc509_io_ops, s, "3c509b", 16);
    isa_register_ioport(isadev, &s->io, s->iobase);
    for (int i = 0; i < ID_PORTS; i++) {
        memory_region_init_io(&s->id_io[i], OBJECT(dev), &tc509_id_ops,
                              &s->id_io[i], "3c509b-id", 1);
        isa_register_ioport(isadev, &s->id_io[i], 0x100 + i * 0x10);
    }
    memory_region_init_alias(&s->rom_window, OBJECT(dev), "3c509b.window",
                             &s->rom, 0, 0x2000);
    memory_region_add_subregion_overlap(isa_address_space(isadev), 0xC8000,
                                        &s->rom_window, 2);
    for (int i = 0; i < ISA_NUM_IRQS; i++) {
        if (0x9EA8 >> i & 1) {      /* 3, 5, 7, 9-12, 15 */
            s->irq[i] = isa_get_irq(isadev, i);
        }
    }
    s->nic = qemu_new_nic(&tc509_net_info, &s->conf,
                          object_get_typename(OBJECT(dev)), dev->id,
                          &dev->mem_reentrancy_guard, s);
    qemu_format_nic_info_str(qemu_get_queue(s->nic), s->conf.macaddr.a);
}

static const Property tc509_properties[] = {
    DEFINE_PROP_UINT32("iobase", TC509State, iobase, 0x300),
    DEFINE_PROP_UINT32("irq", TC509State, irqnum, 11),
    DEFINE_PROP_UINT32("romaddr", TC509State, rom_addr, 0xC8000),
    DEFINE_PROP_STRING("romfile", TC509State, romfile),
    DEFINE_NIC_PROPERTIES(TC509State, conf),
};

static const VMStateDescription tc509_vmstate = {
    .name = "3c509b",
    .unmigratable = 1,
};

static void tc509_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->desc = "3Com EtherLink III 3C509B (ISA)";
    dc->realize = tc509_realize;
    dc->vmsd = &tc509_vmstate;
    device_class_set_legacy_reset(dc, tc509_reset);
    device_class_set_props(dc, tc509_properties);
    set_bit(DEVICE_CATEGORY_NETWORK, dc->categories);
}

static const TypeInfo tc509_info = {
    .name = TYPE_TC509,
    .parent = TYPE_ISA_DEVICE,
    .instance_size = sizeof(TC509State),
    .class_init = tc509_class_init,
};

static void tc509_register_types(void)
{
    type_register_static(&tc509_info);
}

type_init(tc509_register_types)
