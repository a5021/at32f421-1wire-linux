# HIL results — 2026-12-05

> The 400 kHz failure described below was resolved on 2026-12-06: the RK3x
> I2C driver's combined write/read mode corrupted the last bits.  The driver
> now uses split transfers.  See
> [`hil-results-20261206.md`](hil-results-20261206.md).

Target: ROCK 3A, Armbian 26.11.5 (noble), kernel
`6.18.65-current-rockchip64`, bridge at I2C-3 `0x42`, firmware
`7e50921`, merged to `main` as `v0.8.0`; driver `tests/hil` branch.

## Functional suite

| Suite | Checks | Result |
|---|---:|---|
| `driver` (sysfs, DS2431 windows, DS2413, reset) | 7 | PASS |
| `fuse` (cache, read-only EEPROM, concurrency) | 5 | PASS |
| `direct` (i2c-dev, map/CRC, pointer, 400 kHz) | 13 | PASS |
| `fault` (`REG_FAULT` 1/3/4/5/8/9/10) | 7 | PASS |
| `lifecycle` (restart, SIGKILL, rmmod/modprobe) | 4 | PASS |

Key measurements:

- DS2431: all 128 bytes; md5 `0db035207013638c76c04769f5deb0aa`.
- FUSE EEPROM: cold 1.27–1.32 s, warm 2 ms.
- `state`: 4 ms average through FUSE; stable `0x5a`.
- DS2413 latch mapping: 0→`0xf0`, 1→`0xd2`, 2→`0x78`, 3→`0x5a`.
- 8 concurrent readers: 0 errors.
- `cycle`: 2 → 4 over 3.5 s (autonomous manager alive).
- 400 kHz path: speed readback 1, map CRC valid, restored to 100 kHz.

## Logic analyzer (Saleae Logic, fx2lafw)

Wiring: D0 = 1-Wire, D1 = SDA, D2 = SCL.

### I2C @ 100 kHz

Capture `captures/hil_i2c100_good.sr`, decoded:

```
Address write: 42  ACK
Data write: 01     ACK
Start repeat
Address read: 42   ACK
Data read: 08      NACK
```

SCL: period median 10.000 µs → **100.0 kHz**, high/low 5.0 µs.

### 1-Wire

Capture `captures/hil_1wire.sr` (1.5 s, 4 MHz):

| Pulse | n | min | median | max | spec |
|---|---:|---:|---:|---:|---|
| reset low | 10 | 480.5 µs | 480.5 µs | 481.0 µs | 480–960 µs |
| presence | 10 | 156.8 µs | 157.0 µs | 157.2 µs | 60–240 µs |
| write-1/read low | 570 | 4.7 µs | 5.5 µs | 6.0 µs | 1–15 µs |
| write-0 low | 694 | 28.7 µs | 60.2 µs | 60.5 µs | 60–120 µs |
| high (max) | — | — | — | 607 ms | strong pull-up/convert |

### I2C probe check and 400 kHz experiment

D1/D2 are connected; the earlier empty captures were too short relative to
sigrok's USB startup and missed the short `i2cget` bursts.  A continuous load
captured the bus correctly.

Setting `bridge/speed=400` changes only the bridge slave timing register; the
RK3568 controller stays at its DT clock.  A real 400 kHz run used a test
overlay (`tests/hil/overlays/at32f421-400k.dts`,
`clock-frequency = <400000>` on `/i2c@fe5c0000`) and a reboot.

Measured with the overlay active:

```
of_node clock-frequency = 0x00061A80 (400000)
SCL period median = 2.750 us -> 363.6 kHz
SCL high median = 1.125 us, low median = 1.750 us
i2c decode: Address write 42 / Data write 01 / Address read 42 / Data read 08
```

The controller produces **363.6 kHz**, not exactly 400 kHz (divider
granularity), which is still within Fast-mode.

Reliability at that clock on the current wiring:

| Test | Result |
|---|---|
| 1000 single-byte `i2cget` | 0 failures |
| 200 × 256-byte map reads through the driver | **73 failures (36.5 %)** |
| driver probe after unbind | failed twice with `-ENODEV`/`-EAGAIN`, bound on the 3rd attempt |
| `direct` D10 torn-snapshot check | map CRC mismatch |
| 8 concurrent FUSE readers | 5 I/O errors |

The I2C frames themselves are clean enough for one-byte accesses, but long
256-byte map reads are not reliable.  This matches the RP2040 tester note:
400 kHz needs 2.2 kΩ pull-ups and short wires; the ROCK 3A header wiring does
not meet that here.

**Decision:** revert to the controller default 100 kHz.  After reboot:
`clock-frequency` property absent, 200/200 map reads pass, driver+FUSE 12/12.
The 400 kHz overlay remains under `tests/hil/overlays/` for a repeat after
the pull-ups are changed.

## Soak — 20 minutes

Four load loops: all temperatures, `state`, cached EEPROM and `raw` map.

| Workload | samples | p50 | p95 | p99 | max |
|---|---:|---:|---:|---:|---:|
| all temperatures (7 files) | 2959 | 212.1 ms | 212.4 ms | 212.7 ms | 291.0 ms |
| `state` | 5179 | 26.2 ms | 39.3 ms | 52.6 ms | 62.4 ms |
| `raw` map | 5178 | 26.2 ms | 39.2 ms | 39.5 ms | 62.6 ms |
| cached EEPROM | 2396 | 0.4 ms | 0.5 ms | 0.6 ms | 1109.3 ms (cold) |

- I/O errors: **0** in every workload.
- `1wirefs` RSS: 1984 KB → 2004 KB (+20 KB, ~1 %).
- New dmesg errors: **0**; failed units: **0**.

The 212 ms for the temperature loop is seven file reads; each read refreshes
the 256-byte map.  It is a candidate for a short map cache in `1wirefs`, but
not a stability problem.

## Lifecycle

The first lifecycle run found a real service bug: `RuntimeDirectory=1wire`
pointed at the FUSE mountpoint.  After `SIGKILL`, the dead mount made systemd
fail with `status=233/RUNTIME_DIRECTORY` and the service hit its restart
limit.  `systemd/1wirefs.service` now:

- runs `fusermount3 -uz /run/1wire` before start if the path is still mounted;
- creates `/run/1wire` itself (no `RuntimeDirectory`);
- cleans up a stale mount in `ExecStopPost`.

After the fix: `L01` restart, `L02` SIGKILL/restart, `L03` `rmmod/modprobe`
and `L04` FUSE restart all PASS.

## Notes / gaps

- The RK3568 host bus runs at 100 kHz by default.  With a 400 kHz DT overlay
  it runs at 363.6 kHz, but long map reads fail ~36 % on the current wiring;
  keep 100 kHz until the bus has 2.2 kΩ pull-ups.
- DS2431 writes remain out of scope (FUSE read-only, raw ioctl experimental).
