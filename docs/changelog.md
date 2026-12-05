# Changelog

## 2026-12-05

### Firmware dependency
- `feature/raw-1wire-mailbox` in `a5021/at32f421-1wire`: register-map
  `0x08`, raw 1-Wire mailbox (`REG_BANK`, reset/write/read/search/touch),
  `REG_CMD=6` software reset, pre-Convert strong pull-up for parasite
  DS18B20s.

### `at32f421_w1.ko`
- I2C client at `0x42`, 256-byte map read in 32-byte frames with
  CRC-16/CCITT-FALSE validation and retries.
- sysfs: `version`, `devices`, `temps`, `health`, `speed`, `rtc`, `rescan`,
  `raw`.
- The bridge's autonomous manager is left running; the driver only reads the
  published snapshot.

### `1wirefs`
- FUSE3 mount at `/run/1wire`.
- Per-device directories for `28-`, `2d-`, `3a-` families.
- Temperatures, ROM id/family, 128-byte block-addressed DS2431 EEPROM and
  DS2413 PIO state/output.
- Writable bridge controls: `speed`, `rtc`, `rescan`, `reset`.
- Reads the map through the driver's `raw` attribute when the module is
  bound, or `/dev/i2c-N` otherwise.
- `at32f421_w1` exposes `/dev/at32f421_raw` with raw-xfer, DS2431 read/write
  and DS2413 read/write ioctls.

### Deployment
- Installed on ROCK 3A (Armbian 26.11.5, kernel 6.18.65) with
  `scripts/install.sh`.
- `at32f421-w1.service` and `1wirefs.service` enabled; verified after a
  reboot: module loaded, FUSE mounted, 7 DS18B20 temperatures readable,
  0 failed units.

### Raw DS2431 / DS2413
- DS2431 block read (raw Skip ROM, 8 bytes) works; DS2431 block write uses
  the firmware `CMD=9` manager path (`ds2431_write_start`/`poll`).
- DS2413 PIO read/write works through the raw mailbox (`0xF5`/`0x5A`).
- **Known issue:** on the current bench the DS2431 Write Scratchpad phase
  stalls (the DS2431 drives the bus after the 8 data bytes), so block writes
  time out and the bridge watchdog recovers.  Reads, temperatures and DS2413
  PIO are unaffected.  The raw path has `RESET_AFTER` and the manager write
  command is in place for further hardware investigation.

### Investigated / not enabled
- A full `w1_bus_master` + `w1_therm`/`w1_ds2431`/`w1_ds2413` binding was
  implemented and exercised against the bridge.  The bridge's raw Match ROM
  scratchpad read is marginal for parasite-powered DS18B20s unless the bus
  has just been through a conversion; `w1_therm` probes the scratchpad at
  slave attach and reports a corrupted resolution.  The stable driver
  therefore uses the bridge's own manager snapshot.
