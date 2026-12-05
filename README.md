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

![Architecture: 1-Wire devices, AT32F421 bridge, Linux driver and 1wirefs](docs/architecture.svg)

The autonomous manager is intentionally left running: it performs the
parasite-power conversions and keeps the 256-byte snapshot fresh.  The driver
only reads the published map, so it cannot race a 1-Wire transaction.

There are two paths into the bridge:

- **Snapshot path** (solid): the manager publishes the map, `at32f421_w1`
  reads it in 32-byte frames with CRC16 retries, and `1wirefs` turns it into
  temperatures and the bridge control files.
- **Raw mailbox path** (dashed): DS2431 windows, DS2413 writes and
  `AT32_IOC_RAW_XFER` use short raw transactions; the bridge reinitialises its
  1-Wire engine when the transaction finishes.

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
    2d-<rom>/  id family eeprom      # 128 bytes, block read/write
    3a-<rom>/  id family state output
```

- `temperature` is milli-degrees Celsius from `REG_TEMP`.
- `eeprom` is the 128-byte DS2431.  The first read fetches it in four 32-byte
  raw windows and caches it (about 1.7 s); later reads are instant.  The file
  is read-only through FUSE by default because DS2431 writes are still
  unreliable on this bench; the raw ioctl remains available for experiments.
- `state` is the DS2413 PIO byte sampled by the bridge once per autonomous
  cycle and exposed as `/sys/bus/i2c/devices/<bus>-0042/pio`; reads are short
  register reads with no 1-Wire transaction (about 35 ms through FUSE).
- `output` writes a 0..3 latch value through the raw mailbox.
- `bridge/speed`, `bridge/rtc`, `bridge/rescan` and `bridge/reset` are
  writable.
- `bridge/raw` is the full 256-byte map, read-only.

## Hardware-in-the-loop tests

`tests/hil/` contains the Armbian-side test suite (no RP2040): direct I2C
conformance, driver/misc ioctls, FUSE/cache, fault injection and a soak run.
See [`tests/hil/README.md`](tests/hil/README.md).  The optional logic-analyzer
helper uses a Saleae Logic (fx2lafw) with D0=1-Wire, D1=SDA, D2=SCL.

## Limitations

- The stable driver reads the bridge's published snapshot. The firmware's
  raw mailbox can perform arbitrary 1-Wire transactions, but a generic
  `w1_bus_master` is not enabled here: parasite-powered DS18B20 scratchpad
  reads on this bus are marginal without a conversion, which the standard
  `w1_therm` driver performs at probe time.
- DS2413 PIO works.  On the bench the raw status byte maps to latch values
  0..3 as `0xf0`, `0xd2`, `0x78`, `0x5a`; the low nibble carries the latch
  bits, so the file reports the hardware byte unchanged.
- DS2431 **write** is implemented through the firmware manager
  (`CMD_EEPROM_WRITE`) and the raw `AT32_IOC_DS2431_WRITE` ioctl, but remains
  experimental: some writes succeed and some time out, so FUSE exposes the
  EEPROM read-only.  Reads of all 128 bytes work.
- The bridge tracks 16 devices; `REG_DEVICES` may report more.
- The autonomous manager must keep running for temperatures to stay fresh.

## License

MIT. See [`LICENSE`](LICENSE).
