// SPDX-License-Identifier: GPL-2.0-only AND BSD-2-Clause-Patent
// Public kernel interface for Xiaomi Pad 6 (pipa, SM8250) Hardware Video Codec
// (Qualcomm Venus Iris2 / VPU 1.0 @ 0x0aa00000, videocc @ 0x0abf0000, HFI v6xx / v4 wire protocol).
//
// Boot argument: `pipa-venus=<stage>` (default 0 = disabled):
//   1  read-only snapshot of GCC video clocks, videocc (PLL0/GDSCs/CBCRs), and Venus Iris2 wrapper (if on)
//   2  enable GCC video branches, videocc Lucid PLL0 + MVS0 RCG2 + MVS0C/MVS0 GDSCs & clocks + own apps_smmu translation (0x2100/0x2500, VenusMap.h)
//   3  PIL ELF32 Xtensa firmware load into video_mem (0x86e00000+0x500000) + TZ SCM PAS auth/reset (PAS ID 9)
//      + HFI shared queue table init + Iris2 boot + HFI_CMD_SYS_INIT handshake
//   4  publish `PipaVenus` IOService + `AppleAVDUserClient` bridge (H.264/HEVC/VP9 decode & encode sessions,
//      ETB/FTB DMA submission, SPI 174 / INTID 206 completion drain)
#ifndef PIPA_VENUS_H
#define PIPA_VENUS_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Diagnostic telemetry rows for BootRamoops.c / kernel log.
extern char native_venus_rows[4][120];
extern volatile uint32_t native_venus_stage_req;
extern volatile uint32_t native_venus_stage_done;
extern volatile int native_venus_error;
extern volatile uint32_t native_venus_hw_version;
extern volatile uint32_t native_venus_sessions_active;
extern volatile uint32_t native_venus_frames_submitted;
extern volatile uint32_t native_venus_frames_completed;

// Runs the stages up to `stage` that have not succeeded yet (stage 1 reads again each time). Thread context, one caller at a time
// (kern.pipa_venus, PipaProf.c). Returns native_venus_error.
int pipa_venus_run(uint32_t stage);

// Entry point invoked from board late boot when `pipa-venus=<1..4>` is present.
void pipa_venus_probe(void);

// Optional hook to register a pre-loaded squashed `venus.mbn` image (from `.cache/firmware/venus/`)
// before Stage 3 runs. Never commits proprietary firmware into the kernel tree.
void pipa_venus_set_firmware(const uint8_t *data, size_t size);

// AppleAVDUserClient (PipaVenus.cpp) selectors; one decoding session per connection. H.264, 8 bit, progressive.
enum pipa_venus_uc_selector {
    PIPA_VENUS_UC_OPEN  = 0,   // in: codec (HFI bit), width, height, optional flags (1: frames in the order fed, not in display order). out: bytes of a frame, bytes a line, offset of the colours
    PIPA_VENUS_UC_FEED  = 1,   // in: time stamp; data: one frame, Annex B (no data: the end). kIOReturnBusy: take frames first, then again
    PIPA_VENUS_UC_NEXT  = 2,   // out: x, y, width, height, time stamp, flags; data: the NV12 frame. kIOReturnNotReady: none yet; kIOReturnNoFrames: the end
    PIPA_VENUS_UC_STATE = 3,   // out: phase, error, codec's error, stream changes, units in, frames out, reference frames, faults (status, address)
    PIPA_VENUS_UC_SELECTOR_COUNT = 4
};

#ifdef __cplusplus
}
#endif

#endif // PIPA_VENUS_H
