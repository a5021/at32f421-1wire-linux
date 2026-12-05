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
