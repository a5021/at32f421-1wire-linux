#!/usr/bin/env bash
# Bench host provisioning for the AT32F421 1-Wire bridge.
#
# Brings the bench stack to a known-good state:
#   1. stop the web/metrics/fuse services,
#   2. detach and unload the bridge module,
#   3. reload the module and (re)create the I2C client,
#   4. start the services again,
#   5. wait for and verify the bridge map version.
#
# Intended to run on the bench host (root), e.g.
#   ssh root@radxa3a 'bash -s' < scripts/bench-provision.sh

set -euo pipefail

BUS="${AT32_BUS:-3}"
ADDR7="${AT32_ADDR7:-0x42}"
ADDR7_N=$((ADDR7 & 0xff))
CLIENT_DIR="/sys/bus/i2c/devices/$(printf '%d-%04x' "$BUS" "$ADDR7_N")"
MODULE=at32f421_w1
EXPECT="${AT32_EXPECT_VERSION:-8}"

stop_stack() {
    systemctl stop at32f421-web.service at32f421-metrics.service 1wirefs.service \
        >/dev/null 2>&1 || true
}

provision() {
    stop_stack
    if [ -e "/sys/bus/i2c/devices/$(printf '%d-%04x' "$BUS" "$ADDR7_N")" ]; then
        echo "$(printf '%d-%04x' "$BUS" "$ADDR7_N")" \
            > "/sys/bus/i2c/drivers/${MODULE}/unbind" || true
    fi
    rmmod "$MODULE" >/dev/null 2>&1 || true
    modprobe "$MODULE"
    if [ ! -e "$CLIENT_DIR" ]; then
        echo "$MODULE $ADDR7" > "/sys/bus/i2c/devices/i2c-${BUS}/new_device"
    fi
}

start_stack() {
    systemctl start 1wirefs.service at32f421-web.service at32f421-metrics.service
}

wait_version() {
    local got=""
    for _ in $(seq 1 30); do
        got="$(cat "$CLIENT_DIR/version" 2>/dev/null || echo 0)"
        if [ "$got" = "$EXPECT" ]; then
            return 0
        fi
        sleep 1
    done
    return 1
}

main() {
    provision
    start_stack
    if ! wait_version; then
        echo "bench-provision: bridge version mismatch (got ${EXPECT}, want ${EXPECT})" >&2
        return 1
    fi
    echo "bench-provision: bridge up, map version ${EXPECT}"
}

main "$@"
