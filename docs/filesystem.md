# `1wirefs` filesystem

`1wirefs` is a FUSE3 filesystem mounted at `/run/1wire`:

```
/run/1wire/
  bridge/
    version        bridge register-map version (text)
    devices        "devices=N ds18b20=M" (text)
    paused         "1" if the autonomous manager is paused (text)
    health         "health=0xNN err_bus=N" (text)
    speed          slave timing, 100 or 400 (read/write)
    rtc            Unix seconds (read/write)
    raw            full 256-byte map (binary, read-only)
    rescan         write anything to run a fresh ROM search
  devices/
    28-<rom>/
      id           device id (text)
      family       "28" (text)
      temperature  milli-degrees Celsius (text)
      w1_slave     standard w1_therm text output
    2d-<rom>/
      id
      family
      eeprom       128-byte EEPROM (binary, read/write)
    3a-<rom>/
      id
      family
      state        DS2413 PIO state (text)
      output       DS2413 PIO latch (binary, write)
```

Device directories use the standard `family-<16 hex digits>` naming, e.g.
`28-20789207000067`.  Only families present on the bus are listed.

## Examples

```sh
cat /run/1wire/devices/28-*/temperature
cat /run/1wire/devices/28-*/w1_slave
hexdump -C /run/1wire/devices/2d-*/eeprom
printf '\x01' > /run/1wire/devices/3a-*/output
echo 1 > /run/1wire/bridge/rescan
echo 400 > /run/1wire/bridge/speed
```

## Backend selection

- If the `at32f421_w1` kernel module is bound, device files are passed through
  to the standard w1 sysfs attributes.  Read/write semantics are exactly those
  of `w1_therm`, `w1_ds2431` and `w1_ds2413`.
- Otherwise `1wirefs` reads the published map directly over `/dev/i2c-N` and
  exposes bridge status and read-only per-device ROM/temperature/EEPROM-block
  files.  No full EEPROM or PIO writes are possible in this mode.
