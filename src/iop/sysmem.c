/* SPDX-License-Identifier: MIT */
/* IOP memory blocks in 256-byte units over RAM unused by this firmware.

   The used blocks are kept sorted by address in a packed table, so an
   allocation is one walk over the free gaps instead of testing every
   candidate against every block. The table holds 512 blocks: network
   stacks such as SN Systems' SNTCPIP (Tony Hawk's Pro Skater 4) allocate
   many small buffers and ran out of the earlier 128 slots with most of
   the memory still free. Placement is unchanged: OB_ALLOC_FIRST takes the
   lowest gap that fits, OB_ALLOC_LAST the top of the highest. */
#include "openbios/iop.h"
#include "openbios/platform.h"

#define BLOCKS 512
#define UNIT 256u
/* Address and size in 256-byte units: IOP RAM is 2 MiB, so both fit in
   16 bits (0x2000 units). */
static struct { uint16_t address, size; } used[BLOCKS];
static unsigned count;

extern char __bss_end[];
static uint32_t base;
uint32_t ob_sysmem_base(void) {
    return ((uint32_t)(uintptr_t)__bss_end + 255u) & 0x1fff00u;
}
static uint32_t addr_of(unsigned i) { return (uint32_t)used[i].address * UNIT; }
static uint32_t size_of(unsigned i) { return (uint32_t)used[i].size * UNIT; }
static uint32_t end_of(unsigned i) { return addr_of(i) + size_of(i); }
static int is_hole(unsigned i) { return addr_of(i) == OB_SYSMEM_HOLE_START; }

/* Insert a block at its sorted position. The caller has checked for room. */
static void insert(uint32_t address, uint32_t size) {
    unsigned i = count;
    while (i > 0 && addr_of(i - 1) > address) {
        used[i] = used[i - 1];
        --i;
    }
    used[i].address = (uint16_t)(address / UNIT);
    used[i].size = (uint16_t)(size / UNIT);
    ++count;
}
static void remove_at(unsigned i) {
    for (--count; i < count; ++i) used[i] = used[i + 1];
}

void ob_sysmem_init(void) {
    ob_zero(used, sizeof(used));
    count = 0;
    base = ob_sysmem_base();
    insert(OB_SYSMEM_HOLE_START, OB_SYSMEM_HOLE_END - OB_SYSMEM_HOLE_START); /* never handed out */
}

/* Log every block in address order; used when an allocation fails. */
void ob_sysmem_dump(void) {
    unsigned i;
    ob_puts("[openbios:iop] sysmem blocks:");
    for (i = 0; i < count; ++i) { ob_puts(" "); ob_puthex(addr_of(i)); ob_puts("+"); ob_puthex(size_of(i)); }
    ob_puts("\n");
}
static int overlaps(uint32_t address, uint32_t size) {
    unsigned i;
    for (i = 0; i < count && addr_of(i) < address + size; ++i)
        if (address < end_of(i)) return 1;
    return 0;
}
/* Allocation and release run with interrupts off: module threads call
   AllocSysMemory while the loader allocates too, and a thread preempted
   between choosing a slot and filling it overwrote a live module's block
   (MGS3: sdmain was loaded over kcej_sound_basic_lib). */
static uint32_t lock(void) {
    uint32_t s; __asm__ volatile ("mfc0 %0, $12\n\tnop" : "=r"(s));
    __asm__ volatile ("mtc0 %0, $12\n\tnop\n\tnop" :: "r"(s & ~1u) : "memory");
    return s;
}
static void unlock(uint32_t s) { __asm__ volatile ("mtc0 %0, $12\n\tnop\n\tnop" :: "r"(s) : "memory"); }

/* Lowest start in [base, OB_SYSMEM_END) with size free bytes, or 0. */
static uint32_t find_first(uint32_t size) {
    uint32_t cursor = base;
    unsigned i;
    for (i = 0; i < count; ++i) {
        if (end_of(i) <= cursor) continue;
        if (addr_of(i) >= cursor + size) break;
        cursor = end_of(i);
    }
    return cursor + size <= OB_SYSMEM_END ? cursor : 0;
}
/* Highest start in [base, OB_SYSMEM_END) with size free bytes, or 0. */
static uint32_t find_last(uint32_t size) {
    uint32_t top = OB_SYSMEM_END;
    unsigned i = count;
    while (i > 0) {
        --i;
        if (addr_of(i) >= top) continue;
        if (end_of(i) + size <= top) break;
        top = addr_of(i);
    }
    return top >= base + size ? top - size : 0;
}
static void *alloc_locked(int type, uint32_t size, uint32_t address) {
    uint32_t best;
    size = (size + 255) & ~255u;
    if (count >= BLOCKS || !size || size > OB_SYSMEM_END - base) return 0;
    if (type == OB_ALLOC_ADDRESS) {
        address &= 0x1fffffu;
        address &= ~255u;
        if (address < base || address + size > OB_SYSMEM_END || overlaps(address, size))
            return 0;
        best = address;
    } else {
        best = type == OB_ALLOC_LAST ? find_last(size) : find_first(size);
        if (!best) return 0;
    }
    insert(best, size);
    return (void *)(uintptr_t)best;
}
void *ob_sysmem_alloc(int type, uint32_t size, uint32_t address) {
    uint32_t s = lock();
    void *p = alloc_locked(type, size, address);
    unlock(s);
    return p;
}
int ob_sysmem_free(void *block) {
    uint32_t address = (uint32_t)(uintptr_t)block & 0x1fffffu, s = lock();
    unsigned i;
    for (i = 0; i < count && addr_of(i) <= address; ++i)
        if (addr_of(i) == address && !is_hole(i)) {
            remove_at(i);
            unlock(s);
            return KE_OK;
        }
    unlock(s);
    return KE_ILLEGAL_MEMBLOCK;
}
uint32_t ob_sysmem_free_size(void) {
    uint32_t total = OB_SYSMEM_END - base;
    unsigned i;
    for (i = 0; i < count; ++i) total -= size_of(i);
    return total;
}

/* Largest free block: the widest gap between used blocks (the reserved
   window is a used block too). */
uint32_t ob_sysmem_largest_free(void) {
    uint32_t cursor = base, best = 0;
    unsigned i;
    for (i = 0; i < count; ++i) {
        if (end_of(i) <= cursor) continue;
        if (addr_of(i) > cursor && addr_of(i) - cursor > best) best = addr_of(i) - cursor;
        cursor = end_of(i);
    }
    if (OB_SYSMEM_END > cursor && OB_SYSMEM_END - cursor > best) best = OB_SYSMEM_END - cursor;
    return best;
}
/* The used block containing address: its start and size, or 0. */
uint32_t ob_sysmem_block(uint32_t address, uint32_t *size) {
    unsigned i;
    address &= 0x1fffffu;
    for (i = 0; i < count && addr_of(i) <= address; ++i)
        if (!is_hole(i) && address < end_of(i)) {
            if (size) *size = size_of(i);
            return addr_of(i);
        }
    return 0;
}
