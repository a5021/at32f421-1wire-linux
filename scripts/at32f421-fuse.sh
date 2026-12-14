#!/bin/sh
# SPDX-License-Identifier: MIT
# Run 1wirefs for the configured bridge.  Optional arguments are a systemd
# template instance ("bus-addr") and a mount point.
set -e
[ -r /etc/at32f421.conf ] && . /etc/at32f421.conf

inst=
if [ -n "${1:-}" ] && [ "${1#*-}" != "$1" ]; then
    inst=$1
    shift
fi
mount_dir=${1:-/run/1wire}
if [ -n "$inst" ]; then
    bus=${inst%%-*}
    addr=0x${inst#*-}
else
    bus=${AT32_BUS:-3}
    addr=${AT32_ADDR:-0x42}
fi
exec /usr/local/sbin/1wirefs --bus "$bus" --addr "$addr" \
    --mount "$mount_dir" --foreground --allow-other
