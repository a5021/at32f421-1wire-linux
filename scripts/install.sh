#!/bin/sh
# SPDX-License-Identifier: MIT
#
# Build and install the kernel module, the FUSE daemon and the systemd units.
# Run as root on the target:
#
#   sudo ./scripts/install.sh                # module + 1wirefs + services
#   sudo ./scripts/install.sh --overlay      # DT overlay, 100 kHz
#   sudo ./scripts/install.sh --overlay-400k # DT overlay, 400 kHz measured
#
set -e

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
OVERLAY=
OVERLAY_SRC=

case "${1:-}" in
    --overlay)
        OVERLAY=at32f421-w1
        OVERLAY_SRC="$ROOT/overlays/at32f421-w1.dts"
        ;;
    --overlay-400k)
        OVERLAY=at32f421-w1-400k
        OVERLAY_SRC="$ROOT/overlays/at32f421-w1-400k.dts"
        ;;
    --web)
        WEB=1
        ;;
esac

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

if [ "${WEB:-0}" = "1" ]; then
    echo "== web console =="
    install -D -m 0755 "$ROOT/web/at32w1web.py" /usr/local/sbin/at32w1web.py
    install -D -m 0644 "$ROOT/web/index.html" /usr/local/share/at32w1web/index.html
    install -D -m 0644 "$ROOT/systemd/at32f421-web.service" /etc/systemd/system/at32f421-web.service
    if [ ! -f /etc/at32f421-web.conf ]; then
        cat > /etc/at32f421-web.conf <<'EOF'
AT32WEB_PORT=8080
AT32WEB_BIND=0.0.0.0
AT32WEB_BUS=3
AT32WEB_ADDR=0x42
AT32WEB_TOKEN=
EOF
    fi
    systemctl daemon-reload
    systemctl enable at32f421-web.service
    echo "web console installed; open http://<host>:8080"
fi

if [ -n "$OVERLAY" ]; then
    echo "== device-tree overlay: $OVERLAY =="
    command -v dtc >/dev/null || {
        echo "dtc is required for $1" >&2
        exit 1
    }
    mkdir -p /boot/overlay-user
    dtc -@ -I dts -O dtb -o "/boot/overlay-user/$OVERLAY.dtbo" "$OVERLAY_SRC"
    cp -a /boot/armbianEnv.txt "/root/armbianEnv.txt.pre-at32f421-$(date +%Y%m%d%H%M%S)"
    if grep -q '^user_overlays=' /boot/armbianEnv.txt; then
        current=$(sed -n 's/^user_overlays=//p' /boot/armbianEnv.txt)
        # Drop both bridge variants, keep any other overlays, then append the
        # selected one.  Remove the 400k name first: it has the 100k name as a
        # prefix.
        rest=$(printf ' %s ' "$current" | sed \
            -e 's/ at32f421-w1-400k / /g' \
            -e 's/ at32f421-w1 / /g' \
            -e 's/ at32f421-400k / /g' \
            -e 's/^ *//' -e 's/ *$//')
        if [ -n "$rest" ]; then
            sed -i "s/^user_overlays=.*/user_overlays=$rest $OVERLAY/" \
                /boot/armbianEnv.txt
        else
            sed -i "s/^user_overlays=.*/user_overlays=$OVERLAY/" \
                /boot/armbianEnv.txt
        fi
    else
        echo "user_overlays=$OVERLAY" >> /boot/armbianEnv.txt
    fi
    echo "overlay installed; reboot to let the bridge probe automatically"
fi

echo "done"
