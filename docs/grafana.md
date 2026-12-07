# Grafana dashboard

The bench runs a Prometheus/Grafana stack for the DS18B20 channels.

```
at32f421 hwmon + scratchpad sysfs
        │
        ▼
/usr/local/sbin/at32f421-metrics.py  (every 5 s)
        │  textfile
        ▼
/var/lib/prometheus/node-exporter/at32f421.prom
        │
        ▼
prometheus-node-exporter :9100
        │  scrape every 2 s
        ▼
Prometheus :9090  (7 d retention)
        │
        ▼
Grafana :3000
```

## URLs

| Service | URL |
|---|---|
| Grafana | `http://<host>:3000/` |
| Dashboard | `http://<host>:3000/d/at32f421-ds18b20/at32f421-ds18b20` |
| Prometheus | `http://<host>:9090/` |
| Netdata | `http://<host>:19999/old/#menu_sensors_submenu_temperature` |

Grafana login: `admin` / `admin` (change it in **Administration → Users**).

The web console header has `netdata` and `grafana` links.

## Metrics

`at32f421-metrics.py` exports:

- `ds18b20_temp_celsius{rom,index}`
- `ds18b20_th_celsius{rom,index}`
- `ds18b20_tl_celsius{rom,index}`
- `ds18b20_config{rom,index}`
- `ds18b20_resolution_bits{rom,index}`
- `ds18b20_crc_ok{rom,index}`
- `ds18b20_fault{rom,index}`

The exporter reads the `at32f421` hwmon device (temperatures and ROM labels)
and the `scratchpads` sysfs attribute (TH/TL/config/resolution/CRC).

## Dashboard

The provisioned dashboard **AT32F421 DS18B20** (folder `AT32F421`) has:

- eight stat panels: seven per-sensor temperatures and a fault counter;
- a full-width time-series chart with ROM-labelled legend and min/max/last.

The dashboard is provisioned from
`grafana/dashboards/at32f421.json`; Grafana reloads it every 10 s.

## Files on the target

| Path | Purpose |
|---|---|
| `/usr/local/sbin/at32f421-metrics.py` | metrics exporter loop |
| `/etc/systemd/system/at32f421-metrics.service` | keeps the exporter running |
| `/var/lib/prometheus/node-exporter/at32f421.prom` | textfile collector input |
| `/etc/prometheus/prometheus.yml` | `node` job, 2 s scrape |
| `/etc/default/prometheus` | 7 d retention |
| `/etc/grafana/provisioning/datasources/prometheus.yml` | Prometheus data source |
| `/etc/grafana/provisioning/dashboards/at32f421.yml` | dashboard provider |
| `/var/lib/grafana/dashboards/at32f421.json` | provisioned dashboard |

## Notes

- Grafana 13 is relatively heavy for the Rock 3A. The first start after an
  install can take 1–2 minutes while it initialises its database; avoid
  unnecessary restarts.
- Grafana's background plugin installer is disabled in
  `/etc/grafana/grafana.ini` (`[plugins] preinstall_disabled = true`,
  `preinstall_auto_update = false`) to keep startup light.
- `/var/log` is a zram filesystem. `/etc/tmpfiles.d/netdata.conf` recreates
  `/var/log/netdata` at boot; Netdata needs it.
- The exporter writes every 5 s; Prometheus scrapes node_exporter every 2 s.
  Change the exporter interval in `at32f421-metrics.service` if needed.
