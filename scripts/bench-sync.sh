#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
#
# Sync the committed Linux tree to the bench and record both repository SHAs.
#
# The firmware binary is not flashed by this script.  Flash it first when the
# wire behaviour or the map changed, then run this script so the recorded SHA
# matches what is actually deployed.
#
# Usage:
#   BENCH=radxa3a FIRMWARE_DIR=/path/to/at32f421-1wire scripts/bench-sync.sh
#
# Environment:
#   BENCH             SSH host alias (default: radxa3a)
#   BENCH_DIR         Linux checkout on the bench (default: /root/at32f421-1wire-linux)
#   FIRMWARE_DIR      firmware checkout (default: ../at32f421-1wire)
#   BENCH_STATE       remote JSON path (default: /root/at32f421-bench-sha.json)
#   ALLOW_DIRTY=1     allow uncommitted trees; only HEAD is synced
#   FORCE_REMOTE=1    allow resetting a dirty bench checkout
set -euo pipefail

BENCH="${BENCH:-radxa3a}"
BENCH_DIR="${BENCH_DIR:-/root/at32f421-1wire-linux}"
FIRMWARE_DIR="${FIRMWARE_DIR:-../at32f421-1wire}"
BENCH_STATE="${BENCH_STATE:-/root/at32f421-bench-sha.json}"
ALLOW_DIRTY="${ALLOW_DIRTY:-0}"
FORCE_REMOTE="${FORCE_REMOTE:-0}"

LINUX_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"

if ! git -C "$FIRMWARE_DIR" rev-parse --git-dir >/dev/null 2>&1; then
    echo "FIRMWARE_DIR is not a git checkout: $FIRMWARE_DIR" >&2
    echo "set FIRMWARE_DIR=/path/to/at32f421-1wire" >&2
    exit 1
fi

PINNED_SHA="$(tr -d '[:space:]' < "$LINUX_DIR/protocol/UPSTREAM_SHA")"
LATEST_PROTOCOL_SHA="$(git -C "$FIRMWARE_DIR" log -1 --format=%H -- protocol)"
if [ "$PINNED_SHA" != "$LATEST_PROTOCOL_SHA" ]; then
    echo "protocol/UPSTREAM_SHA is stale: pinned $PINNED_SHA" >&2
    echo "latest firmware protocol commit: $LATEST_PROTOCOL_SHA" >&2
    exit 1
fi

LINUX_DIRTY="$(git -C "$LINUX_DIR" status --porcelain)"
FIRMWARE_DIRTY="$(git -C "$FIRMWARE_DIR" status --porcelain)"
if [ -n "$LINUX_DIRTY$FIRMWARE_DIRTY" ] && [ "$ALLOW_DIRTY" != 1 ]; then
    echo "refusing to sync with a dirty working tree" >&2
    echo "commit first, or set ALLOW_DIRTY=1 (only HEAD will be synced)" >&2
    exit 1
fi
if [ -n "$LINUX_DIRTY" ]; then
    echo "warning: Linux tree is dirty; only HEAD is synced" >&2
fi
if [ -n "$FIRMWARE_DIRTY" ]; then
    echo "warning: firmware tree is dirty; the recorded SHA is HEAD" >&2
fi

# The vendored protocol files must match the firmware before we sync.
python3 "$LINUX_DIR/scripts/check-manifest.py" --firmware "$FIRMWARE_DIR" >/dev/null

LINUX_SHA="$(git -C "$LINUX_DIR" rev-parse HEAD)"
FIRMWARE_SHA="$(git -C "$FIRMWARE_DIR" rev-parse HEAD)"
PROTOCOL_VERSION="$(python3 - "$FIRMWARE_DIR" <<'PY'
import json
import sys
from pathlib import Path

manifest = Path(sys.argv[1]) / "protocol" / "at32f421_manifest.json"
print(json.loads(manifest.read_text(encoding="utf-8"))["protocol_version"])
PY
)"
DRIVER_VERSION="$(sed -n 's/.*MODULE_VERSION("\(.*\)").*/\1/p' \
    "$LINUX_DIR/kernel/at32f421_w1.c" | head -1)"
LINUX_DIRTY_BOOL="$([ -n "$LINUX_DIRTY" ] && echo true || echo false)"
FIRMWARE_DIRTY_BOOL="$([ -n "$FIRMWARE_DIRTY" ] && echo true || echo false)"

REMOTE_STATUS="$(ssh "$BENCH" "git -C '$BENCH_DIR' status --porcelain")"
if [ -n "$REMOTE_STATUS" ] && [ "$FORCE_REMOTE" != 1 ]; then
    echo "bench checkout is dirty; refusing to reset it" >&2
    echo "commit/clean the bench tree or set FORCE_REMOTE=1" >&2
    exit 1
fi

TMPDIR="$(mktemp -d)"
trap 'rm -rf "$TMPDIR"' EXIT
BUNDLE="$TMPDIR/at32-linux.bundle"
REMOTE_BUNDLE="/tmp/at32-linux-$$.bundle"

git -C "$LINUX_DIR" bundle create "$BUNDLE" main >/dev/null
scp -q "$BUNDLE" "$BENCH:$REMOTE_BUNDLE"

ssh "$BENCH" "git -C '$BENCH_DIR' fetch '$REMOTE_BUNDLE' main:refs/remotes/origin/main && \
    git -C '$BENCH_DIR' reset --hard origin/main"
ssh "$BENCH" "rm -f '$REMOTE_BUNDLE'"

cat > "$TMPDIR/state.json" <<EOF
{
  "bench": "$BENCH",
  "timestamp": "$(date -u +%Y-%m-%dT%H:%M:%SZ)",
  "linux_sha": "$LINUX_SHA",
  "firmware_sha": "$FIRMWARE_SHA",
  "linux_dirty": $LINUX_DIRTY_BOOL,
  "firmware_dirty": $FIRMWARE_DIRTY_BOOL,
  "protocol_version": $PROTOCOL_VERSION,
  "driver_version": "$DRIVER_VERSION"
}
EOF
scp -q "$TMPDIR/state.json" "$BENCH:$BENCH_STATE"

ssh "$BENCH" "BENCH_STATE='$BENCH_STATE' python3 -" <<'PY'
import glob
import json
import os
import subprocess

path = os.environ["BENCH_STATE"]
with open(path, encoding="utf-8") as handle:
    doc = json.load(handle)

doc["bench_hostname"] = os.uname().nodename

versions = glob.glob("/sys/bus/i2c/devices/*-0042/version")
try:
    with open(versions[0], encoding="utf-8") as handle:
        doc["map_version"] = int(handle.read().strip())
except (IndexError, OSError, ValueError):
    doc["map_version"] = None

for key, field in (("module_version", "version"), ("module_path", "filename")):
    try:
        doc[key] = subprocess.check_output(
            ["modinfo", "-F", field, "at32f421_w1"],
            text=True, stderr=subprocess.DEVNULL).strip()
    except (OSError, subprocess.CalledProcessError):
        doc[key] = None

with open(path, "w", encoding="utf-8") as handle:
    json.dump(doc, handle, indent=2, sort_keys=True)
    handle.write("\n")
PY

ssh "$BENCH" "cd '$BENCH_DIR' && make protocol"

echo "bench:    $BENCH"
echo "firmware: $FIRMWARE_SHA$([ "$FIRMWARE_DIRTY_BOOL" = true ] && echo ' (dirty)')"
echo "linux:    $LINUX_SHA$([ "$LINUX_DIRTY_BOOL" = true ] && echo ' (dirty)')"
echo "protocol: $PROTOCOL_VERSION  driver: $DRIVER_VERSION"
ssh "$BENCH" "cat '$BENCH_STATE'"
