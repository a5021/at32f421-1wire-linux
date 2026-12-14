#!/bin/sh
# SPDX-License-Identifier: MIT
# Instantiate the AT32F421 bridge I2C client.  With an argument "bus-addr"
# (the systemd template instance) that address is used; otherwise bus/addr
# come from /etc/at32f421.conf with 3/0x42 fallback.
set -e
[ -r /etc/at32f421.conf ] && . /etc/at32f421.conf

case "${1:-}" in
    *-*)
        bus=${1%%-*}
        addr=0x${1#*-}
        ;;
    "")
        bus=${AT32_BUS:-3}
        addr=${AT32_ADDR:-0x42}
        ;;
    *)
        bus=$1
        addr=${2:-${AT32_ADDR:-0x42}}
        ;;
esac

modprobe at32f421_w1
dev=$(printf "%d-%04x" "$bus" "$((addr))")
if [ ! -e "/sys/bus/i2c/devices/$dev" ]; then
    echo at32f421_w1 "$addr" > "/sys/bus/i2c/devices/i2c-$bus/new_device"
fi
