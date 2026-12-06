# HIL results — 2026-12-06

400 kHz investigation on the ROCK 3A: why the bridge worked at 400 kHz with
the RP2040 tester but corrupted data with the RK3568 master.

## Symptom

At the 400 kHz device-tree setting (`clock-frequency = <400000>`):

- measured SCL: 2.750 us period, high 1.125 us, low 1.750 us -> 363.6 kHz;
- 256-byte map reads: 73/200 failed;
- single-byte reads returned wrong values about 13 % of the time
  (e.g. magic `0x5a` read as `0x59` or `0x07`);
- a 300 kHz request was clean, a 340 kHz request already failed.

The bridge and wiring were unchanged; only the I2C master changed from the
RP2040 to the RK3568.

## Root cause

The Rockchip `rk3x` I2C driver uses a combined write/read mode when a short
register write is followed by a read in the same `i2c_transfer()`.  At
363 kHz that mode corrupts the last data bits.

Measured with the driver unbound, 1000 one-byte reads of `REG_MAGIC`:

| Transfer form | wrong values |
|---|---:|
| combined write + read (one `i2c_transfer`) | 160/1000 |
| separate pointer write, then read | 0/1000 |

Same for a 32-byte ROM window: combined 57/200 mismatches, split 0/200.
The bridge keeps its register pointer across the STOP, so the split form is
safe.

## Fix

`at32f421_w1.ko` now reads registers as two ordinary transfers:

1. write the register address (normal STOP);
2. read the data (new START).

A new `io_lock` keeps the pointer write and the read atomic with respect to
other driver callers.  `tests/hil/hil.py` uses the same split form for its
direct-I2C tests.

## Results

400 kHz overlay, bridge speed 400:

- `driver` 7/7, `fuse` 5/5, `direct` 13/13, `fault` 7/7, `lifecycle` 4/4;
- 1000/1000 256-byte map reads through the driver, 0 failures;
- `health=0x10 err_bus=0`;
- 7 temperatures, DS2431 md5 unchanged, DS2413 state/output working.

100 kHz regression, same driver:

- all 36 HIL checks pass;
- 1000/1000 map reads, 0 failures.

## Exact 400 kHz

A 400 kHz DT request produces 363.6 kHz measured; 401 kHz and 375 kHz
requests still produce 363.6 kHz.  This is the controller/bridge overhead,
not the data-integrity bug above.

The RP2040 tester calibrated around the same overhead: it requested 440 kHz
to measure 400 kHz.  The same works on the RK3568:

```
clock-frequency = <440000>
SCL: high 1.000 us, low 1.500 us, period 2.500 us -> 400.0 kHz
```

With the split-read driver and the 440 kHz DT request:

- all 36 HIL checks pass;
- 1000/1000 256-byte map reads, 0 failures;
- `health=0x10 err_bus=0`.

So **400.0 kHz measured is achievable**; use `clock-frequency = <440000>` in
the 400 kHz overlay.  A direct 400000 request is not enough because of the
clock-stretching/overhead.

## Reproduce

```sh
# install tests/hil/overlays/at32f421-400k.dts as /boot/overlay-user/...
# user_overlays=at32f421-400k in /boot/armbianEnv.txt, reboot
python3 tests/hil/hil.py driver fuse direct fault lifecycle
```

## Captures

- `tests/hil/captures/hil_i2c363k.sr` — 400 kHz setting, SCL timing;
- `tests/hil/captures/hil_i2c100_full.sr` — 100 kHz reference.

## Dense 10-minute test

At the measured 400.0 kHz setting, 12 threads, 7 temperatures:

- **1,448,127 operations, 0 errors**;
- health before/after `0x00 err_bus=0`;
- final 100 map reads: 0 failures;
- no new dmesg errors, 0 failed units;
- FUSE RSS 1948 -> 2116 KB (+8.6 %).

| Workload | samples | p50 | p99 | max |
|---|---:|---:|---:|---:|
| map (256 B) | 55,606 | 64.7 ms | 74.8 ms | 86.3 ms |
| all temps (7 files) | 2,004 | 905.8 ms | 929.2 ms | 940.3 ms |
| state | 9,308 | 129.4 ms | 141.4 ms | 151.0 ms |
| cached EEPROM | 500,000 | 0.32 ms | 2.63 ms | 1449 ms (cold) |

Two fixes were needed for this run:

- `1wirefs` now opens all files with `direct_io`, so a short generated
  answer cannot be cached as a zero-padded page (the dense test caught
  trailing NULs in temperature reads).
- `at32f421_w1` now retries magic/version mismatches and failed chunks
  instead of returning `-ENODEV` on the first bad map attempt.

## Production overlay and final regression

The 400 kHz setup is now a normal overlay, not a test-only file:

- `overlays/at32f421-w1-400k.dts` enables I2C3, adds the bridge client and
  sets `clock-frequency = <440000>` (400.0 kHz measured).
- `scripts/install.sh --overlay-400k` installs it and selects
  `user_overlays=at32f421-w1-400k`.
- `scripts/install.sh --overlay` remains the 100 kHz client overlay.

After the final driver/FUSE changes (`direct_io`, map retries, clear
attribute, split reads), the full HIL suite was rerun on both overlays:

- 400 kHz production overlay: 36/36 checks;
- 100 kHz production overlay: 36/36 checks;
- 1000/1000 map reads on the final 400 kHz setup, `health=0x00`;
- services active, 0 failed units.

The dense 10-minute test above was run on the same 400 kHz setup.

## Temperature cache

`1wirefs` now keeps the 256-byte map for 200 ms.  One directory traversal or
a seven-file temperature read shares one map fetch instead of refreshing it
for every file.  `bridge/raw` still forces a fresh read.

- sequential 7-temperature loop: p50 **2.6 ms** (was ~900 ms under load);
- dense 2-minute test after the cache: temp p50 **10.5 ms**, p99 71.6 ms;
- map p50 47.7 ms, state p50 95.9 ms, cached EEPROM p50 0.78 ms;
- 0 errors, health `0x00`, final 100 map reads 0 failures.

The 10-minute dense result above was taken before this cache; the 2-minute
dense run after it is clean.  The cache only reduces FUSE-side map fetches,
it does not change the I2C transactions themselves.

## DS2431 write recovery

The write itself was already programming the EEPROM, but the bridge could
reset right after `CMD=9` because the manager started the periodic DS2413
sample immediately after Copy Scratchpad.  Firmware `v0.8.1` transitions to
`MGR_PUBLISH` instead and lets the next 1-Wire cycle take the PIO sample.

Bench results for three write/restore cycles on block 14:

- all writes returned success and read back correctly;
- first write after boot: ~8.5 s;
- subsequent writes: ~0.3 s;
- `health=0x10 err_bus=0` (recovered, no software reset during the writes).

FUSE `eeprom` is writable again.  HIL covers both the raw
`AT32_IOC_DS2431_WRITE` ioctl (`V29`) and the FUSE file write (`F31`), each
writing a block and restoring the original contents.

## Final regression (2026-12-06)

Production 400 kHz overlay (`clock-frequency = <440000>`, measured 400.0 kHz):

- full HIL suite: **39/39** checks (includes RTC, raw mailbox, DS2431
  write/restore through both the ioctl and FUSE);
- 1000/1000 map reads, `health=0x00 err_bus=0`;
- 7 temperatures, DS2413 state `0x5a`, 0 failed units.

Production 100 kHz overlay:

- driver + FUSE subset: **15/15** checks, including DS2431 write/restore and
  RTC/raw tests.

The target is left on the 400 kHz production overlay, bridge speed 400,
services active.

## Final 10-minute soak (after cache, RTC sync and write support)

12 threads, measured 400.0 kHz, production overlay:

- **776,317 operations, 0 functional errors**;
- final 100 map reads: 0 failures;
- no new dmesg errors, 0 failed units;
- FUSE RSS 1944 -> 2168 KB (+11.5 %);
- bridge `health=0x11`, `err_bus=3`: three controller-level BUSERR events
  were latched during the run and all were recovered by the driver; none
  produced a data error.

| Workload | samples | p50 | p99 | max |
|---|---:|---:|---:|---:|
| map (256 B) | 69,736 | 47.7 ms | 72.2 ms | 95.8 ms |
| all temps (7 files, 200 ms cache) | 131,508 | 11.0 ms | 71.9 ms | 93.7 ms |
| state | 12,099 | 95.8 ms | 124.9 ms | 139.5 ms |
| cached EEPROM | 500,000 | 0.80 ms | 4.0 ms | 1377 ms (cold) |

RTC sync was verified separately: writing `946684800` (2000-01-01) and
rebinding the i2c client made the driver set the bridge RTC back to the host
time (`bridge RTC synced to ...` in dmesg).

## Decoded DS2413 PIO

`latches` and `pins` files decode the raw DS2413 byte into 0..3 values.
The full 400 kHz HIL suite with them passes **41/41** (`F35` verifies the
four latch values and restores the original; `L05` verifies the RTC sync
after an i2c client rebind).  The bridge-reset test (`V26`) saves and
restores the bridge speed, so a 400 kHz run stays at 400 kHz for every
suite and afterwards.

## Audit hardening (v0.9.4 / firmware v0.8.2)

Kernel and FUSE changes were validated on the bench at 400 kHz:

- full HIL suite: **42/42** (new `L06` included) after the kernel/FUSE
  hardening and again after firmware v0.8.2;
- 2-minute dense soak: 0 errors, `health=0x00 err_bus=0`, final 100 map
  reads 0 failures (the new 100 ms kernel map cache reduced map p50 from
  ~47 ms to ~15 ms and removed the BUSERR latches seen before);
- `state` reads now retry a corrupted PIO marker and fall back to the raw
  ioctl, so a single bus glitch no longer surfaces as `invalid`;
- `dense.py` records the EEPROM baseline at start instead of comparing
  against a value from another bench session;
- final 10-minute soak (12 threads, 400 kHz): **325,137 operations, 0
  errors**, `health=0x00 err_bus=0` for the whole run, final 100 map reads
  0 failures, no new dmesg errors, 0 failed units.  Unlike the previous
  build, no controller BUSERR was latched at all.  Map p50 14.6 ms (was
  47.7 ms), EEPROM p50 14.9 ms, state p50 31.1 ms.  The 12-thread synthetic
  load keeps the client CPUs busy, so temp p50 is ~111 ms; idle reads are
  ~0.4 ms per temperature file.
- RTC backup verified across a bridge system reset: the bridge kept the host
  time (`rtc` advanced normally) instead of re-initialising to 2000-01-01.

The new lifecycle check `L06` sets a known RTC value, resets the bridge and
verifies the time survives.

## 30-minute full-stack soak (2026-12-06)

`dense.py` for 30 minutes with 12 threads, plus a parallel web poller that
exercised the REST/ioctl paths (`/api/status` 1 s, `/api/map` and `/api/pio`
5 s, `/api/eeprom` 15 s).

- **949,011 operations, 0 errors**, final 100 map reads 0, dmesg clean,
  0 failed units;
- map p50 14.8 ms / p99 39.2 ms;
- temps p50 117 ms / p99 217 ms (12-thread client CPU saturation; idle is
  ~0.4 ms per file);
- DS2413 state p50 31.8 ms / p99 64 ms;
- cached EEPROM p50 15.5 ms / p99 50.4 ms;
- FUSE RSS 2044 -> 2212 KB (+8.2 %);
- web poller: 2474 requests, 0 non-200 / bad JSON.

`health` latched 3 controller BUSERR events during the run (`err_bus=3`, no
data errors, no dmesg errors); the earlier 10-minute soak without the web
poller had none.  The extra I2C/ioctl traffic from the web poller is the
likely trigger; all three were absorbed by the driver retries.  EEPROM
contents and the DS2413 latch were unchanged; `health` was cleared and the
target left at 400 kHz with `health=0x00`.

## 30-minute full-stack soak after the security/robustness pass

`dense.py` 30 minutes, 12 threads, plus the web poller (`/api/status` 1 s,
`/api/map` and `/api/pio` 5 s, `/api/eeprom` 15 s).  Firmware v0.8.4,
kernel 0.10.22.

- **968,386 operations, 0 errors**, final 100 map reads 0, dmesg clean,
  0 failed units;
- map p50 14.7 ms / p99 37.7 ms;
- temps p50 112 ms / p99 209 ms (client CPU bound; idle ~0.4 ms/file);
- DS2413 state p50 30.9 ms / p99 61.6 ms;
- cached EEPROM p50 15.1 ms / p99 48.1 ms;
- FUSE RSS 2024 -> 2192 KB (+8.3 %);
- web poller: 2618 requests, 0 fails.

`health` latched **6 controller BUSERR** events (`err_bus=6`) with no data
errors and no dmesg errors; the driver retries absorbed all of them.  The
BIOS-level rate is low (~0.2/min) and varies run to run (3 in the previous
30-minute run).  Health was cleared afterwards.
