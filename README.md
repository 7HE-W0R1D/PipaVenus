# PipaVenus

H.264 decoding on the video chip of the Xiaomi Pad 6 (pipa, Qualcomm SM8250, Venus/Iris2) for macOS 27.3 under [UniXNU](https://github.com/UniXNU/UniXNU). An add-on for [UniXNU-pipa-macos27](https://github.com/7HE-W0R1D/UniXNU-pipa-macos27), kept apart because its licence differs.

## Status (device-measured on the owner's tablet, 2026-12-25)

- 8-bit H.264, progressive, 4:2:0, Baseline/Main/High, 96x96 to 4096x2304. Two test clips (720p, and 1080p with B frames) decoded to exactly the pictures ffmpeg gives.
- Every program uses it through VideoToolbox, Safari included. In Safari with a 1080p60 clip the GPU process needed 6.8 s of CPU time in 20 s, against 17.6 s in software.
- 1080p: about 291-300 frames/s, against 81 with Apple's software decoder (one comparison).
- Anything else (interlaced, other codecs) is refused, and macOS takes its own decoder. 10-bit H.264 fails with and without this plug-in.
- Not measured: battery use while idle (the chip stays powered after startup), sleep and wake, protected video.

These sources are the ones in the tablet's test image, except licence lines. The image was not rebuilt from this repository.

## Contents

| Path | Content |
| --- | --- |
| `kernel/` | Driver (`PipaVenus.cpp`), hardware facts and messages (`VenusBoard.h`), decoding session and buffer sizes (`VenusDecode.h`), the chip's address space (`VenusMap.h`), host tests |
| `integration/` | What UniXNU-pipa-macos27 needs around it: power votes, `kern.pipa_venus` switches, and a kernel patch that shows the plug-in's folder to macOS |
| `plugin/` | `PipaVideo.bundle`, the VideoToolbox decoder; a startup job in `start/` |
| `tools/` | `venusfw` hands the firmware to the kernel, `venusdec` decodes a raw stream |

## Use

```sh
./test.sh ../UniXNU-pipa-macos27          # host tests
./install.sh ../UniXNU-pipa-macos27       # then build the kernel as described there
./build-plugin.sh ../UniXNU-pipa-macos27  # build/PipaVideo.bundle and the tools
```

`PipaVideo.bundle` goes to `/Library/Video/UniXNU` on the tablet. The job in `plugin/start` expects `start.sh`, `venusfw` and `venus.mbn` in `/Library/Application Support/UniXNU/Video`.

**Firmware:** `venus.mbn` is Xiaomi's and is not included. Extract it from your own tablet's ROM with `scripts/extract-venus-firmware.py` of UniXNU-pipa-macos27.

## Licence

The driver as a whole is **GPL-2.0-only** ([LICENSE](LICENSE)). Each file names its own licence:

- `VenusDecode.h`, `VenusDecodeTests.c`, `VenusMap.h`: GPL-2.0-only.
- `PipaVenus.*`, `VenusBoard.h`, `VenusTests.c`: GPL-2.0-only for this version; they began as BSD-2-Clause-Patent files of UniXNU-pipa-macos27, whose terms and notices stay ([LICENSES/BSD-2-Clause-Patent.txt](LICENSES/BSD-2-Clause-Patent.txt)).
- `plugin/`, `tools/`, `integration/` and the scripts: BSD-2-Clause-Patent. The patch in `integration/20-pipa-video-plugin-overlay.patch` changes Apple's XNU, which has its own licence.

This is source code only. Do not publish boot images made with it: they contain Apple's files and mix GPL code into a kernel under another licence.

## Credits

- Linux 6.12, `drivers/media/platform/qcom/venus` (GPL-2.0-only): message order and layouts, power sequence, and the buffer size formulas (`hfi_plat_bufs_v6.c`) that `VenusDecode.h` follows. Rewritten for this driver; no Linux file is included.
- [DevEslam1/UniXNU-pipa-macos27](https://github.com/DevEslam1/UniXNU-pipa-macos27) (Eslam Mahmoud): the first bring-up of the chip and its firmware, on which `PipaVenus.*` and `VenusBoard.h` are built.
- [UniXNU](https://github.com/UniXNU): the kernel build and porting work. [QcomIris](https://github.com/UniXNU/QcomIris) is their driver for newer chips and the example for this repository's licence.
