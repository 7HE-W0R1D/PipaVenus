#!/bin/sh
# build-plugin.sh DIR: builds build/PipaVideo.bundle, vtframes, venusfw and venusdec for the tablet; DIR is a UniXNU-pipa-macos27 checkout,
# whose scripts rewrite the pointer authentication instructions and sign ad hoc.
# SPDX-License-Identifier: BSD-2-Clause-Patent
set -e; s=$(cd "${1:?usage: build-plugin.sh PATH/TO/UniXNU-pipa-macos27}/scripts" && pwd); cd "$(dirname "$0")"
b=build/PipaVideo.bundle/Contents; mkdir -p $b/MacOS; cp plugin/Info.plist $b/
c="clang -arch arm64e -mmacosx-version-min=27.0 -O2 -Wall"; fw="-framework CoreFoundation -framework CoreMedia -framework CoreVideo -framework VideoToolbox"
finish() { python3 "$s/rewrite-arm64e-pac.py" "$1" --in-place --verify; python3 "$s/codesign-adhoc.py" --identifier "$2" "$1"; chmod 755 "$1"; }
$c -bundle -fvisibility=hidden plugin/PipaVideo.c plugin/codec_iokit.c $fw -framework IOKit -o $b/MacOS/PipaVideo; finish $b/MacOS/PipaVideo org.unixnu.pipa.video
$c -fobjc-arc plugin/vtframes.m $fw -framework AVFoundation -framework QuartzCore -framework Foundation -o build/vtframes; finish build/vtframes org.unixnu.pipa.vtframes
for p in venusfw venusdec; do $c tools/$p.c -framework IOKit -framework CoreFoundation -o build/$p; finish build/$p org.unixnu.pipa.$p; done
