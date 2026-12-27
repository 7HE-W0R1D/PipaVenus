#!/bin/sh
# test.sh DIR: host tests, no tablet, firmware or video file needed. DIR is a UniXNU-pipa-macos27 checkout (for SmmuBypass.h).
# SPDX-License-Identifier: BSD-2-Clause-Patent
set -e; p=$(cd "${1:?usage: test.sh PATH/TO/UniXNU-pipa-macos27}/package" && pwd); cd "$(dirname "$0")"; mkdir -p build
f="-std=gnu11 -g -fsanitize=address,undefined"
cc $f -w -idirafter "$p" kernel/VenusTests.c -o build/VenusTests; build/VenusTests
cc $f -w -idirafter "$p" kernel/VenusDecodeTests.c -o build/VenusDecodeTests; build/VenusDecodeTests
cc $f -Wall -Wextra plugin/h264test.c -o build/h264test; build/h264test
