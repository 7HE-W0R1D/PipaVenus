#!/bin/sh
# Starts the video chip: firmware to the kernel, then stages 1 to 4. Does nothing in an image without the driver. Log: /var/log/pipa-video.log
d='/Library/Application Support/UniXNU/Video'
s=$(/usr/sbin/sysctl -n kern.pipa_venus 2>/dev/null) || exit 0
case $s in *"s4 ok"*) exit 0;; esac
/bin/date
"$d/venusfw" "$d/venus.mbn" || exit 1
for n in 1 2 3 4; do /usr/sbin/sysctl kern.pipa_venus=$n || { echo "stage $n failed"; exit 1; }; done
case $(/usr/sbin/sysctl -n kern.pipa_venus) in *"s4 ok"*) ;; *) echo "not ready"; exit 1;; esac
echo "ready after $(/usr/sbin/sysctl -n kern.boottime | /usr/bin/sed 's/.*sec = \([0-9]*\),.*/\1/' | { read b; echo $(( $(/bin/date +%s) - b )); }) s"
