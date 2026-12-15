# Web console

`web/at32w1web.py` is a zero-dependency Python daemon (stdlib only) that
serves a single-page dashboard and REST API for the bridge.  `web/index.html`
is the page it serves.

## Install

```sh
sudo ./scripts/install.sh --web
# open http://<host>:8080/
```

The service is `at32f421-web.service`; configuration lives in
`/etc/at32f421-web.conf`:

```
AT32WEB_PORT=8080
AT32WEB_BIND=0.0.0.0
AT32WEB_BUS=3
AT32WEB_ADDR=0x42
# optional: AT32WEB_RAW=/dev/at32f421_raw0
```

`AT32WEB_PORT2` (default `8090`) adds a second listener on the same page.
The misc device is discovered automatically from the bridge's `raw_dev`
sysfs attribute unless `AT32WEB_RAW` is set.

## Security

There is deliberately **no authentication**: this is a bench console.  Bind
it to a trusted network (or `127.0.0.1` and use an SSH tunnel).  The daemon
runs as root because it needs `/dev/at32f421_raw` and sysfs.

State-changing POSTs are refused when the `Origin` header does not match the
request `Host`, and the daemon sends no CORS headers, so another website
cannot drive the bridge through the browser.

## API

| Method | Path | Body / result |
|---|---|---|
| GET | `/api/status` | aggregate snapshot (temps, health, pio, speed, RTC) |
| GET | `/api/map` | 256-byte map + register names |
| GET | `/api/mailbox` | 64-byte bank-1 raw mailbox |
| GET | `/api/eeprom` | 128-byte DS2431 + MD5 |
| GET | `/api/ds18b20` | sensors, temperatures, status and cached scratchpads |
| GET | `/api/pio` | raw/latches/pins |
| GET | `/api/diag` | diagnostic registers |
| GET | `/api/events` | event-log window and frame counters |
| GET | `/api/system` | host/kernel/overlay/service state (10 s cache) |
| GET | `/api/dmesg` | dmesg tail |
| GET | `/api/stream` | Server-Sent Events, one snapshot per second |
| POST | `/api/speed` | `{"value":100\|400}` |
| POST | `/api/rtc` | `{"value":<unix>}` |
| POST | `/api/rescan` | `{}` |
| POST | `/api/reset` | `{}` |
| POST | `/api/clear` | `{}` |
| POST | `/api/pio` | `{"value":0..3}` |
| POST | `/api/eeprom/write` | `{"block":0..15,"data":[8 bytes]}` |
| POST | `/api/ds18b20/refresh` | `{}` — re-read all scratchpads |
| POST | `/api/ds18b20/write` | `{"rom":"..","th":..,"tl":..,"config":..,"save":true/false}` |
| POST | `/api/fault` | `{"code":1..10}` |
| POST | `/api/raw` | `{"ctrl":0..255,"tx":[..],"rx_len":0..32,"pullup_ms":0..10000}` |
| POST | `/api/services` | `{"action":"restart-1wirefs"\|"reload-module"\|"reboot"}` |

Invalid or out-of-range bodies return HTTP 400 with `{"error": ...}`.
POSTs for a feature the bridge's capability bitmap does not advertise return
HTTP 501.  While the driver is in mainline w1-master mode (`mode=w1`),
snapshot-only endpoints return HTTP 503 and the UI hides the corresponding
tabs and controls.  Up to four SSE clients are served concurrently; more get
HTTP 503.

`/api/status` and `/api/system` include a `bridge` object with the sysfs
identity/capability fields (`bridge_id`, `fw_version`, `caps`, `caps_value`,
`mode`, `raw_dev`) when present.  The UI uses `caps_value` and `mode` to hide
unsupported controls and show a warning in w1-master mode; legacy bridges
without a caps file keep the full snapshot UI.

## Notes

- The map is served through the kernel driver's cached `raw` attribute.
- EEPROM reads use the FUSE cache (`/run/1wire/devices/2d-*/eeprom`); writes
  go through the same FUSE file, so its cache is invalidated automatically.
  If the filesystem is not mounted the daemon falls back to the raw ioctls.
- The DS2413 switches reflect the last *commanded* latch; the sampled
  `raw`/`latches`/`pins` are shown separately as readback.

- DS18B20 scratchpads are read directly with `Match ROM` + `Read
  Scratchpad (0xBE)` through the raw ioctl, one transaction per sensor, so a
  refresh takes only a few milliseconds and does not disturb the manager's
  selected sensor.
- Mailbox and EEPROM hex dumps show a tooltip per byte (bit decoding for the
  mailbox control/flag/status bytes, block/offset/ASCII for the EEPROM).  On
  touch screens a tap pins the tooltip.


## Monitoring links

The bench runs Netdata on `:19999` (enabled at boot).  It auto-discovers the
`at32f421` hwmon device and plots one line per DS18B20, labelled with the ROM
id.  Configuration: bind `0.0.0.0:19999`, `update every = 2`, dbengine with a
64 MB ring (about one hour).  The console header links straight to the old
dashboard's Sensors → temperature page, where the seven DS18B20 lines are
labelled with their ROM ids.

The header also links to the optional Prometheus/Grafana dashboard on
`:3000`.  Grafana is heavy for the ROCK 3A, so it is kept stopped when not
in use; start it with `systemctl start grafana-server`.  See
[`grafana.md`](grafana.md) for the stack and the `at32f421-metrics.py`
textfile exporter.  Neither service is required by the console, the driver
or `1wirefs`.


## Sensors tab

The **Sensors** tab shows only the DS18B20 channels: one large card per
sensor (ROM, temperature in 42 px, TH/TL, resolution, CRC) and a full-width
seven-line trend chart.  History is kept in the browser (600 points at 2 s,
about 20 minutes) and polling stops while the tab is inactive.

## DS18B20 tab

The **DS18B20** tab lists every sensor's scratchpad: ROM, temperature,
status, TH, TL, resolution, configuration, CRC and the raw nine bytes.  TH,
TL and resolution are edited inline; **Save** writes the scratchpad in RAM
(`0x4E`) and copies it to EEPROM (`0x48` with a strong pull-up).  The API
also accepts `save:false` for a RAM-only write.  The page re-reads the
scratchpad through the same Match ROM + `0xBE` path described above.
