# at32f421-1wire-linux

Linux support for the **AT32F421 1-Wire-to-I2C bridge** (I2C address `0x42`,
register-map version `0x08`).

The bridge runs its own non-blocking 1-Wire manager and publishes a 256-byte
snapshot (ROM table, DS18B20 temperatures, DS2431 block 0, bridge health).
This project exposes that snapshot as files:

1. **`at32f421_w1.ko`** — an I2C client with a small sysfs ABI (`version`,
   `devices`, `temps`, `health`, `speed`, `rtc`, `rescan`, `raw`).
2. **`1wirefs`** — a FUSE3 filesystem at `/run/1wire` with one directory per
   1-Wire device (`28-<rom>`, `2d-<rom>`, `3a-<rom>`) and bridge control files.

The matching firmware lives in
[`a5021/at32f421-1wire`](https://github.com/a5021/at32f421-1wire), branch
`feature/raw-1wire-mailbox`. Register-map version `0x08` also adds a raw
transaction mailbox (reset/write/read/search/touch) for future w1-master use;
the stable driver here uses the published snapshot instead.

## Architecture

```
                     I2C (0x42)
  bridge manager  <-------------->  at32f421_w1  --->  sysfs (temps/raw/...)
  (autonomous)         map          /sys/bus/i2c/devices/3-0042
                                            |
                                         1wirefs
                                            |
                                      /run/1wire
```

The autonomous manager is intentionally left running: it performs the
parasite-power conversions and keeps the snapshot fresh.  The driver only
reads the published map, so it cannot race a 1-Wire transaction.

## Requirements

- Linux kernel headers matching the running kernel
  (`linux-headers-$(uname -r)`).
- `libfuse3-dev` and `pkg-config` for `1wirefs`.
- The bridge on an enabled I2C bus. On ROCK 3A it is on I2C3 (header pins 3/5),
  enabled with the `rockchip-rk3566-i2c3-m0` overlay.

## Build

```sh
make -C kernel          # at32f421_w1.ko
make -C fuse            # 1wirefs
```

## Install and run

```sh
sudo make -C kernel install
sudo make -C fuse install

sudo modprobe at32f421_w1
echo at32f421_w1 0x42 | sudo tee /sys/bus/i2c/devices/i2c-3/new_device

# Kernel temperature summary:
cat /sys/bus/i2c/devices/3-0042/temps

# FUSE view:
sudo 1wirefs --bus 3 --addr 0x42 --mount /run/1wire --foreground
cat /run/1wire/devices/28-*/temperature
```

The DT overlay in [`overlays/at32f421-w1.dts`](overlays/at32f421-w1.dts) can be
installed into `/boot/overlay-user/` and selected with
`user_overlays=at32f421-w1` in `/boot/armbianEnv.txt`.

## Filesystem layout (`1wirefs`)

```
/run/1wire/
  bridge/
    version devices health speed rtc raw rescan
  devices/
    28-<rom>/  id family temperature
    2d-<rom>/  id family eeprom      # first 8 bytes (read-only)
    3a-<rom>/  id family
```

- `temperature` is milli-degrees Celsius from `REG_TEMP`.
- `eeprom` is the first 8 bytes of the DS2431, read-only from `REG_EEPROM`.
- `bridge/speed`, `bridge/rtc` and `bridge/rescan` are writable.
- `bridge/raw` is the full 256-byte map, read-only.

## Limitations

- The stable driver reads the bridge's published snapshot. The firmware's
  raw mailbox can perform arbitrary 1-Wire transactions, but a generic
  `w1_bus_master` is not enabled here: parasite-powered DS18B20 scratchpad
  reads on this bus are marginal without a conversion, which the standard
  `w1_therm` driver performs at probe time.
- DS2431 writes and DS2413 PIO are not exposed in this map-based driver. They
  need the raw mailbox plus a dedicated slave driver; the protocol is
  documented in [`docs/protocol.md`](docs/protocol.md).
- The bridge tracks 16 devices; `REG_DEVICES` may report more.
- The autonomous manager must keep running for temperatures to stay fresh.

## License

MIT. See [`LICENSE`](LICENSE).
