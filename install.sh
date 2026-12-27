#!/bin/sh
# install.sh DIR: adds the video decoder to a checkout of UniXNU-pipa-macos27
# SPDX-License-Identifier: BSD-2-Clause-Patent
set -e
here=$(cd "$(dirname "$0")" && pwd); d=${1:?usage: install.sh PATH/TO/UniXNU-pipa-macos27}
[ -f "$d/package/PipaVenus.cpp" ] || { echo "$d is not a UniXNU-pipa-macos27 checkout"; exit 1; }
git -C "$d" apply --check "$here/integration/UniXNU-pipa-macos27.patch"
git -C "$d" apply "$here/integration/UniXNU-pipa-macos27.patch"
cp "$here"/kernel/* "$d/package/"
cp "$here/integration/20-pipa-video-plugin-overlay.patch" "$d/patches/xnu-12377/"
echo "installed into $d"
