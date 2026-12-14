# `1wirefs` filesystem

`1wirefs` is a FUSE3 filesystem mounted at `/run/1wire`:

```
/run/1wire/
  bridge/
    version        bridge register-map version (text)
    mode           "snapshot" or "w1" (text)
    caps           capability bitmap from the bank-3 info page (hex)
    bridge_id      numeric bridge id
    fw_version     firmware major.minor.patch
    dev_max        device slots
    devices        "devices=N ds18b20=M" (text)
    health         "health=0xNN err_bus=N" (text)
    speed          slave timing, 100 or 400 (read/write)
    rtc            Unix seconds (read/write)
    paused         manager pause flag (read-only)
    raw            full 256-byte map (binary, read-only)
    rescan         write anything to request a new ROM search
    reset          write anything to reset the bridge (recovery)
  devices/
    <family>-<rom>/   any 1-Wire family found by the bridge
      id           device id (text)
      family       "28" (text)
      rom          same id as text (read-only, every family)
      temperature  milli-degrees Celsius (text)
      w1_slave     scratchpad lines matching the w1_therm layout
    2d-<rom>/
      id
      family
      eeprom       128-byte DS2431, 8-byte block read/write (cached reads)
    3a-<rom>/
      id
      family
      state        DS2413 PIO raw byte (text, hex)
      latches      decoded PIO latch (0..3)
      pins         decoded PIO pin state (0..3)
      output       DS2413 PIO latch (write 0..3)
```

Device directories use the standard `family-<16 hex digits>` naming, e.g.
`28-20789207000067`.  The temperature index follows the bridge's DS18B20
ordinal; the ROM order follows the bridge's device ordinal.

## Data source

- If `at32f421_w1` is bound, `1wirefs` reads the map through the driver's
  `/sys/bus/i2c/devices/<bus>-0042/raw` attribute.  This avoids contending
  with the kernel I2C client for address `0x42`.  The misc char device is
  discovered from the bridge's `raw_dev` attribute (or `--raw-dev`).
- In w1-master mode (`mode` = `w1`) the mainline `/sys/bus/w1/devices`
  tree is authoritative and its files are preferred over the raw ioctl.
- Unknown ROM families still appear under `devices/` with `id`, `family`
  and `rom`; only DS18B20, DS2431 and DS2413 have extra files.
- Otherwise `1wirefs` reads the map directly from `/dev/i2c-N`.
- The map CRC is validated before every use; a corrupt snapshot is retried.
- The DS2431 is read in four 32-byte windows through `/dev/at32f421_raw` and
  cached; the first read takes about 1.7 s, later reads are instant.  Writes
  use 8-byte blocks through the firmware `CMD_EEPROM_WRITE` manager path.
  The first write after boot can take several seconds while the manager
  reaches its idle window; subsequent writes are faster.
- DS2413 `output` uses `/dev/at32f421_raw`.  Without that device, DS2431
  falls back to the map (block 0 only).
- DS18B20 `w1_slave` issues `Match ROM` + `Read Scratchpad` through
  `/dev/at32f421_raw` (three attempts, 50 ms apart), because the kernel w1
  master is intentionally not bound.  It prints the nine scratchpad bytes,
  the CRC-8 verdict and `t=<milli°C>`, matching the w1_therm format.
- DS2413 `state` reads the driver's `/sys/bus/i2c/devices/<bus>-0042/pio`
  attribute.  The bridge samples the PIO byte once per cycle and mirrors it
  into the raw-mailbox RX window, so this is a short register read with no
  1-Wire transaction.
- DS2431 block writes are block-aligned (8 bytes); the firmware runs the
  write/verify/copy sequence and the driver waits for `REG_CMD` completion.

## Examples

```sh
cat /run/1wire/bridge/version
cat /run/1wire/bridge/devices
cat /run/1wire/devices/28-*/temperature
hexdump -C /run/1wire/devices/2d-*/eeprom
echo 1 > /run/1wire/bridge/rescan
echo 400 > /run/1wire/bridge/speed
```

## Kernel sysfs attributes

`/sys/bus/i2c/devices/<bus>-0042/`:

| Attribute | Access | Meaning |
|---|---|---|
| `version` | ro | bridge register-map version |
| `mode` | ro | `snapshot` or `w1` |
| `bridge_id` | ro | numeric bridge id from the bank-3 info page |
| `fw_version` | ro | firmware `major.minor.patch` (`0.0.0` for legacy firmware) |
| `caps` | ro | capability bitmap (`0x...`); gated attributes disappear when unsupported |
| `dev_max` | ro | device slots reported by the bridge |
| `raw_dev` | ro | misc device name for this bridge (`at32f421_raw0`, ...) |
| `devices` | ro | `devices=N ds18b20=M` |
| `temps` | ro | up to 16 temperature lines (`tempN=milli°C` / `invalid`) |
| `scratchpads` | ro | per-sensor TH/TL/config/resolution/CRC from bank 2 |
| `health` | ro | `health=0xNN err_bus=N` |
| `speed` | rw | 100 or 400 |
| `rtc` | rw | Unix seconds |
| `pio` | ro | DS2413 raw PIO byte, or `invalid` if the marker is stale |
| `selected` | rw | DS18B20 index (0..15) whose scratchpad is published at `REG_SCRATCH` |
| `raw` | ro | full 256-byte map (binary) |
| `mailbox` | ro | 64-byte bank-1 raw mailbox (binary) |
| `rescan` | wo | request a new ROM search |
| `reset` | wo | reset the bridge |
| `clear` | wo | clear counters/health |
| `fault` | wo | inject fault code 1..10 |

The map is cached for 100 ms (`map_cache_ms` module parameter); use
`map_cache_ms=0` to read it on every access.  The scratchpad bank is cached
for 1 s (`scratch_cache_ms`); set it to `0` to read bank 2 on every access.
Register access is serialised with the raw-mailbox path, so sysfs and
`/dev/at32f421_raw` can be used concurrently.

## hwmon

The driver registers a hwmon device named `at32f421` with one channel per
DS18B20 slot:

- `tempN_input` — temperature in milli-degrees Celsius
- `tempN_label` — ROM id, e.g. `28-20789207000067`
- `tempN_max` / `tempN_min` — TH / TL from the scratchpad bank (milli-°C)
- `tempN_fault` — 1 when the last temperature read failed

`lm-sensors` shows it as `at32f421-i2c-<bus>-<addr>`.

### EEPROM cache locking

`1wirefs` keeps the 128-byte DS2431 image in memory.  A single mutex guards
it: the first read after boot fetches four windows (about 2 s) and a block
write can block for several seconds while the firmware runs Write
Scratchpad/Copy.  Concurrent EEPROM readers wait for that operation; the
map, temperature and DS2413 paths use different locks and are not blocked.
The cache assumes a single writer: a write through the raw ioctl does not
invalidate it, so write through the FUSE file (the web console does) or
restart `1wirefs` afterwards.
