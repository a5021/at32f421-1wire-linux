#!/bin/sh
# SPDX-License-Identifier: MIT
#
# Build and install the kernel module, the FUSE daemon and the systemd units.
# Run as root on the target:
#
#   sudo ./scripts/install.sh              # module + 1wirefs + services
#   sudo ./scripts/install.sh --overlay    # also install the DT overlay
#
set -e

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
WITH_OVERLAY=0

[ "$1" = "--overlay" ] && WITH_OVERLAY=1

echo "== build =="
make -C "$ROOT/kernel"
make -C "$ROOT/fuse"

echo "== install =="
make -C "$ROOT/kernel" install
make -C "$ROOT/fuse" install

install -D -m 0644 "$ROOT/systemd/at32f421-w1.service" /etc/systemd/system/at32f421-w1.service
install -D -m 0644 "$ROOT/systemd/1wirefs.service" /etc/systemd/system/1wirefs.service

systemctl daemon-reload
systemctl enable at32f421-w1.service
systemctl enable 1wirefs.service

if [ "$WITH_OVERLAY" = "1" ]; then
    echo "== device-tree overlay =="
    command -v dtc >/dev/null || {
        echo "dtc is required for --overlay" >&2
        exit 1
    }
    mkdir -p /boot/overlay-user
    dtc -@ -I dts -O dtb -o /boot/overlay-user/at32f421-w1.dtbo \
        "$ROOT/overlays/at32f421-w1.dts"
    cp -a /boot/armbianEnv.txt "/root/armbianEnv.txt.pre-at32f421-$(date +%Y%m%d%H%M%S)"
    if grep -q '^user_overlays=' /boot/armbianEnv.txt; then
        grep -q 'at32f421-w1' /boot/armbianEnv.txt || \
            sed -i 's/^user_overlays=\(.*\)/user_overlays=\1 at32f421-w1/' /boot/armbianEnv.txt
    else
        echo 'user_overlays=at32f421-w1' >> /boot/armbianEnv.txt
    fi
    echo "overlay installed; reboot to let the bridge probe automatically"
fi

echo "done"
