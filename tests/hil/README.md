# HIL tests (Armbian, no RP2040)

These tests exercise the deployed stack: Armbian I2C controller, `at32f421_w1`,
`/dev/at32f421_raw` and the `1wirefs` FUSE mount.  RP2040 is not required.

The logic analyzer is optional for the functional suite and is used for a few
timing/bus captures (`la_capture.py`).  Bench wiring:

| LA channel | Signal |
|---|---|
| D0 | 1-Wire (bridge PA10) |
| D1 | I2C SDA |
| D2 | I2C SCL |
| GND | GND |

## Run on the target

Copy the repository to the target (or use the installed `/root` checkout) and:

```sh
python3 tests/hil/hil.py driver fuse
python3 tests/hil/hil.py direct fault   # stops 1wirefs + unbinds the driver
python3 tests/hil/hil.py soak --minutes 20 --json /tmp/soak.json
```

`direct`/`fault` restore the driver and `1wirefs` in a `finally` block.

Useful environment variables:

- `HIL_I2C_BUS` (default `3`)
- `HIL_I2C_ADDR` (default `0x42`)
- `HIL_RAW` (default `/dev/at32f421_raw`)
- `HIL_FUSE` (default `/run/1wire`)

## Logic analyzer

From the Linux host with sigrok at `C:/tools/sigrok-cli`:

```sh
python3 tests/hil/la_capture.py capture i2c_read --ms 1200
python3 tests/hil/la_capture.py decode C:/tools/hil_i2c_read.sr
python3 tests/hil/la_capture.py stats C:/tools/hil_i2c_read.sr --rate 4m
```

`capture` runs while the test is started separately, for example:

```sh
python3 tests/hil/la_capture.py capture temp --ms 1500 &
sleep 0.3
cat /run/1wire/devices/28-*/temperature >/dev/null
wait
python3 tests/hil/la_capture.py decode C:/tools/hil_temp.sr
```

The decoder mapping is fixed in `la_capture.py` (`D2` SCL, `D1` SDA, `D0`
1-Wire).  `stats` measures SCL high/low/period from the D2 samples.

`direct_probe.py` is a diagnostic runner for transfer-length and map-region
read stability.  Run it after stopping `1wirefs` and unbinding the i2c client.

## CI

`.github/workflows/ci.yml` builds `1wirefs`, compiles the kernel module against
`linux-headers-generic` and syntax-checks the Python helpers on every push.

`hil.yml` is a manual (`workflow_dispatch`) run on a self-hosted runner with
the `rock3a` label.  It runs the functional suites and the dense soak, then
uploads both JSON reports.  Trigger it with:

```sh
gh workflow run hil.yml -f minutes=10 -f threads=12
```


## Coverage

- `direct`: probe, version, 256-byte map + CRC + ROM CRC, pointer
  increment/wrap, read-only writes, invalid speed/command, command while busy,
  torn snapshots, cycle progress, health.
- `driver`: sysfs, temperatures, DS2431 windows (md5) and write/restore,
  DS2413 state/output, `pio`, bridge reset, RTC read/write and a raw-mailbox
  reset.
- `fuse`: EEPROM cold/warm read and cache stability, write/restore, state
  latency, 8 concurrent readers, bridge files and decoded DS2413 latches/pins.
- `lifecycle`: restart `at32f421-w1`, SIGKILL/restart `1wirefs`,
  `rmmod/modprobe`, restart FUSE, RTC sync at probe and RTC survival across
  a bridge reset.
- `fault`: `REG_FAULT` codes 1, 3, 4, 5, 8, 9, 10 and recovery.
- `soak`: 20-minute mixed load; errors, p50/p95/p99/max latency, FUSE RSS,
  new dmesg errors, failed units.

## Known gaps (without RP2040)

- No independent second I2C master.
- No active bit-level injection beyond the firmware `REG_FAULT` codes.
- Absolute SCL timing comes from the logic analyzer, not from the tester.
- The RK3568 host bus is 100 kHz by default.  `bridge/speed=400` changes the
  bridge slave timing, not the host clock.  400 kHz mode uses
  `overlays/at32f421-400k.dts` (DT `clock-frequency = <440000>`) and a
  reboot; the measured SCL is 400.0 kHz.  A direct 400000 request measures
  363.6 kHz because of the controller/bridge clock-stretching overhead.
- The driver splits register reads into a separate pointer write and read.
  The RK3x kernel driver's combined write/read mode corrupts the last data
  bits at 363 kHz; the split form is clean (0/1000 map reads).

## Capture timing

sigrok needs roughly a second to start sampling after the process is spawned.
Short captures of a few `i2cget` calls can miss the traffic entirely; drive a
continuous load for several seconds when capturing the I2C bus.
