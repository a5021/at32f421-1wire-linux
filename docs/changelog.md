# Changelog

## 2026-12-17

### Host/CI test gate for the portability work
- Stage closed without hardware (bridge not connected): Linux CI gained a
  `kernel-configs` matrix that builds the module with `CONFIG_W1` and with
  `CONFIG_HWMON` disabled.  Targets are disabled together with their full
  Kconfig `select` closure (`scripts/kernel-config-disable.py`, e.g.
  BATTERY_DS2780 selects W1), refreshed with `olddefconfig`/`syncconfig`
  against a copied Ubuntu headers tree; assertions check the `wire`
  dependency and hwmon/w1 core symbols are gone from the module.
- CI also gained a `systemd` job (`systemd-analyze verify` for the units and
  `@` templates with helpers installed), `modinfo` assertions on the normal
  module build (version, generic compatible alias, `wire` dependency) and a
  `1wirefs --help` smoke test.
- Verified locally and in CI: Linux host tests (102, including new
  selector-closure tests), kernel C host tests (87 decode + 36 ioctl), web
  tests (20), protocol manifest cross-check against firmware `936f854`;
  firmware host suite, ASan/UBSan suite (1088 checks) and ARM builds
  (normal + diagnostic).
- all GitHub Actions jobs green in both repositories at Linux `5a471c7`
  (plus this entry) and firmware `936f854`.  Hardware HIL (driver/fuse/lifecycle/direct and
  the opt-in `w1` suite), flashing and bench installation remain deferred
  until the bridge is connected; no bench state was changed.

## 2026-12-15

### Web capability gating
- Web API exposes bridge capability checks: unsupported POST features return
  HTTP 501; snapshot-only GET/POST endpoints return HTTP 503 in mainline
  w1-master mode.
- UI reads `bridge.caps_value`/`mode` from `/api/status`, hides unsupported
  tabs and controls, shows bridge mode/caps/firmware/raw-device in Overview,
  and displays a w1-master warning while hiding snapshot tabs to avoid racing
  the w1 core.
- Web tests grew from 13 to 20: capability bits pinned to the manifest, legacy
  fallback, 501/503 gates, and a MiniRacer runtime test for UI hiding in w1
  mode.

## 2026-12-14

### Board, adapter and bridge portability
- Adapter quirks: split write/read transfers and post-STOP delay are
  auto-selected for `rockchip,rk3x-i2c`, overridable by DT
  (`a5021,split-transfers`, `a5021,post-stop-us`) or module parameters
  (`split_xfer`, `settle_us`).
- Multiple bridges can coexist: the misc device is per-instance
  (`at32f421_raw0`, ...), mapped by minor in an xarray, and `1wirefs`
  discovers it through the new sysfs `raw_dev` attribute or `--raw-dev`.
- Generic compatible string `a5021,1wire-bridge` with the old
  `a5021,at32f421-1wire` kept as fallback.
- Bank-3 identity/capability page support: driver exposes `mode`,
  `bridge_id`, `fw_version`, `caps`, `dev_max`; unsupported attributes are
  hidden and capability-dependent ioctls return `-EOPNOTSUPP`.  Legacy
  firmware without the info page still probes with map-v8 defaults.
- `1wirefs` exposes `id`, `family` and `rom` for every ROM family; unknown
  families no longer disappear.  Install script gained `--bus/--addr`,
  `--overlay-generic/--i2c-path`, udev rule, config file and systemd
  template units; helper wrappers read `/etc/at32f421.conf`.
- Mainline w1 mode: `w1_master=1` or DT `a5021,w1-master;` pauses the bridge
  manager and registers a `w1_bus_master` (touch/reset/block/triplet/
  strong-pull-up), enabling `/sys/bus/w1/devices`, `w1_therm`, `w1_ds2431`
  and `w1_ds2413`.  Snapshot mode remains the default.
- Firmware counterpart (`673a4c6`, `66b9f6e`, `936f854`): bank-3 info page,
  paused raw requests skip the 200 ms service delay, and raw NO_RESET writes
  honour the strong pull-up.
- Tests: 98 Linux host tests, firmware host suite (1075 checks) and decode
  test (87 checks), module builds on the bench kernel 6.18.65 with
  CONFIG_W1=m.  HIL gained an opt-in `w1` suite.

## 2026-12-08

### Reproducible protocol CI
- `protocol/UPSTREAM_SHA` pins the firmware commit the shared files were
  vendored from; Linux CI checks out that exact commit and
  `scripts/bench-sync.sh` rejects a stale pin.
- `REG_MAGIC_VALUE` names the `0x5A` sanity byte in the shared header; the
  firmware demo, bridge-viz and `check_regmap.py` check it. The Linux driver,
  FUSE daemon and HIL suite now use the same constant, and
  `check-manifest.py` fails if any of them hardcodes `0x5A` again.
- One extra host test validates the recorded upstream SHA, and another keeps
  the magic-byte check wired into `check-manifest.py` (92 host tests).

### Lifetime and ioctl tests
- `kernel/at32f421_ioctl_check.h` holds the pure ioctl validation rules: raw
  tx/rx length, pull-up clamp, DS2431 block/window and DS2413 data masking.
  The driver uses them, and `kernel/tests/test_ioctl.c` (36 checks) exercises
  the boundaries in `make -C kernel host-test`.
- Host contracts now pin the driver lifetime (`kref` open/release, active
  ioctl drain, remove ordering) and the FUSE `ENODEV`/`ENXIO` reopen path
  (5 checks; 90 host tests total).
- HIL gained `V33` (invalid ioctl arguments), `V34` (64 simultaneous opens)
  and `L07` (1wirefs recovers after a client unbind/rebind).  Bench
  `driver fuse lifecycle`: 29/29.
- Documentation points at `protocol/` instead of the retired
  `src/manager.h`/`ow_crc.c` paths; `check_regmap.py` checks the demo I2C
  address.

### Protocol compatibility and bench sync
- `protocol/README.md` is now vendored and CI-compared; it fixes the
  minimum-version policy and the single protocol-change checklist.
- The driver and `1wirefs` use `at32_map_version_compatible()` instead of
  open-coded `REG_VERSION` comparisons; the C vector test covers equal,
  older and newer versions (76 checks).
- New `scripts/bench-sync.sh` syncs the committed Linux tree and writes
  `/root/at32f421-bench-sha.json` with both repository SHAs, protocol/driver
  versions and the installed module/map versions.
- Host tests gained four version-policy contract checks.

### Shared decode helpers
- `protocol/at32f421_decode.h` is now vendored from the firmware together
  with `protocol/at32f421_vectors.json` and the generated
  `protocol/at32f421_vectors.h`.  `kernel/at32f421_decode.h` is gone.
- The kernel host test and the firmware host test compile the same C
  vectors (76 checks): CRC-16 plain/Maxim, Dallas CRC-8, temperatures,
  scratchpad decoding, bank-2 validation and channel order.
- New `tests/host/test_decode_vectors.py` (7 checks) runs the web daemon and
  `at32_ref.py` against the same JSON vectors.
- Bench verification: module rebuilt from the shared header, HIL `driver`
  13/13 and `fuse` 7/7 (20/20).

### Shared protocol header
- `protocol/at32f421_regs.h` is now a byte-for-byte copy of the firmware's
  canonical header, not a hand-maintained mirror.  It carries the complete
  register/mailbox map, `OW_*` statuses, bank layout, families, I2C address and
  the pure map helpers.  `check-manifest.py --firmware` and both CI pipelines
  compare the header and the manifest.
- Firmware `manager.h` keeps only implementation declarations; `onewire.h`
  uses the shared `ow_status_t` value set and `map_crc_skip.h` wraps the shared
  helper.

### Canonical protocol manifest
- The firmware now owns `protocol/at32f421_manifest.json`, generated from its
  headers by `tools/protocol_manifest.py`.  The Linux repository vendors the
  same file byte for byte; `scripts/check-manifest.py` validates the C header,
  the map CRC-skip sets, the ioctl ABI and the web daemon's local constants
  against it.
- New host tests (`tests/host/test_protocol_manifest.py`, 10 checks) cover the
  bank-2 layout, `OW_*` status values, device families, the raw ioctl struct
  sizes/offsets and the ctypes mirrors in `web/at32w1web.py` and
  `tests/hil/hil.py`.  This closes the drift holes for bank 2, `OW_*`, bank
  selectors, families and ioctl that the old `check-protocol.py` did not see.
- `web/at32w1web.py` uses named family constants instead of `0x28` literals.
- The firmware manifest and the Linux copy are compared in both CI pipelines,
  so a protocol change cannot land on only one side.
- `scripts/check-protocol.py` and `scripts/check-crc-skip.py` are retired;
  their coverage now lives in `check-manifest.py`.
- Bench verification: `make protocol`, 74 host tests, 13 web tests and 31 C
  checks pass; HIL `driver` 13/13 and `fuse` 7/7 against the deployed
  firmware (protocol 0x08).

### Sysfs and hwmon parsing tests
- New `tests/host/test_sysfs_parse.py` (28 checks): the Prometheus exporter
  against synthetic hwmon/`scratchpads` trees, and the web map/`pio`/`status`
  readers against a fake register map and bridge files.
- Fix: web map temperatures were decoded as unsigned, so negative readings
  showed up as huge positive values.  Both `read_temps()` and
  `ds18b20_base()` now use a signed-int16 helper that truncates toward zero
  like the driver (`-1` raw -> `-62` m°C).
- The metrics exporter now closes its sysfs file handles.

### `1wirefs` `w1_slave` and bench verification
- `1wirefs` now synthesises `/run/1wire/devices/28-*/w1_slave` from a live
  `Match ROM` + `Read Scratchpad` through `/dev/at32f421_raw`, with CRC-8
  verdict and the standard `t=<milli°C>` line.  Previously the file was
  listed but read failed because the kernel w1 master is not bound.
- HIL `fuse` suite gained `F36` (`w1_slave` format/CRC, temperature parity).
- Stage 2 verified on the bench: module rebuilt from `7929550`, HIL
  `driver fuse` 19/19, host tests 36 Python + 31 C checks.

### Host tests for bank 2 and driver contracts
- New `tests/host/` suite: bank-2 frame layout, CRC-16/CCITT, DS18B20
  scratchpad decoding, temperature conversion and DS18B20 channel order.
- Pure helpers moved to `kernel/at32f421_decode.h` and used by both the
  driver and `kernel/tests/test_decode.c` (`make -C kernel host-test`).
- Static source contracts pin the sysfs/hwmon attributes, the bank-2 CRC
  path and the cache module parameters in `kernel/at32f421_w1.c`.
- Protocol constants are parsed from `protocol/at32f421_regs.h`, so moving a
  register fails the tests instead of silently drifting.
- New `host-tests` CI job; `python` now syntax-checks the host tests too.

### Documentation refresh
- README: document the `at32f421` hwmon device, the bank-2 scratchpad cache
  and `scratchpads`, the Sensors/DS18B20 tabs and the optional monitoring
  links.  The firmware target is now `main` (the bank-2 cache is untagged).
- `docs/filesystem.md`: list the read-only `bridge/paused` file.
- `docs/web.md`: mention the Grafana header link and clarify that Netdata and
  Grafana are auxiliary and not required by the driver or console.

## 2026-12-06

### Grafana dashboard
- Prometheus 2.45 + node_exporter 1.7 + Grafana 13.3 on the bench.
- `at32f421-metrics.py` exports temperature, TH/TL, config, resolution, CRC
  and fault per ROM through node_exporter's textfile collector.
- Grafana dashboard "AT32F421 DS18B20": eight stat panels and a full-width
  history chart with ROM-labelled legend.
- Provisioned data source/dashboard in `grafana/`; header links added to the
  web console.
- Netdata remains available for its own dashboards.

### Sensors dashboard tab
- New "Sensors" tab in the web console: seven large cards (ROM, big
  temperature, TH/TL, resolution, CRC) plus a full-width 7-line trend chart.
- Client-side history: 600 points at 2 s (about 20 minutes), polling stops
  when the tab is not active.
- Useful for a quick bench view without opening Netdata.

### Netdata dashboard
- Installed Netdata 1.43 on the bench, bound to `0.0.0.0:19999`, 2 s update,
  64 MB dbengine ring (~1 h history).
- The python.d `sensors` collector auto-discovers the `at32f421` hwmon
  device and plots all 7 DS18B20 channels with ROM labels.
- The web console header links to the old dashboard's Sensors → temperature
  page (`/old/#menu_sensors_submenu_temperature`).

### hwmon + scratchpad bank (0.10.29)
- Firmware: cache the last good scratchpad of every DS18B20 during the
  temperature pass and publish it read-only as bank 2
  (`REG_BANK=2`: 16×9 bytes + CRC-16/valid/cycle).
- Driver: `scratchpads` sysfs attribute (TH/TL/config/resolution/CRC per
  sensor) and a hwmon device (`at32f421`) with `tempN_input`,
  `tempN_label`, `tempN_max`/`tempN_min` and `tempN_fault`.
- HIL: bank-2 scratchpad and hwmon TH/TL checks.

### Visual config-byte editor (0.10.28)
- DS18B20 tab: the config byte is now edited visually — a resolution
  selector (9/10/11/12-bit) plus per-bit checkboxes (bits 0-4 and 7 locked
  to their reserved values), with a live `0x..` readout.  Both controls
  stay in sync.
- Verified in Chromium: resolution select, bit toggles, locked bits.

### DS18B20 scratchpad editing (0.10.27)
- Web: DS18B20 tab now has an editor (TH / TL / config) with "Write RAM"
  (0x4E) and "Write + Save" (0x4E then 0x48 with strong pullup) per sensor.
- Web: `/api/ds18b20/write` validates ranges and re-reads the scratchpad.
- Verified against the bench: TH 25->26 RAM write and readback, restore+save OK.

### UI regression fix (0.10.26)
- Restored the DS2413 helpers (`renderPioSwitches`, `initPioSwitches`,
  `applyLatch`, `selectLatch`, `toggleLatch`, `loadPio`, `highlightLatch`)
  that a previous edit removed by accident.  Without them the DS2413 tab
  was dead and `renderStatus` threw before updating the header pills.
- Added `tests/web/test_ui.py`: JS syntax parse, inline-handler and element
  ID checks, critical-function checks, and a MiniRacer smoke run of
  `renderStatus` / `renderDs18b20` / the DS2413 helpers.

### DS18B20 tab and byte tooltips
- Web: new DS18B20 tab with ROM, temperature, status, TH/TL, config,
  resolution, CRC and the 9-byte scratchpad.  Scratchpads are read directly
  with Match ROM + Read Scratchpad (0xBE), one raw transaction per sensor.
- Web: Mailbox and EEPROM hex dumps now have per-byte tooltips (bit decoding
  for CTRL/FLAGS/STATUS; block/offset/ASCII for the EEPROM); tapping pins
  the tooltip on touch screens.  Mailbox tooltips use the real byte offset,
  not the row base.
- Kernel 0.10.25.
- Kernel: `selected` sysfs attribute (0..15).
- Tests: DS18B20 scratchpad/CRC helpers.

### Driver lifetime fix
- Fixed a use-after-free/oops when the i2c client was unbound (or the module
  removed) while `1wirefs` had an in-flight raw ioctl.  The misc device now
  uses a kref, a `dead` flag and an active-ioctl drain: `remove()` marks the
  device dead, deregisters it, waits for in-flight ioctls and releases the
  client data only afterwards.  Kernel 0.10.23.
- HIL `L03` now unbinds the client before `rmmod`, so the module is actually
  reloaded (previously `rmmod` failed silently because the i2c client held a
  reference).
- `1wirefs` reopens `/dev/at32f421_raw` on `ENODEV`/`ENXIO`, so EEPROM and
  DS2413 access recover after a driver rebind instead of hanging on a stale
  file descriptor.

### Security and robustness pass
- Web: no authentication by design (bench tool); `Origin` must match `Host`
  for POSTs and wildcard CORS is gone, which closes the LAN CSRF path.
- Web: malformed JSON/values return HTTP 400 instead of dropping the
  connection; `/api/system` is cached for 10 s (was 3 `systemctl` forks per
  second per client); the status snapshot is shared for 0.5 s; at most four
  SSE clients with a write timeout; `/api/eeprom` reads through the FUSE
  cache and writes through the FUSE file (invalidates its cache), cutting
  raw I2C traffic; `paused` now comes from FUSE/the map.
- Web: temperatures are read directly from the map using `REG_DS18B20`
  (0x04), fixing the wrong `REG_DEVICES` (0x03) count; dead code removed.
- Systemd: the web unit `Wants=` the bridge instead of `Requires=`, so a
  module reload or FUSE restart no longer leaves the console stopped.
- Kernel: `MODULE_VERSION`; the I2C settle delay is a `settle_us` module
  parameter; `at32_rtc_sync` invalidates the map cache after writing.
- Firmware `v0.8.3`: unknown `REG_CMD` values now report `0x81`; the RTC
  backup write verifies `DT1`/`DT4`; `REG_DEVICES` is clamped to the 16-ROM
  table.
- Docs: `docs/web.md` (API/security), sysfs attribute table, DS2413
  latch encoding; `check-protocol.py` default firmware path fixed.
- Tests: hardware-free `tests/web/test_api.py` (ABI, decoding, validation,
  Origin) and a CI job for it.
- `scripts/check-crc-skip.py` compares the driver, firmware and HIL
  CRC-skip sets for all 256 bytes; CI runs it after the protocol check.
- Firmware `v0.8.4`: internal aux-event drop counter (host-tested).
- `docs/filesystem.md` documents the EEPROM cache lock; dead `mapData`
  removed from the page.

### Web console (v0.10.0)
- `web/at32w1web.py`: zero-dependency Python daemon (stdlib only) serving a
  live dashboard and control panel on port 8080, with Server-Sent Events.
- `web/index.html`: single-page app with overview, register-map hex dump
  (bit tooltips), raw mailbox, DS2431 EEPROM hex editor, DS2413 controls,
  raw 1-Wire transaction builder, diagnostics/event log, system panel.
- Kernel: new `mailbox` sysfs bin attribute (64-byte bank-1 view) and a
  `fault` sysfs attribute for fault injection without unbinding the driver.
- `scripts/install.sh --web` installs the daemon, page, unit and config.
- `systemd/at32f421-web.service` with restart-on-failure.
- Validated on the bench: all endpoints (status, map, mailbox, eeprom, pio,
  diag, events, system, dmesg, stream, speed, rtc, rescan, reset, clear,
  pio, eeprom write, fault, raw, services) work.

### Audit hardening
- Kernel: every bank-0 register path that overlaps the bank-1 mailbox (RTC,
  `REG_CMD` writes, `at32_cmd_wait`) now takes `d->lock`, so a concurrent raw
  transaction can no longer switch banks underneath it.
- Kernel: sysfs snapshots are copied under `d->lock`; `raw`, `temps`,
  `health`, `devices` and `version` can no longer tear across two refreshes.
- Kernel: 100 ms map cache (`map_cache_ms`, 0 disables) cuts repeated
  `raw`/`temps` reads and their bus traffic.
- Kernel: EEPROM-write timeout raised to 20 s; raw strong-pull-up requests
  are capped at 10 s; unused `AT32_RAW_WAIT_MS` removed.
- FUSE: map, EEPROM and raw-fd state are protected by separate mutexes and
  map readers get a consistent snapshot.
- FUSE: fallback i2c reads use split pointer-write/read (the RK3x combined
  mode corrupts at 400 kHz); `pio` "invalid" returns `-EIO`; path and option
  range checks added.
- Firmware `v0.8.2`: `rtc_hw_backup_write()` unlocks `ERTC_WP` before writing
  the backup registers; `rtc_hw_set()` validates calendar fields.  Verified
  across a bridge system reset (RTC keeps host time instead of resetting to
  2000-01-01).

### 400 kHz fix on the RK3568
- Root cause: the RK3x I2C driver's combined write/read mode corrupts the last
  data bits at ~363 kHz.  With the driver unbound, combined reads returned
  160/1000 wrong magic bytes; split write-then-read returned 0/1000.
- `at32f421_w1` now writes the register pointer and reads data in two
  ordinary transfers, protected by a new `io_lock`.
- `tests/hil/hil.py` uses the same split form for direct-I2C tests.
- 400 kHz overlay: 36/36 HIL checks, 1000/1000 map reads, `err_bus=0`.
- 100 kHz regression: 36/36 HIL checks.
- Exact 400 kHz: the overlay requests 440 kHz nominal, which measures
  400.0 kHz on the wire (the same calibration the RP2040 tester used).
- `1wirefs`: 200 ms map cache; a seven-temperature loop dropped from ~900 ms
  to ~2.6 ms (dense 2-minute check: 0 errors).
- HIL driver suite now covers RTC read/write and a raw-mailbox reset.
- DS2431 write recovery: the firmware now publishes after `CMD=9` instead of
  starting the PIO sample immediately, giving the EEPROM time to finish
  Copy Scratchpad.  Three write/restore cycles pass (first ~8.5 s,
  subsequent ~0.3 s); FUSE `eeprom` is writable again and HIL covers both
  raw and FUSE writes.
- Firmware `v0.8.1`.
- Driver syncs the bridge RTC from host time at probe when it is unset or
  more than 60 s off.
- DS2413: added decoded `latches`/`pins` files alongside the raw `state`.
- CI now also builds the kernel module and syntax-checks the Python helpers;
  a manual `hil` workflow runs the functional suites and dense soak on a
  self-hosted `rock3a` runner.
- Lifecycle HIL (`L05`) covers the RTC sync after an i2c client rebind; full
  400 kHz suite is now 41/41.
- README documents the `health` bits and the rare, recovered BUSERR under
  dense 400 kHz load.
- HIL restores the starting bridge speed after the reset test, so a full
  400 kHz run no longer drops the rest of the suite to 100 kHz.
- Final 10-minute soak on the hardened build: 325,137 operations, 0 errors,
  `health=0x00 err_bus=0` for the whole run (no BUSERR), final 100 map reads
  0 failures; map p50 14.6 ms (was 47.7 ms).
- Final 400 kHz HIL: 39/39 checks; 100 kHz driver+FUSE: 15/15; 1000/1000
  map reads on the final setup.
- See `docs/hil-results-20261206.md`.

## 2026-12-05

### Firmware dependency
- `main` (`v0.8.1`) in `a5021/at32f421-1wire`: register-map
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

### EEPROM read follow-up
- Root cause of the lost 5th data byte: the raw mailbox TX area started at
  `0x47` and therefore included `REG_BANK` at `0x4B`, which the I2C slave
  handles as the bank register even in bank 1.  TX now starts at `0x4C`
  (20 bytes).
- The manager keeps a 200 ms service window after each raw transaction, so
  back-to-back mailbox requests do not wait for a full autonomous cycle.
- `1wirefs` reads the DS2431 in four 32-byte windows and caches the whole
  128 bytes: ~1.7 s on the first read, ~54 ms afterwards, no EOF error.
- FUSE exposes the EEPROM read-only by default; the write ioctl remains for
  experiments because write success is still intermittent.

### Latency and robustness follow-up
- Removed the pause/raw/reset session from the DS2431 and DS2413 paths.  They
  now use one short raw-mailbox transaction; the firmware reinitialises the
  1-Wire engine when it finishes, so the autonomous manager keeps running.
- DS2413 `state` is sampled by the bridge once per cycle and served from
  `/sys/.../pio` (about 35 ms), instead of a blocking ioctl per read.
- `output` writes take about 1.2 s end to end.
- Manager commands (`CMD=9`, `CMD=10/11`) are polled slowly after an initial
  quiet window; hammering `REG_CMD` delayed dispatch.
- The manager watchdog now also recovers a wedged 1-Wire pass in `MGR_WAIT`
  after 8 s instead of ignoring idle waits forever.
- Bench results: 120 iterations of all temperatures plus `state` with 0
  failures and 270 ms worst case per iteration; DS2431 block reads and
  `output` values 0..3 verified; DS2431 write still times out.

### HIL (Armbian, no RP2040)
- Added `tests/hil/` with direct-I2C conformance, driver/misc, FUSE, fault,
  lifecycle and soak modes, plus sigrok capture helpers.
- Bench run: driver 7/7, FUSE 5/5, direct 13/13, fault 7/7, lifecycle 4/4.
- 20-minute soak: 0 I/O errors, RSS +20 KB, 0 new dmesg errors; p99
  state/raw ~50 ms, cached EEPROM < 1 ms.
- Logic analyzer: I2C 100 kHz measured 10 µs period; 1-Wire reset 480.5 µs,
  presence 157 µs, write-0 60.2 µs, write-1/read 5.5 µs.
- 400 kHz experiment with a DT overlay: the RK3568 produces 363.6 kHz.
  Single-byte reads are clean, but 73/200 256-byte map reads fail (36.5 %),
  the probe fails intermittently and concurrent readers see I/O errors.
  Current wiring/pull-ups are not good enough; reverted to 100 kHz.  The test
  overlay is in `tests/hil/overlays/at32f421-400k.dts`.
- Found and fixed `1wirefs.service`: `RuntimeDirectory=1wire` conflicted with
  the FUSE mountpoint, so a SIGKILL left a dead mount and systemd failed with
  `status=233/RUNTIME_DIRECTORY`.  The unit now clears a stale mount before
  start and on stop.

### Investigated / not enabled
- A full `w1_bus_master` + `w1_therm`/`w1_ds2431`/`w1_ds2413` binding was
  implemented and exercised against the bridge.  The bridge's raw Match ROM
  scratchpad read is marginal for parasite-powered DS18B20s unless the bus
  has just been through a conversion; `w1_therm` probes the scratchpad at
  slave attach and reports a corrupted resolution.  The stable driver
  therefore uses the bridge's own manager snapshot.
