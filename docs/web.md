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
AT32WEB_TOKEN=
```

`AT32WEB_PORT2` (default `8090`) adds a second listener on the same page.

## Authentication

With `AT32WEB_TOKEN` empty the console is open to everyone who can reach the
port.  On a shared network set a token:

```sh
AT32WEB_TOKEN=choose-a-long-random-string
```

Then open the page once as `http://<host>:8080/?token=<token>`.  The daemon
sets an `HttpOnly`, `SameSite=Strict` cookie and the page, its `fetch` calls
and the SSE stream keep working.  `Authorization: Bearer <token>` and
`?token=` are also accepted.

State-changing POSTs are additionally refused when the `Origin` header does
not match the request `Host`, and the daemon does not send CORS headers, so
another website cannot drive the bridge.  The daemon runs as root (needed
for `/dev/at32f421_raw` and sysfs); treat the token like a root password.

## API

| Method | Path | Body / result |
|---|---|---|
| GET | `/api/status` | aggregate snapshot (temps, health, pio, speed, RTC) |
| GET | `/api/map` | 256-byte map + register names |
| GET | `/api/mailbox` | 64-byte bank-1 raw mailbox |
| GET | `/api/eeprom` | 128-byte DS2431 + MD5 |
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
| POST | `/api/fault` | `{"code":1..10}` |
| POST | `/api/raw` | `{"ctrl":0..255,"tx":[..],"rx_len":0..32,"pullup_ms":0..10000}` |
| POST | `/api/services` | `{"action":"restart-1wirefs"\|"reload-module"\|"reboot"}` |

Invalid or out-of-range bodies return HTTP 400 with `{"error": ...}`.
Up to four SSE clients are served concurrently; more get HTTP 503.

## Notes

- The map is served through the kernel driver's cached `raw` attribute.
- EEPROM reads use the FUSE cache (`/run/1wire/devices/2d-*/eeprom`); writes
  go through the same FUSE file, so its cache is invalidated automatically.
  If the filesystem is not mounted the daemon falls back to the raw ioctls.
- The DS2413 switches reflect the last *commanded* latch; the sampled
  `raw`/`latches`/`pins` are shown separately as readback.
