/*
 * Compaq Deskpro XE 466 system board chipset (proprietary ASIC)
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_MISC_COMPAQ_XE_CHIPSET_H
#define HW_MISC_COMPAQ_XE_CHIPSET_H

#include "hw/isa/isa.h"
#include "qom/object.h"
#include "hw/rtc/mc146818rtc.h"

#define TYPE_COMPAQ_XE_CHIPSET "compaq-xe-chipset"
OBJECT_DECLARE_SIMPLE_TYPE(CompaqXeChipsetState, COMPAQ_XE_CHIPSET)

#define COMPAQ_XE_PAGED_REGS    512     /* 0x800-0x803 data, 0x820 bank */
#define COMPAQ_XE_BOARD_BASE    0xC40   /* system board + EISA slot 0 */
#define COMPAQ_XE_BOARD_SIZE    0xC0    /* 0xC40-0xCFF */
#define COMPAQ_XE_WINDOW_BASE   0x878   /* memory/DMA window control */
#define COMPAQ_XE_WINDOW_SIZE   4
#define COMPAQ_XE_POST_BASE     0x84    /* POST checkpoint ports */
#define COMPAQ_XE_POST_SIZE     2

/* 0xC6F bit 5: on-board QVision BIOS (system ROM E000:0000-7FFF) at C0000 */
#define COMPAQ_XE_REG_VIDEO_CTL     0xC6F
#define COMPAQ_XE_VIDEO_ROM_MAP     0x20
#define COMPAQ_XE_VIDEO_ROM_BASE    0xC0000
#define COMPAQ_XE_VIDEO_ROM_SIZE    0x8000

/*
 * 0x878: RAM relocation register (memory-mapped at 80C00000h on the
 * Deskpro 386; the INT 15h/87h block move redirects it to this port)
 */
/*
 * EISA extended NMI control 0x461 and software NMI port 0x462: with bit 1 of
 * 0x461 set, a write to 0x462 raises an NMI. POST uses it to check that the
 * processor takes NMIs (F000:6C42, error 183 otherwise).
 */
#define COMPAQ_XE_NMI_BASE          0x461
#define COMPAQ_XE_NMI_SIZE          2
#define COMPAQ_XE_NMI_SW_ENABLE     0x02

/*
 * Read-only identification, measured on a Deskpro XE 466 (NVDUMP,
 * hwtest/results/2026-12-16-nvdump.txt in the bios-remake repo):
 * board ID 0xC7C = 4Ch, EISA product ID 0xC80-0xC83 = 8E 11 FF 4C
 * ("CPQFF4C"). INT 15h AX=E800h returns 0xC7C & F4h in BX; ROMPaq's
 * CPQRED2 driver matches that against its system table (44h = GEMSTON).
 */
#define COMPAQ_XE_REG_BOARD_ID      0xC7C
#define COMPAQ_XE_REG_EISA_ID       0xC80
#define COMPAQ_XE_BOARD_ID_DEFAULT  0x4C
#define COMPAQ_XE_EISA_ID_DEFAULT   0x4CFF118E  /* bytes C80h..C83h */

/* bit 0 = IRQ12 from the mouse, bit 3 = IDE DMA; bits 7, 6 and 4 read as 1 */
#define COMPAQ_XE_REG_IDE_DMA       0xC6D
#define COMPAQ_XE_IDE_DMA_ONES      0xD0

/*
 * EISA slot 0 indexed configuration: 0xC94 selects the register file, whose
 * four bytes appear at 0xC98-0xC9B. Index 3 controls the on-board
 * peripherals: 0xC98 bit 0 = diskette controller enabled, 0xC99 bit 0 = IDE
 * enabled (bit 1 = secondary address). POST disables each controller and
 * probes its ports for another one (F000:2333 diskette, F000:3F8A IDE:
 * 1771-Primary Disk Port Address Assignment Conflict).
 */
#define COMPAQ_XE_REG_CFG_INDEX     0xC94
#define COMPAQ_XE_REG_CFG_DATA      0xC98
#define COMPAQ_XE_CFG_INDEXES       8
#define COMPAQ_XE_CFG_PERIPH        3
#define COMPAQ_XE_PERIPH_FDC_ON     0x01    /* byte 0 */
#define COMPAQ_XE_PERIPH_IDE_ON     0x01    /* byte 1 */
/*
 * Index 0/1: on-board serial ports A/B, index 2: on-board parallel port.
 * Bytes 0-1 hold the I/O base, byte 3 bit 0 enables the port. POST
 * switches a port off and probes its address to detect a conflicting card
 * (1151-1154, 401-403), so a disabled port must float.
 */
#define COMPAQ_XE_CFG_SERIAL0       0
#define COMPAQ_XE_CFG_PARALLEL      2
#define COMPAQ_XE_PORT_ENABLE       0x01    /* byte 3 */

#define COMPAQ_XE_REG_RELOC         0x878
#define COMPAQ_XE_REG_CACHE_CTRL    0x87A   /* bit 6 = cache on */
#define COMPAQ_XE_RELOC_READ_ROM    0x01    /* 1: E0000-FFFFF reads ROM */
#define COMPAQ_XE_RELOC_WRITE       0x02    /* 1: shadow RAM writable */
/*
 * 1: the E0000-EFFFF half of the shadow RAM is switched off (reads float to
 * FF, measured under DOS); 0: it is mapped and writable. POST clears it only
 * to copy the video BIOS there (F000:17FF).
 */
#define COMPAQ_XE_RELOC_E000_OFF    0x08
#define COMPAQ_XE_SHADOW_BASE       0xE0000
#define COMPAQ_XE_SHADOW_SEG_SIZE   0x10000
#define COMPAQ_XE_SHADOW_SEGS       2       /* E000, F000 */

/*
 * Memory controller address translation: every logical 128 KB block maps to
 * a 128 KB block of one 4 MB DRAM bank. With 0xC62 bit 1 set, a memory write
 * to a block at an offset with bit 2 clear latches the entry in 0xC60/0xC61
 * for that block; a write with bit 2 set (POST uses +04h, +104h, +10Ch)
 * loads the block's current entry into 0xC60/0xC61 instead. On the real
 * machine a memory read in program mode does the same.
 *
 * Entry (measured on the real machine): bits 11-8 = bank (0 = first bank,
 * then F, E, D, ...), bits 4-0 = block inside the bank. 0xA000 is written to
 * blocks without memory (bit 13 = unmapped, assumed). Bit 7 is set on the
 * block C0000 entry that shows the shadowed video BIOS and transiently on
 * E0000: taken as write protection. Bit 15 is set while sizing and testing
 * memory; its meaning is unknown and it is ignored.
 */
#define COMPAQ_XE_REG_MEMCTL_DATA   0xC60
#define COMPAQ_XE_REG_MEMCTL_CTL    0xC62
#define COMPAQ_XE_MEMCTL_PROGRAM    0x02
#define COMPAQ_XE_MEMCTL_CTL_ONES   0xFC    /* bits 7-2 read as 1 */
#define COMPAQ_XE_MEMCTL_BLOCK_BITS 17
#define COMPAQ_XE_MEMCTL_BLOCK_SIZE (1 << COMPAQ_XE_MEMCTL_BLOCK_BITS)
#define COMPAQ_XE_MEMCTL_LIMIT      0x10000000
#define COMPAQ_XE_MEMCTL_ENTRIES    (COMPAQ_XE_MEMCTL_LIMIT >> \
                                     COMPAQ_XE_MEMCTL_BLOCK_BITS)
/* logical blocks that can hold memory: the machine takes at most 64 MB */
#define COMPAQ_XE_MEMCTL_MAPPABLE   ((64 << 20) >> COMPAQ_XE_MEMCTL_BLOCK_BITS)
#define COMPAQ_XE_MEMCTL_UNMAPPED   0x2000
#define COMPAQ_XE_MEMCTL_READONLY   0x0080
#define COMPAQ_XE_MEMCTL_QUERY      0x04    /* offset bit: read the entry */
#define COMPAQ_XE_MEMCTL_BANK_SHIFT 8
#define COMPAQ_XE_MEMCTL_BANK_MASK  0x0F
#define COMPAQ_XE_MEMCTL_INDEX_MASK 0x1F
#define COMPAQ_XE_DRAM_BANK_SIZE    (4 << 20)
#define COMPAQ_XE_DRAM_BANKS        8
#define COMPAQ_XE_SHADOW_BLOCK      (COMPAQ_XE_SHADOW_BASE >> \
                                     COMPAQ_XE_MEMCTL_BLOCK_BITS)

/*
 * Power management and SMI. The ROM relocates SMBASE to E0000 (F000:75E1),
 * runs its handler from E8000 and keeps the save state at EFE00-EFFFF. SMRAM
 * is taken to be the E000 half of the relocated RAM, visible only in SMM: POST
 * uses just its lower 32 KB, for the video BIOS shown at C0000.
 *
 * Known from the ROM: the bits of 0xCD4/0xCD5 and what the handler does for
 * each, the timer values, that 0xC4D bit 0 = 1 marks "no SMM" (the real
 * machine reads 00h, NVDUMP).
 * Measured (PMTEST, 2026-12-23): 0xC58/0xC5C bit 1 = IRQ 1, bit 0 is not
 * IRQ 0; 0xC5A/0xC5E bit 1 = port 378h, bit 2 = 3F4h, bit 3 = 1F7h, bit 6 =
 * 201h; 0xC5F counts minutes, 0xC5B 5 minutes. 0xC4D bit 5 and 0xC5B bit 4
 * read as 0. Activity does not end a standby requested by software before the
 * display timer has run out, with or without 0xC5B bit 4, whose meaning is
 * unknown. The countdown takes 0.5 ms per count and its value is latched when
 * it is enabled. "CRTC off" does not come within 6 minutes after "display off".
 * Inferred: the other bits of 0xC58/0xC5C are IRQs too (default 1002h =
 * keyboard and mouse); 0xC4D bit 0 masks the SMI.
 * Assumed: "CRTC off" comes 10 minutes after "display off".
 * Port 3F2h counts as diskette too: the ROM masks bit 2 while it writes there.
 * Not modelled: 0xC5A/0xC5E bit 4; whether the neighbouring ports count.
 */
#define COMPAQ_XE_REG_PM_CTRL       0xC4D
#define COMPAQ_XE_PM_NO_SMM         0x01
#define COMPAQ_XE_PM_LED            0x20    /* reads as 0 */
#define COMPAQ_XE_REG_PM_SYS        0xC58   /* IRQ mask, sources, timer */
#define COMPAQ_XE_REG_PM_DISP       0xC5C
#define COMPAQ_XE_PM_SOURCES        2       /* offsets in each group */
#define COMPAQ_XE_PM_TIMER          3
#define COMPAQ_XE_PM_SRC_LPT        0x02
#define COMPAQ_XE_PM_SRC_FDC        0x04
#define COMPAQ_XE_PM_SRC_IDE        0x08
#define COMPAQ_XE_PM_SRC_JOYSTICK   0x40
#define COMPAQ_XE_PM_TAPS           4
#define COMPAQ_XE_PM_SYS_TIME       0x0F    /* 5 minute units */
#define COMPAQ_XE_PM_SYS_STANDBY    0x10    /* reads as 0 */
#define COMPAQ_XE_PM_DISP_TIME      0x3F    /* minutes */
#define COMPAQ_XE_PM_DISP_CRTC_OFF  0xC0
#define COMPAQ_XE_PM_CRTC_OFF_DELAY 10      /* minutes, assumed */

#define COMPAQ_XE_REG_SMI_STATUS    0xCD4
#define COMPAQ_XE_SMI_COUNT_MASK    0x1F
#define COMPAQ_XE_SMI_COUNTDOWN     0x20
#define COMPAQ_XE_SMI_COUNT_ENABLE  0x40
#define COMPAQ_XE_SMI_REQUEST       0x80
#define COMPAQ_XE_SMI_COUNT_US      500     /* per count, measured */
#define COMPAQ_XE_REG_SMI_EVENTS    0xCD5
#define COMPAQ_XE_SMI_EV_DISPLAY_ON     0x02
#define COMPAQ_XE_SMI_EV_DISPLAY_OFF    0x04
#define COMPAQ_XE_SMI_EV_IDLE_TIMERS    0x08
#define COMPAQ_XE_SMI_EV_IDE_STANDBY    0x10
#define COMPAQ_XE_SMI_EV_CRTC_OFF       0x20

#define COMPAQ_XE_JOYSTICK          0x201
/*
 * FPU error latch. Reading it, POST takes bit 7 = 0 for a power-on reset. A
 * write sets the bit (inferred): restarts without a CPU reset rely on it.
 * The other bits were not measured.
 */
#define COMPAQ_XE_FPU_ERROR         0xF0
#define COMPAQ_XE_FPU_ERROR_WARM    0x80
#define COMPAQ_XE_IRQS              16

/*
 * Battery-backed state, saved to the optional "drive" (raw image):
 * 0x000-0x07F CMOS (RTC time registers are not restored), 0x080-0x27F
 * paged register file.
 */
#define COMPAQ_XE_NVRAM_CMOS        0x000
#define COMPAQ_XE_NVRAM_CMOS_SIZE   128
#define COMPAQ_XE_NVRAM_CMOS_FIRST  0x0E    /* after the clock registers */
#define COMPAQ_XE_NVRAM_PAGED       0x080
#define COMPAQ_XE_NVRAM_SIZE        (COMPAQ_XE_NVRAM_PAGED + \
                                     COMPAQ_XE_PAGED_REGS)
#define COMPAQ_XE_NVRAM_SYNC_MS     1000

typedef struct CompaqXeShadowSeg {
    MemoryRegion ram;       /* DRAM behind logical block E0000, via 0x878 */
    MemoryRegion copy;      /* reads ROM, writes go to that DRAM */
    MemoryRegion off;       /* E000 half switched off: open bus */
    hwaddr base;
    uint64_t rom_offset;    /* offset of this segment in the BIOS image */
} CompaqXeShadowSeg;

/* Lies over a port of another device: watches it or changes what it reads */
typedef struct CompaqXePMTap {
    MemoryRegion io;
    CompaqXeChipsetState *chipset;
    uint8_t source;
} CompaqXePMTap;

struct CompaqXeChipsetState {
    ISADevice parent_obj;

    MemoryRegion paged_data_io;
    MemoryRegion paged_bank_io;
    MemoryRegion board_io;
    MemoryRegion window_io;
    MemoryRegion post_io;
    MemoryRegion nmi_io;
    MemoryRegion fdc_off[2];    /* 0x3F0-0x3F5, 0x3F7 */
    MemoryRegion ide_off[2];    /* 0x1F0-0x1F7, 0x3F6 */
    MemoryRegion serial_off[2]; /* configured base, 8 ports */
    MemoryRegion parallel_off;  /* configured base, 3 ports */
    MemoryRegion video_rom;
    MemoryRegion *bios;
    MemoryRegion *ram;      /* the DRAM banks, bank n at n * 4 MB */
    AddressSpace dram_as;   /* DRAM by physical (bank) address */
    CompaqXeShadowSeg shadow[COMPAQ_XE_SHADOW_SEGS];
    MemoryRegion memctl_latch_low;      /* 0x00000-0xEFFFF */
    MemoryRegion memctl_latch_high;     /* 1 MB - 256 MB */
    MemoryRegion memctl_block[COMPAQ_XE_MEMCTL_MAPPABLE];
    MemoryRegion memctl_open_bus;       /* unmapped blocks above 1 MB */
    uint16_t memctl_map[COMPAQ_XE_MEMCTL_ENTRIES];
    bool memctl_powered;    /* the table survives CPU resets */
    bool warm;              /* reset or write to F0h since power-on */

    BlockBackend *blk;
    MC146818RtcState *rtc;
    QEMUTimer *nvram_timer;
    bool nvram_loaded;
    uint8_t nvram_saved[COMPAQ_XE_NVRAM_SIZE];

    uint8_t bank;
    uint8_t paged[COMPAQ_XE_PAGED_REGS];
    uint8_t board[COMPAQ_XE_BOARD_SIZE];
    uint8_t board_id;
    uint32_t eisa_id;
    uint8_t cfg[COMPAQ_XE_CFG_INDEXES][4];  /* 0xC98-0xC9B per 0xC94 index */
    uint8_t window[COMPAQ_XE_WINDOW_SIZE];
    uint8_t post[COMPAQ_XE_POST_SIZE];
    uint8_t nmi_ctl;

    /* interrupt lines pass through to detect activity */
    qemu_irq irq_out[COMPAQ_XE_IRQS];
    uint16_t irq_level;
    MemoryRegion joystick_io;
    CompaqXePMTap pm_tap[COMPAQ_XE_PM_TAPS];
    CompaqXePMTap fpu_error;
    bool smm;
    qemu_irq smi;
    MemoryRegion smram_root;    /* what the CPU sees on top in SMM */
    MemoryRegion smram;
    QEMUTimer *smi_countdown_timer;
    int64_t smi_countdown_due;              /* microseconds */
    QEMUTimer *pm_sys_timer;
    QEMUTimer *pm_disp_timer;
    uint32_t pm_minute_ms;
    bool pm_sys_expired;
    bool pm_disp_expired;
};

#endif
