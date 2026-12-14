# at32f421-1wire-linux

**Hardware and firmware:** [a5021/at32f421-1wire](https://github.com/a5021/at32f421-1wire)

Linux support for the **AT32F421 1-Wire-to-I2C bridge**.

The bridge is a small board that owns a 1-Wire bus and exposes it over I2C at
address `0x42`. It scans the bus and keeps a 256-byte register map fresh:
device ROMs, DS18B20 temperatures, DS2431 data and bridge health. It also
samples the DS2413 PIO line once per cycle and caches the last good 9-byte
scratchpad of every DS18B20 in a separate bank. This repository turns those
interfaces into normal Linux files and attributes. The driver expects bridge
register-map version `0x08`.

The shared protocol contract, version policy and change checklist live in
[`protocol/README.md`](protocol/README.md).

## What this repository provides

| Component | What it does |
|---|---|
| `at32f421_w1.ko` | I2C client driver. Exposes sysfs attributes, the `at32f421` hwmon device and `/dev/at32f421_raw`. |
| `1wirefs` | FUSE3 filesystem at `/run/1wire`, with one directory per 1-Wire device. |
| `web/` | Zero-dependency bench console with Sensors, DS18B20, mailbox, EEPROM and raw views. |
| `protocol/` | Shared register map, decode helpers, vectors and ioctl definitions. |
| `overlays/` | Board overlay examples and a generic `@TARGET_PATH@` template. |
| `systemd/` | Ready-to-use service units. |
| `tests/hil/` | Armbian hardware-in-the-loop tests. |

## Supported devices

| Device | Function | Linux access |
|---|---|---|
| DS18B20 | temperature sensor | `temperature` (read); hwmon `tempN_input` / `tempN_label` / `tempN_max` / `tempN_min` / `tempN_fault` |
| DS2431 | 128-byte EEPROM | `eeprom` (block read/write) |
| DS2413 | two-channel PIO | `state` (read), `output` (write 0..3) |

Every DS18B20 also gets a `scratchpads` entry in the driver's sysfs directory
with TH, TL, configuration, resolution and CRC, sourced from the bridge's
scratchpad bank.

**Status:** temperatures, DS18B20 scratchpad caching and editing, DS2431
EEPROM read/write, DS2413 PIO, bridge controls and 400 kHz mode are stable.
The `at32f421` hwmon device exposes the DS18B20 temperatures and TH/TL limits
to `lm-sensors`.  The optional web console has large DS18B20 cards and a
seven-line trend chart.  The driver sets the bridge RTC from host time at
probe when it is unset or more than 60 s off.

## Architecture

![Architecture: 1-Wire devices, AT32F421 bridge, kernel driver with sysfs/hwmon, 1wirefs and the web console](docs/architecture.svg)

The bridge firmware runs its own non-blocking 1-Wire manager and publishes the
register map every cycle. The kernel driver reads that snapshot and does not
touch the bus during normal operation, so it cannot race a conversion.

There are two paths into the bridge:

- **Snapshot path** (solid): the manager publishes the map, `at32f421_w1`
  reads it in 32-byte frames with CRC16 retries, and `1wirefs` turns it into
  temperatures and bridge control files.
- **Raw mailbox path** (dashed): DS2431 windows, DS2413 writes and raw ioctls
  use short mailbox transactions. The bridge reinitialises its 1-Wire engine
  when the transaction finishes.

## Requirements

- Linux kernel headers matching the running kernel:
  `linux-headers-$(uname -r)`.
- `libfuse3-dev` and `pkg-config` for `1wirefs`.
- The bridge on any enabled I2C bus. On the ROCK 3A it is on **I2C3**
  (header pins 3/5), enabled with the `rockchip-rk3566-i2c3-m0` overlay.
  The driver binds through `a5021,1wire-bridge` (fallback
  `a5021,at32f421-1wire`) or the `at32f421_w1` i2c id; no overlay is needed
  when the bus is already enabled.
- 100 kHz is the controller default. 400 kHz mode uses a board overlay such
  as `overlays/at32f421-w1-400k.dts`; on the ROCK 3A it requests 440 kHz
  nominal so the measured SCL is 400.0 kHz.
- Optional mainline w1 support needs `CONFIG_W1` in the kernel.

## Install

The easiest way on the target:

```sh
git clone https://github.com/a5021/at32f421-1wire-linux.git
cd at32f421-1wire-linux
sudo ./scripts/install.sh
sudo systemctl start at32f421-w1.service 1wirefs.service
```

`install.sh` builds the module and `1wirefs`, installs the systemd units
(including `@` templates for several bridges), the udev symlink rule and
`/etc/at32f421.conf`, and enables both services. Use `--bus N --addr 0x42` to
select the bridge. Add `--overlay` for the Rock 3A 100 kHz overlay,
`--overlay-400k` for the 400 kHz measured overlay, or
`--overlay-generic --i2c-path /i2c@...` for another board; reboot after an
overlay so the bus and client are created by the device tree.

```sh
sudo ./scripts/install.sh --bus 3 --addr 0x42
sudo ./scripts/install.sh --overlay-400k   # 400.0 kHz measured
sudo systemctl enable --now at32f421-w1@3-0042.service 1wirefs@3-0042.service
```

For development, build the two parts separately:

```sh
make -C kernel          # at32f421_w1.ko
make -C fuse            # 1wirefs
```

Load the driver and create the I2C client manually:

```sh
sudo modprobe at32f421_w1
echo at32f421_w1 0x42 | sudo tee /sys/bus/i2c/devices/i2c-3/new_device
sudo 1wirefs --bus 3 --addr 0x42 --mount /run/1wire --foreground --allow-other
```

The driver caches the validated 256-byte map for 100 ms to avoid re-reading
it for every sysfs file.  Change or disable the cache with the `map_cache_ms`
module parameter (0 = always read the bridge):

```sh
sudo modprobe at32f421_w1 map_cache_ms=0
```

## Usage

Kernel sysfs:

```sh
cat /sys/bus/i2c/devices/3-0042/version
cat /sys/bus/i2c/devices/3-0042/mode        # snapshot or w1
cat /sys/bus/i2c/devices/3-0042/bridge_id
cat /sys/bus/i2c/devices/3-0042/fw_version
cat /sys/bus/i2c/devices/3-0042/caps
cat /sys/bus/i2c/devices/3-0042/dev_max
cat /sys/bus/i2c/devices/3-0042/raw_dev     # misc node for this bridge
cat /sys/bus/i2c/devices/3-0042/devices
cat /sys/bus/i2c/devices/3-0042/temps
cat /sys/bus/i2c/devices/3-0042/scratchpads
cat /sys/bus/i2c/devices/3-0042/health
cat /sys/bus/i2c/devices/3-0042/pio
```

hwmon (`lm-sensors`):

```sh
sensors
cat /sys/class/hwmon/hwmon*/temp1_input
cat /sys/class/hwmon/hwmon*/temp1_label   # 28-<rom>
cat /sys/class/hwmon/hwmon*/temp1_max     # TH
cat /sys/class/hwmon/hwmon*/temp1_min     # TL
```

FUSE filesystem:

```sh
cat /run/1wire/devices/28-*/temperature
cat /run/1wire/devices/3a-*/state
echo 2 > /run/1wire/devices/3a-*/output
hexdump -C /run/1wire/devices/2d-*/eeprom
```

Bridge controls:

```sh
echo 1 > /run/1wire/bridge/rescan
echo 1 > /run/1wire/bridge/reset
echo 100 > /run/1wire/bridge/speed
hexdump -C /run/1wire/bridge/raw
```

## Filesystem layout

```
/run/1wire/
  bridge/
    version devices health speed rtc paused raw rescan reset
  devices/
    28-<rom>/  id family temperature
    2d-<rom>/  id family eeprom       # 128 bytes, cached
    3a-<rom>/  id family state latches pins output
```

- `temperature` is in milli-degrees Celsius.  Reads share a 200 ms map cache,
  so reading all sensors does not fetch the map once per file.
- `eeprom` is the 128-byte DS2431, addressed in 8-byte blocks.  Reads are
  cached after the first full fetch (about 1.7 s); writes go through the
  firmware manager and the first write after boot can take several seconds.
- `state` is the raw DS2413 PIO byte sampled once per bridge cycle.
- `latches` and `pins` are the decoded 0..3 latch and pin values.
- `output` writes a 0..3 latch value.
- `bridge/version`, `devices`, `health` and `paused` are status files.
- `health` is `health=0xNN err_bus=N`: bit 0 is a latched I2C bus error and
  bit 4 means the bridge recovered from it.  Under a dense 400 kHz load the
  RK3x controller can latch a few bus errors; the driver retries them and
  they do not show up as data errors.
- `bridge/raw` is the full 256-byte register map, read-only.
- `bridge/speed`, `bridge/rtc`, `bridge/rescan` and `bridge/reset` are
  writable.

## Web console (optional)

`web/at32w1web.py` is a zero-dependency Python daemon that serves a live
dashboard and control panel on port 8080:

```sh
sudo ./scripts/install.sh --web
# then open http://<host>:8080
```

It reads the sysfs/ioctl ABI and exposes everything down to the register
bits: temperatures, DS2413 latches/pins, the 256-byte register map, the
64-byte raw mailbox, the DS2431 EEPROM (with a block write editor), the
diagnostics and event-log registers, raw 1-Wire transactions, fault
injection and service controls.  The **Sensors** tab shows one large card per
DS18B20 plus a seven-line trend chart; the **DS18B20** tab reads every
scratchpad and allows editing TH, TL and the configuration byte inline
(resolution dropdown, Save writes RAM + EEPROM).  Live updates arrive
over Server-Sent Events; no build step or external assets are required.

Configuration: `/etc/at32f421-web.conf` (port, bind address, bus, addr).
The service is `at32f421-web.service`.  A second alias listener on port
8090 is enabled by default (`AT32WEB_PORT2`).  There is no authentication:
the console is a bench tool, so bind it to a trusted network.  State-changing
POSTs are still refused when the `Origin` header does not match the request
`Host`, and no CORS headers are sent.  See `docs/web.md` for the API.

The header also links to the optional monitoring stack: Netdata on `:19999`
and Grafana on `:3000`.  Both are auxiliary and not required by the driver;
see [`docs/grafana.md`](docs/grafana.md) for the Prometheus/Grafana setup.

## Hardware-in-the-loop tests

`tests/hil/` runs on the target and covers the deployed stack:

- direct I2C conformance with the kernel driver unbound;
- sysfs, `/dev/at32f421_raw` and the FUSE cache;
- `REG_FAULT` injection;
- service/module lifecycle and a 20-minute soak.

The optional `la_capture.py` helper drives a Saleae Logic (fx2lafw) for I2C
and 1-Wire captures. See [`tests/hil/README.md`](tests/hil/README.md) and the
latest results in [`docs/hil-results-20261206.md`](docs/hil-results-20261206.md).

## Bridge identity, capabilities and modes

Firmware with the bank-3 info page reports its bridge id, firmware version
and capability bitmap.  Older firmware has no info page; the driver logs a
legacy notice and assumes the AT32F421 map-v8 defaults.  Unsupported sysfs
attributes are hidden and unsupported ioctls return `-EOPNOTSUPP`.  A
`1wirefs` tree exposes `id`, `family` and `rom` for every ROM family, even
when no specialised files are available.

By default the driver runs in **snapshot** mode: the bridge manager performs
conversions and publishes the map.  With `w1_master=1` or the device-tree
property `a5021,w1-master;` it pauses the manager and registers a mainline
`w1_bus_master`, so `/sys/bus/w1/devices` and standard slaves such as
`w1_therm`, `w1_ds2431` and `w1_ds2413` own the bus.  The two modes are
mutually exclusive; `mode` reports the active one.

## Limitations

- In snapshot mode the driver reads the bridge's published map.  The
  mainline `w1_bus_master` path is opt-in (`w1_master=1`): per-operation I2C
  round trips make it slower than the autonomous manager, so snapshot mode
  remains the default.
- In snapshot mode DS2431 writes go through the firmware manager and the raw
  `AT32_IOC_DS2431_WRITE` ioctl.  They are verified on the bench; the first
  write after boot can take several seconds while the manager reaches its
  idle window.
- 400 kHz mode measures 400.0 kHz on the wire with the board-specific DT
  request.  The RK3x combined transfer corrupts the last data bits at this
  speed; the driver detects `rockchip,rk3x-i2c` and uses split transfers
  automatically (`split_xfer=1|0` and `settle_us=N` override it, or the DT
  properties `a5021,split-transfers` / `a5021,post-stop-us`).
- The DS2413 `state` file reports the raw hardware byte; on the bench the
  latch values 0..3 map to `0xf0`, `0xd2`, `0x78`, `0x5a`.  `latches` and
  `pins` decode that byte into normal 0..3 values.
- hwmon registers 16 temperature channels because that is the bridge limit;
  channels without a DS18B20 return `-ENODEV`, so `sensors` shows them as
  `N/A`.  TH/TL come from the cached scratchpad and read `N/A` until the
  first successful scratchpad pass.
- The bridge tracks up to 16 devices.

## Related repository

Hardware, firmware and bench tools live in
[`a5021/at32f421-1wire`](https://github.com/a5021/at32f421-1wire).
This driver targets firmware `main` (register map `0x08`, bank-3 info page
optional).  The bank-2 scratchpad cache and `scratchpads` attribute require
a firmware build with the scratchpad bank; older `v0.8.4` firmware still
works for temperatures, EEPROM and PIO.

## License

MIT. See [`LICENSE`](LICENSE).
