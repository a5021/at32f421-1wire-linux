# `1wirefs` filesystem

`1wirefs` is a FUSE3 filesystem mounted at `/run/1wire`:

```
/run/1wire/
  bridge/
    version        bridge register-map version (text)
    devices        "devices=N ds18b20=M" (text)
    health         "health=0xNN err_bus=N" (text)
    speed          slave timing, 100 or 400 (read/write)
    rtc            Unix seconds (read/write)
    raw            full 256-byte map (binary, read-only)
    rescan         write anything to request a new ROM search
    reset          write anything to reset the bridge (recovery)
  devices/
    28-<rom>/
      id           device id (text)
      family       "28" (text)
      temperature  milli-degrees Celsius (text)
    2d-<rom>/
      id
      family
      eeprom       128-byte DS2431, 8-byte block read/write (experimental write)
    3a-<rom>/
      id
      family
      state        DS2413 PIO state (text, hex)
      output       DS2413 PIO latch (write 0..3)
```

Device directories use the standard `family-<16 hex digits>` naming, e.g.
`28-20789207000067`.  The temperature index follows the bridge's DS18B20
ordinal; the ROM order follows the bridge's device ordinal.

## Data source

- If `at32f421_w1` is bound, `1wirefs` reads the map through the driver's
  `/sys/bus/i2c/devices/<bus>-0042/raw` attribute.  This avoids contending
  with the kernel I2C client for address `0x42`.
- Otherwise `1wirefs` reads the map directly from `/dev/i2c-N`.
- The map CRC is validated before every use; a corrupt snapshot is retried.
- DS2431 block reads/writes and DS2413 `output` use `/dev/at32f421_raw` (the
  `at32f421_w1` misc device).  Without it those files fall back to the map:
  DS2431 block 0 only, no writes.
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
