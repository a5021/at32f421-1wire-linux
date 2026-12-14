# Device-tree overlays

The driver itself is board independent: it binds to any I2C bus through the
`a5021,1wire-bridge` compatible string (the older `a5021,at32f421-1wire`
string remains supported as a fallback) or through the `at32f421_w1`
i2c_device_id.

On a board whose I2C bus is already enabled, no overlay is required.  Point
`/etc/at32f421.conf` at the bus and address and let `at32f421-w1.service`
instantiate the client:

```sh
sudo ./scripts/install.sh --bus 3 --addr 0x42
```

An overlay is only needed to enable a disabled bus or to change its clock
frequency (for example 400 kHz).  The files in this directory are examples:

- `at32f421-w1.dts` — ROCK 3A, I2C3 M0, 100 kHz.
- `at32f421-w1-400k.dts` — ROCK 3A, I2C3 M0, 400 kHz measured.
- `at32f421-w1-generic.dts.in` — template with `@TARGET_PATH@`; build it with
  `install.sh --overlay-generic --i2c-path /path/to/i2c@node`.

Board-specific notes:

- Rockchip RK3x controllers need split write/read I2C transfers at 400 kHz;
  the driver detects `rockchip,rk3x-i2c` automatically.  Override with the DT
  properties `a5021,split-transfers;` / `a5021,post-stop-us = <N>;` or the
  module parameters `split_xfer=1|0` and `settle_us=N`.
- The 440 kHz requested in the 400 kHz overlay is specific to the ROCK 3A
  board/trace; measure and calibrate on a different board.
- Multiple bridges can be instantiated with the template units
  `at32f421-w1@3-0042.service` and `1wirefs@3-0042.service`.  The misc device
  is named `at32f421_raw0`, `at32f421_raw1`, ... and the bridge sysfs node
  has a `raw_dev` attribute; `1wirefs` discovers it automatically.
