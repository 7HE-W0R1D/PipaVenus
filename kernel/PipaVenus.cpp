// SPDX-License-Identifier: GPL-2.0-only AND BSD-2-Clause-Patent
// Default-off staged bring-up of Xiaomi Pad 6 (pipa, SM8250) Hardware Video Codec
// (Qualcomm Venus Iris2 / VPU 1.0 @ 0x0aa00000, videocc @ 0x0abf0000, HFI v6xx / v4 wire protocol).
//
// Boot argument `pipa-venus=<stage>` (default 0 = disabled):
//   1  read-only snapshot of GCC video clocks (0x0010b000), videocc (0x0abf0000: PLL0/GDSCs/CBCRs),
//      and Venus Iris2 wrapper (0x0aa00000: HW_VERSION/INTR_STATUS/SCIACMDARG0, strictly prerequisite-gated)
//   2  enable GCC video branches, videocc Lucid Alpha PLL0 (720 MHz), video_cc_mvs0_clk_src,
//      MVS0C_GDSC/MVS0_GDSC, MVS0C/MVS0 clocks, and their own apps_smmu (0x15000000) translation (VenusMap.h) for SIDs 0x2100 & 0x2500
//   3  validate & load squashed ELF32 Xtensa `venus.mbn` into no-map `video_mem` (0x86e00000, 5 MiB),
//      authenticate via Qualcomm SIP SCM SMC64 PAS (VENUS_PAS_ID=9: INIT_IMAGE/MEM_SETUP/AUTH_AND_RESET
//      + SET_REMOTE_STATE), allocate contiguous HFI shared queue table + SFR (< 0xe0000000), run Iris2 boot,
//      and complete HFI_CMD_SYS_INIT + HFI_PROPERTY_SYS_IMAGE_VERSION handshake
//   4  publish `PipaVenus` IOService + `AppleAVDUserClient` bridge supporting H.264, HEVC, and VP9
//      decode/encode sessions, NV12 buffer geometry, ETB/FTB DMA submission, and SPI 174 (INTID 206) drain
//
// Hardware constants and pure helpers live in VenusBoard.h (host-tested by VenusTests.c).
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSSharedPtr.h>
#include <libkern/c++/OSString.h>
#include <libkern/libkern.h>
#include <pexpert/pexpert.h>
#include <stdint.h>
#include <string.h>

extern "C" {
#include "PipaVenus.h"
#include "PipaCrumbs.h"
#include "SmmuBypass.h"
#include "VenusBoard.h"
#include "VenusMap.h"
#include "VenusDecode.h"

extern boolean_t ml_set_interrupts_enabled(boolean_t enable);
extern uint64_t vm_first_phys __attribute__((weak_import));
extern uint64_t vm_last_phys __attribute__((weak_import));
extern const uint8_t native_venus_firmware[] __attribute__((weak_import));
extern const uint32_t native_venus_firmware_size __attribute__((weak_import));

char native_venus_rows[4][120];
volatile uint32_t native_venus_stage_req;
volatile uint32_t native_venus_stage_done;
volatile int native_venus_error;
volatile uint32_t native_venus_hw_version;
volatile uint32_t native_venus_sessions_active;
volatile uint32_t native_venus_frames_submitted;
volatile uint32_t native_venus_frames_completed;
}

class AppleAVD;
class AppleAVDUserClient;

namespace {

constexpr unsigned kMaxSessions = 16u;
constexpr unsigned kCompletionRingCap = 64u;
constexpr uint32_t kHfiPerQueueBytes = VENUS_IFACEQ_QUEUE_BYTES;
constexpr uint32_t kHfiPollLoops = 4000u;

struct Region {
    OSSharedPtr<IOMemoryMap> keep;
    uintptr_t va = 0;
    size_t len = 0;
};

// One decoding session (VenusDecode.h) and its memory. Freed only after the codec has closed the session; otherwise kept for good.
struct VenusDecoder {
    struct venus_dec dec = {};
    IOBufferMemoryDescriptor *buffers[3 + VENUS_DEC_INPUTS + VENUS_DEC_OUTPUTS + VENUS_DEC_REFS] = {};
    uint32_t da[3 + VENUS_DEC_INPUTS + VENUS_DEC_OUTPUTS + VENUS_DEC_REFS] = {};
    unsigned count = 0;
};

struct VenusState {
    Region gcc, videocc, mmio, smmu;
    IOLock *lock = nullptr;
    const uint8_t *fwOverride = nullptr;
    size_t fwOverrideSize = 0;

    IOBufferMemoryDescriptor *pilMetaDesc = nullptr;
    IOBufferMemoryDescriptor *hfiQueueDesc = nullptr;
    IOBufferMemoryDescriptor *sfrDesc = nullptr;
    struct venus_hfi_ring_ctx ring = {};
    uint32_t sharedQSize = 0;
    uint32_t sfrDa = 0;
    bool verbose = false;          // log every message
    uint8_t *pkt = nullptr;        // the message being read, VENUS_IFACEQ_HUGE_PKT_BYTES

    struct venus_snapshot snap = {};
    struct venus_clock_report clkRep = {};
    IOBufferMemoryDescriptor *mapTables = nullptr;
    struct venus_map map = {};
    struct venus_elf_info elfInfo = {};

    bool hfiReady = false;
    bool pilAuthed = false;
    bool stage3Tried = false;
    bool dead = false;             // a system error, or a session that did not end: nothing new until a restart
    uint32_t hwVersion = 0;
    uint32_t nextSessionId = 0x100u;
    VenusDecoder *sessions[kMaxSessions] = {};

    struct venus_hfi_msg_info compRing[kCompletionRingCap];
    unsigned compHead = 0;
    unsigned compTail = 0;
    uint32_t irqCount = 0;
};

VenusState gVenus;
AppleAVD *gVenusService = nullptr;

bool mapRegion(uint64_t phys, uint64_t len, Region &out, IOOptionBits cacheMode = kIOMapInhibitCache) {
    IODeviceMemory *mem = IODeviceMemory::withRange(phys, len);
    if (!mem) return false;
    out.keep = OSSharedPtr<IOMemoryMap>(mem->map(kIOMapAnywhere | cacheMode), OSNoRetain);
    mem->release();
    out.va = out.keep ? static_cast<uintptr_t>(out.keep->getVirtualAddress()) : 0;
    out.len = out.va ? static_cast<size_t>(len) : 0;
    return out.va != 0;
}

inline uint32_t rd32(uintptr_t base, uint32_t off) {
    const unsigned mark = pipa_crumb_begin(PIPA_CRUMB_VIDEO, 0, uint32_t(base) + off, 0);
    const uint32_t v = *reinterpret_cast<volatile uint32_t *>(base + off);
    pipa_crumb_end(mark, v);
    return v;
}

inline void wr32(uintptr_t base, uint32_t off, uint32_t val) {
    const unsigned mark = pipa_crumb_begin(PIPA_CRUMB_VIDEO, PIPA_CRUMB_WRITE, uint32_t(base) + off, val);
    *reinterpret_cast<volatile uint32_t *>(base + off) = val;
    __asm__ volatile("dsb sy" ::: "memory");
    pipa_crumb_end(mark, val);
}

void cleanToPoc(const void *p, size_t len) {
    if (!p || !len) return;
    uint64_t ctr = 0;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    const size_t line = 4u << ((ctr >> 16) & 15u);
    uintptr_t a = reinterpret_cast<uintptr_t>(p) & ~(line - 1u);
    const uintptr_t end = reinterpret_cast<uintptr_t>(p) + len;
    for (; a < end; a += line) {
        __asm__ volatile("dc civac, %0" :: "r"(a) : "memory");
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

uintptr_t venusWinBase(const VenusState &s, unsigned win) {
    switch (win) {
    case VENUS_WIN_GCC:     return s.gcc.va;
    case VENUS_WIN_VIDEOCC: return s.videocc.va;
    case VENUS_WIN_MMIO:    return s.mmio.va;
    default:                return 0;
    }
}

uint32_t venusIoRd(void *ctx, unsigned win, uint32_t off) {
    uintptr_t b = venusWinBase(*static_cast<VenusState *>(ctx), win);
    return b ? rd32(b, off) : 0xffffffffu;
}

void venusIoWr(void *ctx, unsigned win, uint32_t off, uint32_t val) {
    uintptr_t b = venusWinBase(*static_cast<VenusState *>(ctx), win);
    if (b) wr32(b, off, val);
}

void venusIoDelayUs(void *, unsigned us) {
    if (us >= 2000u) IOSleep(us / 1000u);
    else IODelay(us);
}

uint32_t smmuIoRd(void *ctx, unsigned off) {
    return rd32(reinterpret_cast<uintptr_t>(ctx), off);
}

void smmuIoWr(void *ctx, unsigned off, uint32_t val) {
    wr32(reinterpret_cast<uintptr_t>(ctx), off, val);
}

// The codec's own translation (VenusMap.h); its lock is gVenus.lock.
usbh_smmu_coherent_io mapIo() {
    return {reinterpret_cast<void *>(gVenus.smmu.va), smmuIoRd, smmuIoWr, [](void *, unsigned us) {IODelay(us);}};
}
extern "C" void pipa_dsp_smem_lock(void) __attribute__((weak_import));      // PipaAdsp.cpp: stream slots and banks are taken one at a time
extern "C" void pipa_dsp_smem_unlock(void) __attribute__((weak_import));

IOBufferMemoryDescriptor *contiguousUncached(size_t bytes) {
    IOBufferMemoryDescriptor *d = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task,
        static_cast<IOOptionBits>(kIODirectionInOut) | static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous) |
            static_cast<IOOptionBits>(kIOMapWriteCombineCache),
        bytes, 0xFFFFFC000ULL);
    if (d && d->prepare() != kIOReturnSuccess) {d->release(); d = nullptr;}
    if (d) memset(d->getBytesNoCopy(), 0, bytes);
    return d;
}

// The tables are kept for good: the codec may be using them.
int mapStart() {
    if (gVenus.map.cb) return 0;
    if (!gVenus.mapTables && !(gVenus.mapTables = contiguousUncached(VENUS_MAP_TABLES))) return -10;
    static uint32_t *used;
    if (!used && !(used = static_cast<uint32_t *>(IOMallocData(VENUS_MAP_BITMAP)))) return -11;
    addr64_t length = 0;
    const uint64_t pa = gVenus.mapTables->getPhysicalSegment(0, &length);
    if (!pa || length < VENUS_MAP_TABLES ||
        venus_map_init(&gVenus.map, static_cast<volatile uint64_t *>(gVenus.mapTables->getBytesNoCopy()), pa, used)) return -12;
    __asm__ volatile("dsb sy" ::: "memory");
    const usbh_smmu_coherent_io io = mapIo();
    if (&pipa_dsp_smem_lock) pipa_dsp_smem_lock();
    const int rc = venus_map_attach(&gVenus.map, &io, pa);
    if (&pipa_dsp_smem_unlock) pipa_dsp_smem_unlock();
    IOLog("PipaVenus: streams 2100/2500 slots %u/%u bank %u: %s\n", gVenus.map.slot[0], gVenus.map.slot[1], gVenus.map.bank,
          rc ? (gVenus.map.error ? gVenus.map.error : "error") : "translated");
    return rc;
}

// A prepared descriptor's memory in the codec's window; 0: failed.
uint32_t mapDescriptor(IOMemoryDescriptor *d, uint32_t align) {
    const uint64_t bytes = d->getLength();
    const unsigned kSegs = static_cast<unsigned>(bytes / 4096u) + 2u;       // at worst every page apart
    venus_map_seg *segs = static_cast<venus_map_seg *>(IOMallocData(kSegs * sizeof(venus_map_seg)));
    if (!segs) return 0;
    unsigned n = 0;
    uint64_t at = 0;
    while (at < bytes) {
        addr64_t length = 0;
        const uint64_t pa = d->getPhysicalSegment(at, &length, kIOMemoryMapperNone);
        if (!pa || !length) break;
        if (length > bytes - at) length = bytes - at;
        if (n && segs[n - 1].pa + segs[n - 1].bytes == pa) segs[n - 1].bytes += length;
        else if (n < kSegs) segs[n++] = {pa, length};
        else break;
        at += length;
    }
    const uint32_t da = at == bytes ? venus_map_add(&gVenus.map, segs, n, align) : 0;
    __asm__ volatile("dsb sy" ::: "memory");
    IOFreeData(segs, kSegs * sizeof(venus_map_seg));
    return da;
}

// Qualcomm SIP SCM SMC64 call (mirrors proven GpuProbe.cpp:844-861).
// Keeps local core IRQs masked across INTERRUPTED (1) resumes and retries V2_EBUSY (-12).
struct ScmRes {
    int64_t a0;
    uint64_t a1;
};

ScmRes scmCall(uint64_t fn, uint64_t arginfo, uint64_t p0, uint64_t p1, uint64_t p2) {
    const boolean_t was = ml_set_interrupts_enabled(FALSE);
    ScmRes out{-1000, 0};
    uint64_t first = fn;
    uint64_t a6 = 0;
    for (unsigned resume = 0, busy = 0; resume < 10000u;) {
        register uint64_t x0 asm("x0") = first;
        register uint64_t x1 asm("x1") = arginfo;
        register uint64_t x2 asm("x2") = p0;
        register uint64_t x3 asm("x3") = p1;
        register uint64_t x4 asm("x4") = p2;
        register uint64_t x5 asm("x5") = 0;
        register uint64_t x6 asm("x6") = a6;
        register uint64_t x7 asm("x7") = 0;
        asm volatile("smc #0"
                     : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3), "+r"(x4), "+r"(x5), "+r"(x6), "+r"(x7)
                     :: "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "memory");
        if (x0 == 1u) {
            first = 1u;
            a6 = x6;
            ++resume;
            continue;
        }
        if (static_cast<int64_t>(x0) == -12 && busy++ < 20u) {
            first = fn;
            a6 = 0u;
            IODelay(30000);
            continue;
        }
        out = ScmRes{static_cast<int64_t>(x0), x1};
        break;
    }
    ml_set_interrupts_enabled(was);
    return out;
}

void formatRow(unsigned row, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
void formatRow(unsigned row, const char *fmt, ...) {
    if (row >= 4u) return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(native_venus_rows[row], sizeof native_venus_rows[row], fmt, ap);
    va_end(ap);
}

// Writes back and drops: for buffers the CPU sees through its caches and the codec does not.
void venusFlush(const void *p, uint64_t bytes) {
    for (uintptr_t at = reinterpret_cast<uintptr_t>(p) & ~uintptr_t{63}; at < reinterpret_cast<uintptr_t>(p) + bytes; at += 64)
        __asm__ volatile("dc civac, %0" :: "r"(at) : "memory");
    __asm__ volatile("dsb sy" ::: "memory");
}

int pushCompletionLocked(const struct venus_hfi_msg_info &mi) {
    unsigned next = (gVenus.compHead + 1u) % kCompletionRingCap;
    if (next == gVenus.compTail) return -1;
    gVenus.compRing[gVenus.compHead] = mi;
    gVenus.compHead = next;
    return 0;
}

bool popCompletionLocked(struct venus_hfi_msg_info &out) {
    if (gVenus.compTail == gVenus.compHead) return false;
    out = gVenus.compRing[gVenus.compTail];
    gVenus.compTail = (gVenus.compTail + 1u) % kCompletionRingCap;
    return true;
}

int hfiSendCmdLocked(const struct venus_io &io, const void *pkt, bool sync) {
    if (!gVenus.hfiReady) return -19;
    uint32_t rxReq = 0;
    int rc = venus_hfi_queue_write(&gVenus.ring.q[VENUS_IFACEQ_CMD_IDX], pkt, &rxReq);
    if (rc != 0) return rc;
    if (sync) {
        gVenus.ring.q[VENUS_IFACEQ_MSG_IDX].qhdr->rx_req = 1u;
    }
    __asm__ volatile("dsb sy" ::: "memory");
    if (rxReq) {
        venus_iris2_ring_doorbell(&io);
    }
    return 0;
}

void hfiDrainMessagesLocked(const struct venus_io &io) {
    if (!gVenus.hfiReady || !gVenus.pkt) return;
    uint8_t *const pkt = gVenus.pkt;
    constexpr uint32_t kPkt = VENUS_IFACEQ_HUGE_PKT_BYTES;
    for (unsigned n = 0; n < 32u; ++n) {
        uint32_t txReq = 0;
        int rc = venus_hfi_queue_read(&gVenus.ring.q[VENUS_IFACEQ_MSG_IDX], pkt, kPkt, &txReq);
        if (rc == -61) break; // ENODATA
        if (txReq) venus_iris2_ring_doorbell(&io);
        if (rc == -22) break;
        if (rc != 0) {IOLog("PipaVenus: message dropped: %d\n", rc); continue;}
        if (!native_venus_sessions_active || gVenus.verbose) IOLog("PipaVenus: message %x, %u bytes: %08x %08x %08x\n", venus_le32(pkt + 4), venus_le32(pkt),
                                                 venus_le32(pkt + 8), venus_le32(pkt + 12), venus_le32(pkt + 16));

        const uint32_t words = venus_le32(pkt) / 4u;
        const uint32_t *w = reinterpret_cast<const uint32_t *>(pkt);
        const bool systemError = w[1] == HFI_MSG_EVENT_NOTIFY && words >= 5u && w[3] == HFI_EVENT_SYS_ERROR;
        if (systemError) {
            IOLog("PipaVenus: the firmware has failed: %x: %.200s\n", w[4],
                  gVenus.sfrDa ? static_cast<const char *>(gVenus.sfrDesc->getBytesNoCopy()) + 4 : "");
            gVenus.dead = true;
        }
        bool taken = false;
        for (unsigned i = 0; i < kMaxSessions; ++i) {
            VenusDecoder *v = gVenus.sessions[i];
            if (!v) continue;
            if (systemError) venus_dec_fail(&v->dec, -5);
            else if (words >= 3u && w[2] == v->dec.id) {
                const uint32_t before = v->dec.frames_out;
                venus_dec_message(&v->dec, w, words);
                native_venus_frames_completed = native_venus_frames_completed + (v->dec.frames_out - before);
                taken = true;
            }
        }
        if (taken || systemError) continue;
        struct venus_hfi_msg_info mi;
        if (venus_hfi_parse_msg(pkt, kPkt, 0, &mi) == 0) {
            pushCompletionLocked(mi);
        }
    }
    // Drain debug queue silently without requesting IRQ
    for (unsigned n = 0; n < 16u; ++n) {
        uint32_t txReq = 0;
        if (venus_hfi_queue_read(&gVenus.ring.q[VENUS_IFACEQ_DBG_IDX], pkt, kPkt, &txReq) != 0) break;
        // hfi_msg_sys_debug_pkt: header, type, text length, time (2), text
        const uint32_t bytes = venus_le32(pkt);
        static unsigned lines;
        if (venus_le32(pkt + 4) == HFI_MSG_SYS_DEBUG && bytes > 24u && (lines < 400u || gVenus.verbose) && ++lines)
        {
            char text[200];
            unsigned k = 0;
            for (uint32_t i = 12; i < bytes && i < kPkt && k + 1u < sizeof text; ++i) if (pkt[i] >= 32u && pkt[i] < 127u) text[k++] = static_cast<char>(pkt[i]);
            text[k] = 0;
            IOLog("PipaVenus: firmware: %s\n", text);
        }
    }
}

int pilLoadAndAuthVenus(const uint8_t *fw, size_t fwSize) {
    // 1. Refuse to load if video_mem (0x86e00000+0x500000) overlaps XNU's managed RAM
    if (&vm_first_phys && &vm_last_phys &&
        VENUS_FW_MEM_PHYS + VENUS_FW_MEM_SIZE > vm_first_phys && VENUS_FW_MEM_PHYS < vm_last_phys) {
        return -30;
    }

    // 2. Validate ELF32 LE Tensilica Xtensa PIL image
    int vrc = venus_elf_validate_mbn(fw, fwSize, &gVenus.elfInfo);
    if (vrc != 0) return -31;

    // 3. Stage metadata (ELF header + phdrs + hash segment) in physically contiguous memory for PAS_INIT_IMAGE
    const size_t metaRaw = static_cast<size_t>(gVenus.elfInfo.ehdr_filesz) + gVenus.elfInfo.hash_filesz;
    const size_t metaBytes = (metaRaw + 0xfffu) & ~static_cast<size_t>(0xfffu);
    gVenus.pilMetaDesc = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task,
        static_cast<IOOptionBits>(kIODirectionInOut) | static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous),
        metaBytes, 0xFFFFFFF000ULL);
    if (!gVenus.pilMetaDesc || gVenus.pilMetaDesc->prepare() != kIOReturnSuccess) return -32;

    uint8_t *meta = static_cast<uint8_t *>(gVenus.pilMetaDesc->getBytesNoCopy());
    const uint64_t metaPhys = gVenus.pilMetaDesc->getPhysicalSegment(0, nullptr);
    if (!meta || !metaPhys) return -33;
    memset(meta, 0, metaBytes);
    memcpy(meta, fw, gVenus.elfInfo.ehdr_filesz);
    memcpy(meta + gVenus.elfInfo.ehdr_filesz, fw + gVenus.elfInfo.hash_offset, gVenus.elfInfo.hash_filesz);
    cleanToPoc(meta, metaBytes);

    // 4. qcom_scm_pas_init_image(VENUS_PAS_ID=9, metaPhys): ARGS(2, VAL, RW)
    ScmRes r = scmCall(VENUS_SCM_FN_PAS_INIT_IMAGE, 2u | (2u << 6), VENUS_PAS_ID, metaPhys, 0u);
    if (r.a0 || r.a1) return -34;

    // 5. qcom_scm_pas_mem_setup(VENUS_PAS_ID=9, video_mem, span): ARGS(3)
    if (gVenus.elfInfo.relocatable) {
        r = scmCall(VENUS_SCM_FN_PAS_MEM_SETUP, 3u, VENUS_PAS_ID, VENUS_FW_MEM_PHYS, gVenus.elfInfo.load_span);
        if (r.a0 || r.a1) return -35;
    }

    // 6. Copy loadable PT_LOAD segments into no-map video_mem (0x86e00000) with write-combine mapping
    {
        Region fwMap;
        if (!mapRegion(VENUS_FW_MEM_PHYS, VENUS_FW_MEM_SIZE, fwMap, kIOMapWriteCombineCache)) return -36;
        volatile uint8_t *dst = reinterpret_cast<volatile uint8_t *>(fwMap.va);
        const uint64_t relBase = gVenus.elfInfo.relocatable ? gVenus.elfInfo.load_lo : VENUS_FW_MEM_PHYS;
        for (uint16_t i = 0; i < gVenus.elfInfo.phnum; ++i) {
            const uint8_t *ph = fw + gVenus.elfInfo.phoff + static_cast<size_t>(i) * 32u;
            const uint32_t p_type   = venus_le32(ph + 0);
            const uint32_t p_offset = venus_le32(ph + 4);
            const uint32_t p_paddr  = venus_le32(ph + 12);
            const uint32_t p_filesz = venus_le32(ph + 16);
            const uint32_t p_memsz  = venus_le32(ph + 20);
            const uint32_t p_flags  = venus_le32(ph + 24);
            if (p_type != VENUS_ELF_PT_LOAD || ((p_flags >> 24) & 7u) == VENUS_QCOM_SEG_HASH || !p_memsz) continue;
            const uint64_t at = static_cast<uint64_t>(p_paddr) - relBase;
            if (p_paddr < relBase || at + p_memsz > VENUS_FW_MEM_SIZE || p_filesz > p_memsz || p_offset + p_filesz > fwSize) {
                return -37;
            }
            for (uint64_t b = 0; b < p_filesz; ++b) dst[at + b] = fw[p_offset + b];
            for (uint64_t b = p_filesz; b < p_memsz; ++b) dst[at + b] = 0u;
        }
        __asm__ volatile("dsb sy" ::: "memory");
    } // drop CPU mapping before TrustZone locks video_mem

    // 7. qcom_scm_pas_auth_and_reset(VENUS_PAS_ID=9): ARGS(1)
    r = scmCall(VENUS_SCM_FN_PAS_AUTH_AND_RESET, 1u, VENUS_PAS_ID, 0u, 0u);
    if (r.a0 || r.a1) return -38;

    // 8. qcom_scm_set_remote_state(1, 0): ARGS(2) — resume Venus XTSS core (firmware.c:62)
    r = scmCall(VENUS_SCM_FN_SET_REMOTE_STATE, 2u, 1u, 0u, 0u);
    if (r.a0 && r.a0 != -22) return -39;

    gVenus.pilAuthed = true;
    return 0;
}

int initHfiAndSysHandshake(const struct venus_io &io) {
    // The queue table, the rings and the crash text, from anywhere in RAM, in the codec's window. The firmware is told the queue region's
    // size (UC_REGION_SIZE, 1 MiB aligned) and may use all of it. Write-combined, as Linux maps it: the VPU does not see the caches.
    const uint32_t qBytes = VENUS_SHARED_QSIZE;
    static_assert(1024u + 3u * kHfiPerQueueBytes <= VENUS_SHARED_QSIZE, "queues");
    if (!gVenus.pkt && !(gVenus.pkt = static_cast<uint8_t *>(IOMallocData(VENUS_IFACEQ_HUGE_PKT_BYTES)))) return -40;
    if (!(gVenus.hfiQueueDesc = contiguousUncached(qBytes))) return -40;
    void *qKva = gVenus.hfiQueueDesc->getBytesNoCopy();
    const uint32_t qDa = mapDescriptor(gVenus.hfiQueueDesc, VENUS_SHARED_QSIZE_ALIGN);
    if (!qKva || !qDa) return -41;
    if (venus_hfi_ring_init(&gVenus.ring, qKva, qDa, kHfiPerQueueBytes) != 0) return -42;

    if ((gVenus.sfrDesc = contiguousUncached(round_page(VENUS_SFR_SIZE)))) {
        static_cast<uint32_t *>(gVenus.sfrDesc->getBytesNoCopy())[0] = VENUS_SFR_SIZE;
        gVenus.sfrDa = mapDescriptor(gVenus.sfrDesc, 4096u);
    }

    __asm__ volatile("dsb sy" ::: "memory");
    gVenus.sharedQSize = VENUS_SHARED_QSIZE;

    // Boot Iris2 core (preset 0xb0088=0, UC_REGION, SCIACMDARG1/2, INTR_MASK, VIDC_CTRL_INIT)
    int brc = venus_iris2_boot_core(&io, qDa, gVenus.sharedQSize, gVenus.sfrDa, &gVenus.hwVersion);
    if (brc != 0) return -43;
    native_venus_hw_version = gVenus.hwVersion;
    gVenus.hfiReady = true;

    // Enqueue HFI_CMD_SYS_INIT + HFI_PROPERTY_SYS_IMAGE_VERSION and poll for HFI_MSG_SYS_INIT
    struct venus_hfi_sys_init_pkt initPkt;
    venus_pkt_sys_init(&initPkt);
    if (hfiSendCmdLocked(io, &initPkt, true) != 0) return -44;

    struct venus_hfi_sys_get_prop_pkt verPkt;
    venus_pkt_sys_image_version(&verPkt);
    (void)hfiSendCmdLocked(io, &verPkt, false);

    for (unsigned i = 0; i < kHfiPollLoops; ++i) {
        uint32_t st = venus_iris2_ack_irq(&io);
        if (st & VENUS_WRAPPER_INTR_A2H) gVenus.irqCount++;
        {   // looked at every time: the bit is only a hint
            hfiDrainMessagesLocked(io);
            struct venus_hfi_msg_info mi;
            while (popCompletionLocked(mi)) {
                if (mi.pkt_type == HFI_MSG_SYS_INIT) {
                    return (mi.error_type == HFI_ERR_NONE) ? 0 : -45;
                }
            }
        }
        IODelay(250);
    }
    for (unsigned i = 0; i < VENUS_IFACEQ_NUM; ++i) {
        const struct venus_hfi_qhdr *q = gVenus.ring.q[i].qhdr;
        IOLog("PipaVenus: queue %u status %x read %u write %u rx %u tx %u dropped %u\n", i, q->status, q->read_idx, q->write_idx, q->rx_req, q->tx_req, q->pkt_drop_cnt);
    }
    IOLog("PipaVenus: control %08x interrupt %08x mask %08x doorbell %08x interrupts %u\n", io.rd32(io.ctx, VENUS_WIN_MMIO, VENUS_REG_CPU_CS_SCIACMDARG0),
          io.rd32(io.ctx, VENUS_WIN_MMIO, VENUS_REG_WRAPPER_INTR_STATUS), io.rd32(io.ctx, VENUS_WIN_MMIO, VENUS_REG_WRAPPER_INTR_MASK),
          io.rd32(io.ctx, VENUS_WIN_MMIO, VENUS_REG_CPU_CS_H2XSOFTINTEN), gVenus.irqCount);
    if (gVenus.sfrDa) IOLog("PipaVenus: crash text: %.200s\n", static_cast<const char *>(gVenus.sfrDesc->getBytesNoCopy()) + 4);
    return -46; // HFI_MSG_SYS_INIT timeout
}

int decSend(void *, const void *pkt) {
    const struct venus_io io = {&gVenus, venusIoRd, venusIoWr, venusIoDelayUs};
    return hfiSendCmdLocked(io, pkt, true);
}
// What the firmware writes into its log queue: 1 low, 2 medium, 4 high, 8 error, 0x10 fatal.
void sendDebugLevel(uint32_t level) {
    const uint32_t p[6] = {24u, HFI_CMD_SYS_SET_PROPERTY, 1u, 1u, level, 1u};      // debug settings: level, to the queue
    (void)decSend(nullptr, p);
}
int decAlloc(void *ctx, uint32_t bytes, int cached, struct venus_dec_mem *out) {
    VenusDecoder *v = static_cast<VenusDecoder *>(ctx);
    if (v->count >= sizeof v->buffers / sizeof v->buffers[0]) return -1;
    const uint32_t size = (bytes + 16383u) & ~16383u;         // whole pages: nothing else lies in reach of the codec
    // No address limit and no more than page alignment: either makes IOKit look for one contiguous piece, and a session needs 130 MB and more.
    // The codec's own translation takes scattered pages (all RAM lies below 64 GB, venus_map_add checks).
    IOBufferMemoryDescriptor *d = IOBufferMemoryDescriptor::inTaskWithOptions(
        kernel_task, static_cast<IOOptionBits>(kIODirectionInOut) | (cached ? 0u : static_cast<IOOptionBits>(kIOMapWriteCombineCache)), size, page_size);
    if (!d) {IOLog("PipaVenus: no memory for %u bytes (buffer %u)\n", size, v->count); return -1;}
    if (d->prepare() != kIOReturnSuccess) {d->release(); return -1;}
    void *kva = d->getBytesNoCopy();
    memset(kva, 0, size);
    if (cached) venusFlush(kva, size);
    const uint32_t da = mapDescriptor(d, 4096u);
    if (!da) {d->complete(); d->release(); return -1;}
    v->buffers[v->count] = d;
    v->da[v->count++] = da;
    *out = {da, size, kva, d};
    return 0;
}
void pumpLocked() {
    const struct venus_io io = {&gVenus, venusIoRd, venusIoWr, venusIoDelayUs};
    if (venus_iris2_ack_irq(&io) & VENUS_WRAPPER_INTR_A2H) gVenus.irqCount++;
    hfiDrainMessagesLocked(io);
}
// Ends a session and frees it, waiting up to a second for the codec. The lock is held, and let go while sleeping.
void endSessionLocked(unsigned slot) {
    VenusDecoder *v = gVenus.sessions[slot];
    if (!gVenus.dead) {
        venus_dec_close(&v->dec);
        for (unsigned i = 0; i < 1000u && v->dec.phase != VENUS_DEC_CLOSED && !gVenus.dead && !v->dec.error; ++i) {
            pumpLocked();
            if (v->dec.phase == VENUS_DEC_CLOSED) break;
            IOLockUnlock(gVenus.lock);
            IOSleep(1);
            IOLockLock(gVenus.lock);
        }
    }
    if (native_venus_sessions_active) native_venus_sessions_active = native_venus_sessions_active - 1u;
    if (v->dec.phase != VENUS_DEC_CLOSED) {
        IOLog("PipaVenus: session %x did not end (phase %d, error %d, codec %x): its memory is kept\n", v->dec.id, v->dec.phase, v->dec.error, v->dec.codec_error);
        gVenus.dead = true;
        gVenus.sessions[slot] = nullptr;
        return;
    }
    gVenus.sessions[slot] = nullptr;
    const usbh_smmu_coherent_io io = mapIo();
    for (unsigned i = 0; i < v->count; ++i) {
        if (venus_map_remove(&gVenus.map, &io, v->da[i], v->buffers[i]->getLength(), []() {__asm__ volatile("dsb sy" ::: "memory");})) continue;   // kept
        v->buffers[i]->complete();
        v->buffers[i]->release();
    }
    IODelete(v, VenusDecoder, 1);
}

} // namespace

// ============================================================================
// Stage 4: IOKit service `AppleAVD` and `AppleAVDUserClient`: names that VideoToolbox looks for and that the sandboxes of the
// decoder service and of the WebKit GPU process allow. Apple's own plug-in for them needs IOAVD*DecodeCapabilities, not published here.
// ============================================================================

class AppleAVD : public IOService {
    OSDeclareDefaultStructors(AppleAVD)
public:
    bool start(IOService *provider) override {
        if (!IOService::start(provider)) return false;
        setProperty("IOClass", "AppleAVD");
        setProperty("IOUserClientClass", "AppleAVDUserClient");
        setProperty("Hardware", "Qualcomm SM8250 Venus Iris2 (VPU 1.0)");
        setProperty("FirmwareName", "qcom/sm8250/xiaomi/pipa/venus.mbn");
        setProperty("CodecsDecode", "H.264");
        setProperty("IOGVAPipaH264", true);                // PipaVideo.bundle is offered only while this exists; WebKit may read IOGVA*
        setProperty("MaxResolution", "4096x2160@60");
        setProperty("HardwareVersion", static_cast<uint64_t>(gVenus.hwVersion), 32);
        setProperty("PasId", static_cast<uint64_t>(VENUS_PAS_ID), 32);
        setProperty("GicIntId", static_cast<uint64_t>(VENUS_GIC_INTID), 32);
        setProperty("HfiReady", gVenus.hfiReady);
        registerService();
        return true;
    }
};

OSDefineMetaClassAndStructors(AppleAVD, IOService)

// The name: macOS's rules for its decoding service (VTDecoderSandboxProfile.sb) and for browsers let them open only video drivers whose client
// class is on a short list. This one is on it and no driver in our kernel has it. Open to every program, as a Mac's own decoder is.
class AppleAVDUserClient : public IOUserClient {
    OSDeclareDefaultStructors(AppleAVDUserClient)
    int fSlot;              // -1: no session. Under gVenus.lock.
    bool fBusy;             // a frame is being copied without the lock
public:
    bool initWithTask(task_t owningTask, void *securityID, UInt32 type, OSDictionary *properties) override {
        fSlot = -1;
        fBusy = false;
        return IOUserClient::initWithTask(owningTask, securityID, type, properties);
    }
    IOReturn clientClose() override {
        IOLockLock(gVenus.lock);
        while (fBusy) {IOLockUnlock(gVenus.lock); IOSleep(1); IOLockLock(gVenus.lock);}
        const int slot = fSlot;
        fSlot = -1;
        if (slot >= 0) endSessionLocked(static_cast<unsigned>(slot));
        IOLockUnlock(gVenus.lock);
        terminate();
        return kIOReturnSuccess;
    }

    IOReturn open(IOExternalMethodArguments *a) {
        if (a->scalarInputCount < 3u || a->scalarOutputCount < 3u) return kIOReturnBadArgument;
        if (fSlot >= 0) return kIOReturnExclusiveAccess;
        if (!gVenus.hfiReady || gVenus.dead) return kIOReturnOffline;
        unsigned slot = 0;
        while (slot < kMaxSessions && gVenus.sessions[slot]) ++slot;
        if (slot == kMaxSessions) return kIOReturnNoResources;
        if (a->scalarInput[1] > 4096u || a->scalarInput[2] > 2304u) return kIOReturnUnsupported;
        VenusDecoder *v = IONew(VenusDecoder, 1);
        if (!v) return kIOReturnNoMemory;
        memset(static_cast<void *>(v), 0, sizeof *v);
        gVenus.sessions[slot] = v;
        fSlot = static_cast<int>(slot);
        native_venus_sessions_active = native_venus_sessions_active + 1u;
        fBusy = true;                                 // the lock is let go below; closing and other calls wait
        const struct venus_dec_ops ops = {v, decSend, decAlloc};
        if (a->scalarInputCount > 6u && clientHasPrivilege(current_task(), kIOClientPrivilegeAdministrator) == kIOReturnSuccess) sendDebugLevel(static_cast<uint32_t>(a->scalarInput[3] >> 16 & 0x3fu));
        const int rc = venus_dec_open(&v->dec, &ops, ++gVenus.nextSessionId, static_cast<uint32_t>(a->scalarInput[0]),
                                      static_cast<uint32_t>(a->scalarInput[1]), static_cast<uint32_t>(a->scalarInput[2]), a->scalarInputCount > 3u && (a->scalarInput[3] & 1u));
        if (a->scalarInputCount > 6u && clientHasPrivilege(current_task(), kIOClientPrivilegeAdministrator) == kIOReturnSuccess) {   // debugging (venusdec)
            const uint64_t f = a->scalarInput[3];
            gVenus.verbose = (f & 2u) != 0;
            v->dec.dbg_skip = static_cast<unsigned>(f >> 8 & 0xffu);
            v->dec.dbg_at = static_cast<unsigned>(a->scalarInput[4]);
            v->dec.dbg_word = static_cast<unsigned>(a->scalarInput[5]);
            v->dec.dbg_value = static_cast<uint32_t>(a->scalarInput[6]);
        }
        for (unsigned i = 0; !rc && i < 1000u && v->dec.phase != VENUS_DEC_RUN && !v->dec.error; ++i) {
            pumpLocked();
            if (v->dec.phase == VENUS_DEC_RUN) break;
            IOLockUnlock(gVenus.lock);
            IOSleep(1);
            IOLockLock(gVenus.lock);
        }
        IOLog("PipaVenus: session %x, %ux%u: phase %d, error %d, codec %x\n", v->dec.id, v->dec.width, v->dec.height, v->dec.phase, v->dec.error, v->dec.codec_error);
        fBusy = false;
        if (rc || v->dec.phase != VENUS_DEC_RUN) {
            const IOReturn why = rc == -22 ? kIOReturnUnsupported : rc == -12 ? kIOReturnNoMemory : kIOReturnIOError;
            fSlot = -1;
            fBusy = true;
            endSessionLocked(slot);
            fBusy = false;
            return why;
        }
        const uint32_t stride = venus_align_up(v->dec.width, 128u);
        a->scalarOutput[0] = stride * (venus_align_up(v->dec.height, 32u) + venus_align_up((v->dec.height + 1u) / 2u, 16u));
        a->scalarOutput[1] = stride;
        a->scalarOutput[2] = stride * venus_align_up(v->dec.height, 32u);
        return kIOReturnSuccess;
    }
    IOReturn feed(VenusDecoder *v, IOExternalMethodArguments *a) {
        if (a->scalarInputCount < 1u) return kIOReturnBadArgument;
        IOMemoryDescriptor *big = a->structureInputDescriptor;
        const uint64_t bytes = big ? big->getLength() : a->structureInputSize;
        if (bytes > v->dec.input_bytes) return kIOReturnMessageTooLarge;
        const int i = venus_dec_input(&v->dec);
        if (i < 0) return v->dec.error ? kIOReturnIOError : kIOReturnBusy;
        void *to = v->dec.in[i].kva;
        if (big) {
            if (big->prepare(kIODirectionOut) != kIOReturnSuccess) return kIOReturnVMError;
            const bool whole = big->readBytes(0, to, bytes) == bytes;
            big->complete(kIODirectionOut);
            if (!whole) return kIOReturnVMError;
        } else if (bytes) {
            memcpy(to, a->structureInput, bytes);
        }
        __asm__ volatile("dsb sy" ::: "memory");
        if (venus_dec_feed(&v->dec, static_cast<unsigned>(i), static_cast<uint32_t>(bytes), a->scalarInput[0])) return kIOReturnIOError;
        native_venus_frames_submitted = native_venus_frames_submitted + 1u;
        return kIOReturnSuccess;
    }
    IOReturn next(VenusDecoder *v, IOExternalMethodArguments *a) {
        IOMemoryDescriptor *big = a->structureOutputDescriptor;
        const uint32_t stride = venus_align_up(v->dec.width, 128u);
        const uint64_t bytes = uint64_t{stride} * (venus_align_up(v->dec.height, 32u) + venus_align_up((v->dec.height + 1u) / 2u, 16u));
        if (a->scalarOutputCount < 6u || !big || big->getLength() < bytes) return kIOReturnBadArgument;
        const int i = venus_dec_next(&v->dec);
        if (i < 0) return v->dec.error ? kIOReturnIOError : v->dec.eos ? kIOReturnNoFrames : kIOReturnNotReady;
        const struct venus_dec_out out = v->dec.outs[i];
        a->scalarOutput[0] = v->dec.crop_x; a->scalarOutput[1] = v->dec.crop_y; a->scalarOutput[2] = v->dec.crop_w; a->scalarOutput[3] = v->dec.crop_h;
        a->scalarOutput[4] = out.timestamp; a->scalarOutput[5] = out.flags;
        fBusy = true;                                 // clientClose and other calls wait: the session stays
        IOLockUnlock(gVenus.lock);
        IOReturn rc = big->prepare(kIODirectionIn);
        if (rc == kIOReturnSuccess) {
            uint8_t *from = static_cast<uint8_t *>(v->dec.out[i].kva);
            venusFlush(from, bytes);                  // the codec wrote past the caches: drop what they hold
            if (big->writeBytes(0, from, bytes) != bytes) rc = kIOReturnVMError;
            venusFlush(from, bytes);
            big->complete(kIODirectionIn);
        }
        IOLockLock(gVenus.lock);
        fBusy = false;
        venus_dec_done(&v->dec, static_cast<unsigned>(i));
        return rc;
    }
    IOReturn state(VenusDecoder *v, IOExternalMethodArguments *a) {
        if (a->scalarOutputCount < 9u) return kIOReturnBadArgument;
        const usbh_smmu_coherent_io io = mapIo();
        uint64_t far = 0;
        const uint64_t values[9] = {static_cast<uint64_t>(v->dec.phase), static_cast<uint64_t>(static_cast<int64_t>(v->dec.error)), v->dec.codec_error, v->dec.changes,
                                    v->dec.frames_in, v->dec.frames_out, v->dec.refs, venus_map_fault(&gVenus.map, &io, &far), 0};
        for (unsigned i = 0; i < 8u; ++i) a->scalarOutput[i] = values[i];
        a->scalarOutput[8] = far;
        return kIOReturnSuccess;
    }

    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *a, IOExternalMethodDispatch *, OSObject *, void *) override {
        if (!a || selector >= PIPA_VENUS_UC_SELECTOR_COUNT) return kIOReturnBadArgument;
        IOLockLock(gVenus.lock);
        while (fBusy) {IOLockUnlock(gVenus.lock); IOSleep(1); IOLockLock(gVenus.lock);}
        IOReturn rc;
        if (selector == PIPA_VENUS_UC_OPEN) {
            rc = open(a);
        } else if (fSlot < 0) {
            rc = kIOReturnNotOpen;
        } else {
            VenusDecoder *v = gVenus.sessions[fSlot];
            if (!gVenus.dead) pumpLocked();
            rc = selector == PIPA_VENUS_UC_FEED ? feed(v, a) : selector == PIPA_VENUS_UC_NEXT ? next(v, a) : state(v, a);
        }
        IOLockUnlock(gVenus.lock);
        return rc;
    }
};

OSDefineMetaClassAndStructors(AppleAVDUserClient, IOUserClient)

// ============================================================================
// Public Entry Points
// ============================================================================

extern "C" void pipa_venus_set_firmware(const uint8_t *data, size_t size) {
    gVenus.fwOverride = data;
    gVenus.fwOverrideSize = size;
}

extern "C" int pipa_video_votes(void) __attribute__((weak_import));   // GpuProbe.cpp

static void venusRunStages(uint32_t stage) {
    const uint32_t done = native_venus_stage_done;
    native_venus_stage_req = stage;
    native_venus_error = 0;

    if (!gVenus.lock) gVenus.lock = IOLockAlloc();
    if (!gVenus.lock) {
        native_venus_error = -1;
        formatRow(0, "venus err=-1 lock alloc failed");
        return;
    }

    // Map GCC video page, videocc, Venus Iris2 MMIO, and apps_smmu
    unsigned have = 0u;
    if (gVenus.gcc.va || mapRegion(VENUS_GCC_VIDEO_PAGE, VENUS_GCC_VIDEO_PAGE_SIZE, gVenus.gcc)) have |= (1u << VENUS_WIN_GCC);
    if (gVenus.videocc.va || mapRegion(VENUS_VIDEOCC_BASE, VENUS_VIDEOCC_SIZE, gVenus.videocc))      have |= (1u << VENUS_WIN_VIDEOCC);
    if (gVenus.mmio.va || mapRegion(VENUS_MMIO_BASE, VENUS_MMIO_SIZE, gVenus.mmio))               have |= (1u << VENUS_WIN_MMIO);
    pipa_crumb_base(PIPA_CRUMB_VIDEO, gVenus.mmio.va);
    bool haveSmmu = gVenus.smmu.va || mapRegion(VENUS_APPS_SMMU_BASE, VENUS_APPS_SMMU_SIZE, gVenus.smmu);

    struct venus_io io = { &gVenus, venusIoRd, venusIoWr, venusIoDelayUs };

    // ---- Stage 1: Read-only hardware snapshot ----
    venus_snapshot_read(&io, have, &gVenus.snap);
    if (gVenus.snap.venus_read) {
        gVenus.hwVersion = gVenus.snap.hw_version;
        native_venus_hw_version = gVenus.hwVersion;
    }
    formatRow(0, "venus s1 gcc=%x/%x cc=%d gdsc=%x/%x ver=%x",
              gVenus.snap.gcc_ahb, gVenus.snap.gcc_axi0, gVenus.snap.videocc_read,
              gVenus.snap.mvs0c_gdscr, gVenus.snap.mvs0_gdscr, gVenus.snap.hw_version);
    if (done < 1u) native_venus_stage_done = 1u;
    if (stage < 2u) return;
    if (done >= 2u) goto stage3;
    {

    // ---- Stage 2: Clocks, Lucid PLL0, GDSCs, and their own translation in apps_smmu (0x2100/0x2500) ----
    if (!(have & (1u << VENUS_WIN_GCC)) || !(have & (1u << VENUS_WIN_VIDEOCC))) {
        native_venus_error = -2;
        formatRow(1, "venus s2 err=-2 missing gcc/videocc map");
        return;
    }
    const int voteRc = &pipa_video_votes ? pipa_video_votes() : -5;
    if (voteRc != 0) {
        native_venus_error = -60 + voteRc;
        formatRow(1, "venus s2 err=%d rail votes %d", native_venus_error, voteRc);
        return;
    }
    IODelay(200);
    int clkRc = venus_power_clocks_enable(&io, &gVenus.clkRep);
    if (clkRc != 0) {
        native_venus_error = clkRc;
        formatRow(1, "venus s2 err=%d clk_step=%u pll0=%x", clkRc, gVenus.clkRep.step_failed, gVenus.clkRep.pll0_mode);
        return;
    }
    if (have & (1u << VENUS_WIN_MMIO)) {
        gVenus.hwVersion = rd32(gVenus.mmio.va, VENUS_REG_WRAPPER_HW_VERSION);
        native_venus_hw_version = gVenus.hwVersion;
    }

    int smmuRc = -1;
    if (haveSmmu) smmuRc = mapStart();
    formatRow(1, "venus s2 pll0=%x gdsc=%x/%x smmu=%d slots=%u/%u b=%u ver=%x",
              gVenus.clkRep.pll0_mode, gVenus.clkRep.mvs0c_gdscr, gVenus.clkRep.mvs0_gdscr,
              smmuRc, gVenus.map.slot[0], gVenus.map.slot[1],
              gVenus.map.bank, gVenus.hwVersion);
    if (smmuRc != 0) {
        native_venus_error = -12;
        return;
    }
    native_venus_stage_done = 2u;
    }
stage3:
    if (stage < 3u) return;
    if (done >= 3u) goto stage4;
    if (gVenus.stage3Tried) {      // the secure firmware's and the chip's state after a failure are unknown: once per startup
        native_venus_error = -61;
        return;
    }
    {

    // ---- Stage 3: PIL Xtensa firmware auth (PAS ID 9) + Iris2 boot + HFI SYS_INIT ----
    const uint8_t *fwData = gVenus.fwOverride;
    size_t fwSize = gVenus.fwOverrideSize;
    if (!fwData && &native_venus_firmware && &native_venus_firmware_size) {
        fwData = native_venus_firmware;
        fwSize = native_venus_firmware_size;
    }

    if (!fwData || fwSize == 0u) {
        native_venus_error = -19; // ENODEV: venus.mbn not linked/registered (stage via extract-venus-firmware.py)
        formatRow(2, "venus s3 err=-19 no venus.mbn payload (pas=%u mem=%llx)",
                  VENUS_PAS_ID, static_cast<unsigned long long>(VENUS_FW_MEM_PHYS));
        return;
    }

    gVenus.stage3Tried = true;
    int pilRc = pilLoadAndAuthVenus(fwData, fwSize);
    if (pilRc != 0) {
        native_venus_error = pilRc;
        formatRow(2, "venus s3 err=%d pil pas=%u ph=%u span=%x",
                  pilRc, VENUS_PAS_ID, gVenus.elfInfo.phnum, gVenus.elfInfo.load_span);
        return;
    }

    int hfiRc = initHfiAndSysHandshake(io);
    if (hfiRc != 0) {
        native_venus_error = hfiRc;
        const usbh_smmu_coherent_io mio = mapIo();
        uint64_t far = 0;
        const uint32_t fsr = venus_map_fault(&gVenus.map, &mio, &far);
        formatRow(2, "venus s3 err=%d pil=ok hfi_init failed da=%x fsr=%x far=%llx", hfiRc, gVenus.ring.base_da, fsr, (unsigned long long)far);
        return;
    }

    formatRow(2, "venus s3 ok pas=%u span=%x hfi_da=%x ver=%x",
              VENUS_PAS_ID, gVenus.elfInfo.load_span, gVenus.ring.base_da, gVenus.hwVersion);
    native_venus_stage_done = 3u;
    }
stage4:
    if (stage < 4u) return;

    // ---- Stage 4: Publish AppleAVD + AppleAVDUserClient ----
    if (!gVenusService) {
        AppleAVD *svc = OSTypeAlloc(AppleAVD);
        if (svc && svc->init()) {
            IOService *root = IOService::getPlatform();
            if (root && svc->attach(root) && svc->start(root)) {
                gVenusService = svc;
            } else {
                svc->release();
            }
        } else if (svc) {
            svc->release();
        }
    }
    if (!gVenusService) {
        native_venus_error = -50;
        formatRow(3, "venus s4 err=-50 IOService publish failed");
        return;
    }
    formatRow(3, "venus s4 ok svc=PipaVenusService codecs=H264,HEVC,VP9 irq=%u", VENUS_GIC_INTID);
    native_venus_stage_done = 4u;
}

extern "C" int pipa_venus_run(uint32_t stage) {
    if (stage == 0u || stage > 4u) return -22;
    IOLog("PipaVenus: stage %u asked, %u done\n", stage, native_venus_stage_done);
    venusRunStages(stage);
    for (unsigned i = 0; i < 4u; ++i) if (native_venus_rows[i][0]) IOLog("PipaVenus: %s\n", native_venus_rows[i]);
    return native_venus_error;
}

extern "C" void pipa_venus_probe(void) {
    uint32_t stage = 0u;
    if (PE_parse_boot_argn("pipa-venus", &stage, sizeof(stage)) && stage) (void)pipa_venus_run(stage > 4u ? 4u : stage);
}
