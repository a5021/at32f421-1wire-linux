# at32f421-1wire-linux

Linux support for the **AT32F421 1-Wire-to-I2C bridge** (I2C address `0x42`,
register-map version `0x08`).

The project provides two frontends over the same bridge:

1. **`at32f421_w1.ko`** — an I2C client that registers a Linux `w1_bus_master`.
   The standard `w1_therm`, `w1_ds2431` and `w1_ds2413` drivers then expose the
   devices through `/sys/bus/w1/devices/`.
2. **`1wirefs`** — a FUSE filesystem mounted at `/run/1wire`, presenting a
   stable, human-friendly tree for scripts and applications.

The bridge firmware must implement the raw 1-Wire mailbox added in register-map
version `0x08` (see [`docs/protocol.md`](docs/protocol.md)). The matching
firmware lives in
[`a5021/at32f421-1wire`](https://github.com/a5021/at32f421-1wire), branch
`feature/raw-1wire-mailbox`.

## Architecture

```
                 I2C (0x42)                 w1 core
  userspace  <-------------->  at32f421_w1  <-------->  w1_therm
  1wirefs    raw mailbox       (w1 master)              w1_ds2431
  (FUSE)                                                  w1_ds2413
      \                                                      |
       \---------------- /sys/bus/w1/devices ----------------/
```

The kernel driver pauses the bridge's autonomous sensor manager while it is
bound and performs every 1-Wire access through the raw mailbox. This avoids
the bridge's periodic search/convert cycle racing a host-initiated transaction.
On module unload the driver issues `REG_CMD=6` (software reset), which returns
the bridge to its standalone manager.

## Requirements

- Linux with the `wire`, `w1_therm`, `w1_ds2431` and `w1_ds2413` modules
  (Armbian 26.11 / kernel 6.18 is the tested target).
- Kernel headers matching the running kernel (`linux-headers-$(uname -r)`).
- `libfuse3-dev` and `pkg-config` for `1wirefs`.
- The bridge on an enabled I2C bus. On ROCK 3A the bridge is on I2C3
  (header pins 3/5), enabled with the `rockchip-rk3566-i2c3-m0` overlay.

## Build

```sh
make -C kernel          # at32f421_w1.ko
make -C fuse            # 1wirefs
```

## Install and run

```sh
sudo make -C kernel install      # modules_install + depmod
sudo make -C fuse install        # /usr/local/sbin/1wirefs

sudo modprobe wire
sudo modprobe w1_therm
sudo modprobe w1_ds2431
sudo modprobe w1_ds2413
sudo modprobe at32f421_w1

# Instantiate the bridge on i2c-3 at 0x42 (or use the DT overlay).
echo at32f421_w1 0x42 | sudo tee /sys/bus/i2c/devices/i2c-3/new_device

# Standard w1 interface:
ls /sys/bus/w1/devices/
cat /sys/bus/w1/devices/28-*/w1_slave
sudo dd if=/sys/bus/w1/devices/2d-*/eeprom bs=128 count=1 | hexdump -C
echo 1 | sudo tee /sys/bus/w1/devices/3a-*/output

# Optional FUSE view:
sudo 1wirefs --bus 3 --addr 0x42 --mount /run/1wire --foreground
```

The DT overlay in [`overlays/at32f421-w1.dts`](overlays/at32f421-w1.dts) can be
installed into `/boot/overlay-user/` and selected with
`user_overlays=at32f421-w1` in `/boot/armbianEnv.txt`; it adds the `0x42` child
to `i2c3` so the module probes automatically.

## Filesystem layout (`1wirefs`)

```
/run/1wire/
  bridge/
    version devices paused health speed rtc raw rescan
  devices/
    28-<rom>/  id family temperature w1_slave
    2d-<rom>/  id family eeprom
    3a-<rom>/  id family state output
```

- `eeprom` is the 128-byte DS2431 EEPROM (read/write through `w1_ds2431`).
- `output` is the DS2413 PIO latch (write through `w1_ds2413`).
- `bridge/raw` is the full 256-byte published map, read-only.
- `bridge/rescan`, `bridge/speed` and `bridge/rtc` are writable.

If the kernel module is not loaded, `1wirefs` falls back to the bridge's
published map over `/dev/i2c-N`: bridge status and per-device ROM/temperature
are available read-only, but there is no `w1_slave`, full EEPROM or PIO access.

## Limitations

- The bridge tracks 16 devices; `REG_DEVICES` may report more.
- The firmware's search is a normal ROM search. Alarm search is not
  implemented, so `W1_ALARM_SEARCH` returns all devices.
- The raw mailbox TX buffer is 25 bytes; the driver splits longer block writes.
- The autonomous manager is paused while the module is bound.
- A 400 kHz bridge timing is supported, but the I2C master speed is set by the
  SoC bus configuration, not by this driver.

## License

MIT. See [`LICENSE`](LICENSE).
