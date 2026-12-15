/*
 * Compaq Deskpro XE 466 system board chipset (proprietary ASIC)
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_MISC_COMPAQ_XE_CHIPSET_H
#define HW_MISC_COMPAQ_XE_CHIPSET_H

#include "hw/isa/isa.h"
#include "qom/object.h"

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
#define COMPAQ_XE_REG_RELOC         0x878
#define COMPAQ_XE_RELOC_READ_ROM    0x01    /* 1: E0000-FFFFF reads ROM */
#define COMPAQ_XE_RELOC_WRITE       0x02    /* 1: shadow RAM writable */
#define COMPAQ_XE_RELOC_E000_WP     0x08    /* 0: E0000-EFFFF writable */
#define COMPAQ_XE_SHADOW_BASE       0xE0000
#define COMPAQ_XE_SHADOW_SEG_SIZE   0x10000
#define COMPAQ_XE_SHADOW_SEGS       2       /* E000, F000 */

typedef struct CompaqXeShadowSeg {
    MemoryRegion ram;       /* shadow RAM, read and (optionally) written */
    MemoryRegion copy;      /* reads ROM, writes go to shadow RAM */
    hwaddr base;
    uint64_t rom_offset;    /* offset of this segment in the BIOS image */
} CompaqXeShadowSeg;

struct CompaqXeChipsetState {
    ISADevice parent_obj;

    MemoryRegion paged_data_io;
    MemoryRegion paged_bank_io;
    MemoryRegion board_io;
    MemoryRegion window_io;
    MemoryRegion post_io;
    MemoryRegion video_rom;
    MemoryRegion *bios;
    CompaqXeShadowSeg shadow[COMPAQ_XE_SHADOW_SEGS];
    bool shadow_filled[COMPAQ_XE_SHADOW_SEGS];

    uint8_t bank;
    uint8_t paged[COMPAQ_XE_PAGED_REGS];
    uint8_t board[COMPAQ_XE_BOARD_SIZE];
    uint8_t window[COMPAQ_XE_WINDOW_SIZE];
    uint8_t post[COMPAQ_XE_POST_SIZE];
};

#endif
