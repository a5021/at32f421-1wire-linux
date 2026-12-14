#!/bin/sh
# SPDX-License-Identifier: MIT
#
# Build and install the kernel module, the FUSE daemon and the systemd units.
# Run as root on the target:
#
#   sudo ./scripts/install.sh                # module + 1wirefs + services
#   sudo ./scripts/install.sh --overlay      # DT overlay, 100 kHz (Rock 3A)
#   sudo ./scripts/install.sh --overlay-400k # DT overlay, 400 kHz measured
#   sudo ./scripts/install.sh --overlay-generic --i2c-path /i2c@fe5c0000
#   sudo ./scripts/install.sh --bus 3 --addr 0x42
#
set -e

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
OVERLAY=
OVERLAY_SRC=
OVERLAY_GENERIC=
I2C_PATH=
WEB=0
BUS=
ADDR=

usage() {
    cat <<USAGE
Usage: $0 [options]
  --overlay              install the Rock 3A 100 kHz overlay
  --overlay-400k         install the Rock 3A 400 kHz measured overlay
  --overlay-generic      build an overlay for --i2c-path
  --i2c-path PATH        I2C controller node path (default /i2c@fe5c0000)
  --bus N                I2C bus number written to /etc/at32f421.conf
  --addr ADDR            I2C bridge address (default 0x42)
  --web                  install the optional web console
  -h, --help             show this help
USAGE
}

while [ $# -gt 0 ]; do
    case "$1" in
        --overlay)
            OVERLAY=at32f421-w1
            OVERLAY_SRC="$ROOT/overlays/at32f421-w1.dts"
            ;;
        --overlay-400k)
            OVERLAY=at32f421-w1-400k
            OVERLAY_SRC="$ROOT/overlays/at32f421-w1-400k.dts"
            ;;
        --overlay-generic)
            OVERLAY=at32f421-w1
            OVERLAY_GENERIC=1
            ;;
        --i2c-path)
            [ $# -ge 2 ] || { echo "--i2c-path needs a value" >&2; exit 1; }
            I2C_PATH=$2
            shift
            ;;
        --bus)
            [ $# -ge 2 ] || { echo "--bus needs a value" >&2; exit 1; }
            BUS=$2
            shift
            ;;
        --addr)
            [ $# -ge 2 ] || { echo "--addr needs a value" >&2; exit 1; }
            ADDR=$2
            shift
            ;;
        --web)
            WEB=1
            ;;
        -h|--help)
            usage
            exit 0
            ;;
        *)
            echo "unknown option: $1" >&2
            usage >&2
            exit 1
            ;;
    esac
    shift
done

if [ "$OVERLAY_GENERIC" = "1" ]; then
    I2C_PATH=${I2C_PATH:-/i2c@fe5c0000}
    OVERLAY_SRC=$(mktemp)
    sed "s|@TARGET_PATH@|$I2C_PATH|g" \
        "$ROOT/overlays/at32f421-w1-generic.dts.in" > "$OVERLAY_SRC"
fi

echo "== build =="
make -C "$ROOT/kernel"
make -C "$ROOT/fuse"

echo "== install =="
make -C "$ROOT/kernel" install
make -C "$ROOT/fuse" install

install -D -m 0644 "$ROOT/systemd/at32f421-w1.service" /etc/systemd/system/at32f421-w1.service
install -D -m 0644 "$ROOT/systemd/1wirefs.service" /etc/systemd/system/1wirefs.service
install -D -m 0644 "$ROOT/systemd/at32f421-w1@.service" /etc/systemd/system/at32f421-w1@.service
install -D -m 0644 "$ROOT/systemd/1wirefs@.service" /etc/systemd/system/1wirefs@.service
install -D -m 0644 "$ROOT/systemd/90-at32f421.rules" /etc/udev/rules.d/90-at32f421.rules
install -D -m 0755 "$ROOT/scripts/at32f421-instantiate.sh" /usr/local/sbin/at32f421-instantiate
install -D -m 0755 "$ROOT/scripts/at32f421-fuse.sh" /usr/local/sbin/at32f421-fuse
udevadm control --reload-rules 2>/dev/null || true

if [ ! -f /etc/at32f421.conf ]; then
    cat > /etc/at32f421.conf <<CONF
AT32_BUS=3
AT32_ADDR=0x42
CONF
fi
if [ -n "$BUS" ] || [ -n "$ADDR" ]; then
    cur_bus=$(sed -n 's/^AT32_BUS=//p' /etc/at32f421.conf | tail -1)
    cur_addr=$(sed -n 's/^AT32_ADDR=//p' /etc/at32f421.conf | tail -1)
    sed -i -e "s/^AT32_BUS=.*/AT32_BUS=${BUS:-${cur_bus:-3}}/" \
           -e "s/^AT32_ADDR=.*/AT32_ADDR=${ADDR:-${cur_addr:-0x42}}/" \
           /etc/at32f421.conf
fi

systemctl daemon-reload
systemctl enable at32f421-w1.service
systemctl enable 1wirefs.service

if [ "${WEB:-0}" = "1" ]; then
    echo "== web console =="
    install -D -m 0755 "$ROOT/web/at32w1web.py" /usr/local/sbin/at32w1web.py
    install -D -m 0644 "$ROOT/web/index.html" /usr/local/share/at32w1web/index.html
    install -D -m 0644 "$ROOT/systemd/at32f421-web.service" /etc/systemd/system/at32f421-web.service
    if [ ! -f /etc/at32f421-web.conf ]; then
        conf_bus=$(sed -n 's/^AT32_BUS=//p' /etc/at32f421.conf | tail -1)
        conf_addr=$(sed -n 's/^AT32_ADDR=//p' /etc/at32f421.conf | tail -1)
        cat > /etc/at32f421-web.conf <<CONF
AT32WEB_PORT=8080
AT32WEB_BIND=0.0.0.0
AT32WEB_BUS=${conf_bus:-3}
AT32WEB_ADDR=${conf_addr:-0x42}
CONF
    fi
    systemctl daemon-reload
    systemctl enable at32f421-web.service
    echo "web console installed; open http://<host>:8080"
fi

if [ -n "$OVERLAY" ]; then
    echo "== device-tree overlay: $OVERLAY =="
    command -v dtc >/dev/null || {
        echo "dtc is required for $OVERLAY" >&2
        exit 1
    }
    mkdir -p /boot/overlay-user
    dtc -@ -I dts -O dtb -o "/boot/overlay-user/$OVERLAY.dtbo" "$OVERLAY_SRC"
    if [ "$OVERLAY_GENERIC" = "1" ]; then
        rm -f "$OVERLAY_SRC"
    fi
    if [ -f /boot/armbianEnv.txt ]; then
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
    else
        echo "overlay built at /boot/overlay-user/$OVERLAY.dtbo"
        echo "This system has no /boot/armbianEnv.txt; enable the overlay with"
        echo "your bootloader (extlinux.conf, config.txt, ...) and reboot."
        echo "An overlay is only needed to enable the bus or select 400 kHz;"
        echo "on an already enabled bus the service creates the I2C client."
    fi
fi

echo "done"
