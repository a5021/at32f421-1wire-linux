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
  devices/
    28-<rom>/
      id           device id (text)
      family       "28" (text)
      temperature  milli-degrees Celsius (text)
    2d-<rom>/
      id
      family
      eeprom       first 8 bytes of the DS2431 (binary, read-only)
    3a-<rom>/
      id
      family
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

## Examples

```sh
cat /run/1wire/bridge/version
cat /run/1wire/bridge/devices
cat /run/1wire/devices/28-*/temperature
hexdump -C /run/1wire/devices/2d-*/eeprom
echo 1 > /run/1wire/bridge/rescan
echo 400 > /run/1wire/bridge/speed
```
