// SPDX-License-Identifier: GPL-2.0-only
// The video codec's own view of memory. It takes 32-bit addresses below 0xe0000000, and nearly all of macOS's memory on pipa lies above
// 4 GiB. Streams 0x2100 and 0x2500 get one translation with only the buffers mapped here in it: 1 GiB from 0x40000000, below the start of
// RAM, so a physical address that slips through faults instead of reaching memory. 4 KiB pages; the set-up is UsbHostBoard.h's, as for the
// audio and sensor processors (AprWindow.h). The caller serialises everything. Host-tested by VenusTests.c.
#ifndef PIPA_VENUS_MAP_H
#define PIPA_VENUS_MAP_H
#include <stdint.h>
#include <string.h>
#include "UsbHostBoard.h"

#define VENUS_MAP_BASE    0x40000000u
#define VENUS_MAP_PAGES   262144u                          // 1 GiB
#define VENUS_MAP_TABLES  (8192u + VENUS_MAP_PAGES * 8u)   // first and second level, then 512 third-level tables
#define VENUS_MAP_BITMAP  (VENUS_MAP_PAGES / 8u)           // bytes; which pages are given out (the tables are slow to read)
#define VENUS_MAP_MAIR0   0x44ffu                          // attribute 1: normal, not cached
#define VENUS_MAP_CB_FAR_LO 0x060u
#define VENUS_MAP_CB_FAR_HI 0x064u

struct venus_map {
    volatile uint64_t *tables;
    uint32_t *used;
    uint32_t next;            // the search goes on from here, so an address is not given out again soon
    unsigned cb;              // register offset of the context bank; 0: not attached
    unsigned bank, slot[2];
    const char *error;
};
struct venus_map_seg {uint64_t pa; uint64_t bytes;};

static inline int venus_map_bit(const struct venus_map *m, uint32_t page) {return (m->used[page / 32u] >> (page % 32u)) & 1u;}

// tables: VENUS_MAP_TABLES bytes, contiguous, page aligned, not cached; used: VENUS_MAP_BITMAP bytes.
static inline int venus_map_init(struct venus_map *m, volatile uint64_t *tables, uint64_t tables_pa, uint32_t *used) {
    memset(m, 0, sizeof *m);
    if (!tables || !used || !tables_pa || (tables_pa & 4095u) || tables_pa + VENUS_MAP_TABLES > 1ull << 36) return -1;
    for (uint32_t i = 0; i < VENUS_MAP_TABLES / 8u; ++i) tables[i] = 0;
    memset(used, 0, VENUS_MAP_BITMAP);
    for (unsigned i = 0; i < 512u; ++i) tables[512u + i] = (tables_pa + 8192u + i * 4096ull) | 3u;
    tables[VENUS_MAP_BASE >> 30] = (tables_pa + 4096u) | 3u;
    m->tables = tables;
    m->used = used;
    return 0;
}

// Gives both streams the translation. The codec must be idle.
static inline int venus_map_attach(struct venus_map *m, const struct usbh_smmu_coherent_io *io, uint64_t tables_pa) {
    if (!m->tables || m->cb) return -1;
    const struct usbh_smmu_coherent_plan p = usbh_smmu_configure_coherent(io, 0x2100u, tables_pa);
    m->error = p.error;
    if (p.error) return -2;
    const unsigned cb = (p.pages + p.bank) * 4096u;
    io->wr(io->ctx, cb + USBH_SMMU_CB_MAIR0, VENUS_MAP_MAIR0);
    unsigned groups = io->rd(io->ctx, 0x20u) & 255u, slot = 0xffffffffu, matches = 0;
    if (groups > 128u) groups = 128u;
    for (unsigned i = 0; i < groups; ++i) {
        const uint32_t smr = io->rd(io->ctx, 0x800u + 4u * i);
        if (!(smr & 0x80000000u)) {if (!matches && slot == 0xffffffffu) slot = i; continue;}
        if (((smr ^ 0x2500u) & 0xffffu & ~((smr >> 16) & 0x7fffu)) != 0u) continue;
        if (++matches > 1u || (smr & 0x7fff0000u)) {m->error = "conflicting second stream"; return -3;}
        slot = i;
    }
    if (slot == 0xffffffffu) {m->error = "no slot for the second stream"; return -4;}
    io->wr(io->ctx, 0x800u + 4u * slot, 0u);
    io->wr(io->ctx, 0xc00u + 4u * slot, p.bank);
    io->wr(io->ctx, 0x800u + 4u * slot, 0x80002500u);
    if (io->rd(io->ctx, 0x800u + 4u * slot) != 0x80002500u || (io->rd(io->ctx, 0xc00u + 4u * slot) & 0x300ffu) != p.bank ||
        io->rd(io->ctx, cb + USBH_SMMU_CB_MAIR0) != VENUS_MAP_MAIR0) {
        m->error = "second stream readback";
        return -5;
    }
    m->bank = p.bank;
    m->slot[0] = p.slot;
    m->slot[1] = slot;
    m->cb = cb;
    return 0;
}

// Maps the segments one after the other; align is a power of two, at least 4096. The codec's address, or 0. The caller puts a barrier
// before it hands the address over; entries that were invalid need no TLB invalidation.
static inline uint32_t venus_map_add(struct venus_map *m, const struct venus_map_seg *segs, unsigned count, uint32_t align) {
    uint64_t total = 0;
    if (!m->tables || !segs || !count || align < 4096u || (align & (align - 1u)) || align > VENUS_MAP_BASE) return 0;
    for (unsigned i = 0; i < count; ++i) {
        if (!segs[i].pa || !segs[i].bytes || ((segs[i].pa | segs[i].bytes) & 4095u) || segs[i].bytes > VENUS_MAP_PAGES * 4096ull ||
            segs[i].pa + segs[i].bytes > 1ull << 36) return 0;
        total += segs[i].bytes;
        if (total > VENUS_MAP_PAGES * 4096ull) return 0;
    }
    const uint32_t pages = (uint32_t)(total / 4096u), step = align / 4096u;
    for (unsigned pass = 0; pass < 2u; ++pass) {
        uint32_t at = pass ? 0u : (m->next + step - 1u) & ~(step - 1u);
        while (at + pages <= VENUS_MAP_PAGES) {
            uint32_t n = 0;
            while (n < pages && !venus_map_bit(m, at + n)) ++n;
            if (n < pages) {at = (at + n + step) & ~(step - 1u); continue;}
            uint32_t page = at;
            for (unsigned i = 0; i < count; ++i)
                for (uint64_t o = 0; o < segs[i].bytes; o += 4096u, ++page) {
                    m->used[page / 32u] |= 1u << (page % 32u);
                    // page, attribute 1, read/write, outer shareable, accessed, never executed
                    m->tables[1024u + page] = (segs[i].pa + o) | 3u | 1u << 2 | 1u << 6 | 2u << 8 | 1u << 10 | 3ull << 53;
                }
            m->next = page < VENUS_MAP_PAGES ? page : 0u;
            return VENUS_MAP_BASE + at * 4096u;
        }
    }
    return 0;
}

// Takes a mapping out. 0 done: the memory may be freed. Otherwise the codec may still reach it: keep the memory.
// barrier: completes the table writes before the invalidation.
static inline int venus_map_remove(struct venus_map *m, const struct usbh_smmu_coherent_io *io, uint32_t da, uint64_t bytes, void (*barrier)(void)) {
    if (!m->cb || da < VENUS_MAP_BASE || !bytes || ((da | bytes) & 4095u) || bytes > VENUS_MAP_PAGES * 4096ull) return -1;
    const uint32_t first = (da - VENUS_MAP_BASE) / 4096u, pages = (uint32_t)(bytes / 4096u);
    if (first >= VENUS_MAP_PAGES || pages > VENUS_MAP_PAGES - first) return -1;
    for (uint32_t i = 0; i < pages; ++i) if (!venus_map_bit(m, first + i)) return -1;
    for (uint32_t i = 0; i < pages; ++i) m->tables[1024u + first + i] = 0;
    barrier();
    io->wr(io->ctx, m->cb + USBH_SMMU_CB_TLBIASID, 0u);
    io->wr(io->ctx, m->cb + USBH_SMMU_CB_TLBSYNC, 0u);
    for (unsigned i = 0; io->rd(io->ctx, m->cb + USBH_SMMU_CB_TLBSTATUS) & 1u; ++i) {
        if (i == 1000u) return -2;       // the pages stay marked as used
        if (io->delay_us) io->delay_us(io->ctx, 10u);
    }
    for (uint32_t i = 0; i < pages; ++i) m->used[(first + i) / 32u] &= ~(1u << ((first + i) % 32u));
    return 0;
}

// The first fault since the last call: its status (0: none) and address.
static inline uint32_t venus_map_fault(const struct venus_map *m, const struct usbh_smmu_coherent_io *io, uint64_t *address) {
    *address = 0;
    if (!m->cb) return 0;
    const uint32_t fsr = io->rd(io->ctx, m->cb + USBH_SMMU_CB_FSR);
    if (!(fsr & 0xc00001ffu)) return 0;       // bits 9 and 10 only name the table format
    *address = io->rd(io->ctx, m->cb + VENUS_MAP_CB_FAR_LO) | (uint64_t)io->rd(io->ctx, m->cb + VENUS_MAP_CB_FAR_HI) << 32;
    io->wr(io->ctx, m->cb + USBH_SMMU_CB_FSR, fsr);
    return fsr;
}
#endif
