# Raw 1-Wire mailbox protocol (map version 0x08)

## Version compatibility

The shared policy lives in [`../protocol/README.md`](../protocol/README.md).
In short: consumers accept `REG_VERSION >= AT32_MAP_VERSION`; a
backward-compatible addition may keep the version, while removing, moving or
reinterpreting an existing field requires a bump.  The firmware and Linux are
updated together, and the bench sync records both repository SHAs.

The bridge keeps the existing 256-byte register map in **bank 0**.  Writing
`REG_BANK` (`0x4B`) to `1` maps `0x40..0x7F` to a small raw-transaction
mailbox; writing it back to `0` restores the normal map.  `REG_BANK` is
excluded from the map CRC.

## Bank 2: DS18B20 scratchpad cache

The firmware keeps the last good 9-byte scratchpad of every DS18B20 it reads
during its normal temperature pass.  Writing `REG_BANK = 2` exposes that
cache as a read-only bank; writing `REG_BANK = 0` restores the map.

| Bank-2 offset | Size | Meaning |
|---|---|---|
| `0x00..0x8F` | 144 | 16 × 9-byte scratchpad, in DS18B20 order (same order as `REG_TEMP`) |
| `0x90..0x91` | 2 | CRC-16/CCITT-FALSE over the 144 bytes, little endian |
| `0x92..0x93` | 2 | valid bitmap, bit N = scratchpad N was read successfully |
| `0x94..0x95` | 2 | manager cycle when the cache was last updated |

Read sequence: `REG_BANK = 2`, read `0x00..0x95`, verify the CRC, then
`REG_BANK = 0`.  Writes to bank 2 are ignored.  The CRC may mismatch while a
sensor pass is updating the cache; retry.

## Mailbox registers

| Offset | Name | Access | Meaning |
|--------|------|--------|---------|
| `0x40` | `MB_CTRL` | RW | start / mode bits |
| `0x41` | `MB_FLAGS` | RO | busy/done/presence/error |
| `0x42` | `MB_TX_LEN` | RW | bytes to write (0..20) |
| `0x43` | `MB_RX_LEN` | RW | bytes to read (0..32) |
| `0x44` | `MB_PULLUP_MS_L` | RW | strong pull-up duration, low byte |
| `0x45` | `MB_PULLUP_MS_H` | RW | strong pull-up duration, high byte |
| `0x46` | `MB_STATUS` | RO | last `ow_status_t` (`0` = OK) |
| `0x47..0x4B` | — | — | `0x47..0x4A` unused; `0x4B` is `REG_BANK` |
| `0x4C..0x5F` | `MB_TX` | RW | 20 transmit bytes |
| `0x60..0x7F` | `MB_RX` | RO | receive bytes |

`MB_CTRL` bits:

| Bit | Name | Meaning |
|-----|------|---------|
| 0 | `START` | start a transaction (self-clearing) |
| 1 | `STRONG` | hold a strong pull-up for `MB_PULLUP_MS` after the transfer |
| 2 | `NO_RESET` | do not issue a 1-Wire reset before the transfer |
| 3 | `RESET_ONLY` | issue only a reset (for `reset_bus`) |
| 4 | `PULLUP_ONLY` | skip reset/TX/RX, only hold the strong pull-up |
| 5 | `SEARCH` | run a full ROM search; TX/RX are ignored |
| 6 | `TOUCH` | one combined write/read bit slot (`TX[0]` = bit, `RX[0]` = sample) |
| 7 | `RESET_AFTER` | issue a 1-Wire reset after TX/RX (aborts a DS2431 scratchpad readback) |

`MB_FLAGS` bits:

| Bit | Name | Meaning |
|-----|------|---------|
| 0 | `BUSY` | transaction is pending or running |
| 1 | `DONE` | transaction finished |
| 2 | `ERROR` | `MB_STATUS` is non-zero |
| 3 | `PRESENCE` | a device answered the reset |
| 4 | `STRONG` | strong pull-up is active |
| 5 | `NO_PRESENCE` | reset ran and no device answered |

## Transaction sequence

1. Write `REG_BANK = 1`.
2. Write `MB_TX_LEN`, `MB_RX_LEN`, `MB_PULLUP_MS` (four bytes starting at
   `0x42`).
3. Write the TX bytes (if any) starting at `0x4C`.
4. Write `MB_CTRL = START | mode`.
5. Wait for `MB_FLAGS.DONE` (the bridge's I2C slave only runs its 1-Wire state
   machine between I2C frames, so leave a quiet gap rather than polling in a
   tight loop).
6. Read `MB_STATUS` and `MB_RX`.
7. Write `REG_BANK = 0`.

A normal 1-Wire byte exchange uses `NO_RESET` for every byte after the first
`reset_bus`; `reset_bus` itself uses `RESET_ONLY`.  A DS18B20 conversion uses
`START | STRONG` with the conversion time in `MB_PULLUP_MS`.

## Raw search

`START | SEARCH` runs the existing `ow_search` state machine and publishes a
fresh ROM table.  The host then switches back to bank 0 and reads
`REG_DEVICES`/`REG_ROMS` (or the whole map and validates `REG_MAP_CRC`).

## DS2431 write (firmware manager command)

`REG_CMD = 9` runs the firmware's `ds2431_write_start`/`ds2431_write_poll`
state machine (Write Scratchpad → read/verify → Copy Scratchpad → status).

1. Write `REG_BANK = 1`.
2. Put 8 data bytes at `MB_TX[0..7]` and the block number (0..15) at
   `MB_TX[8]` (`0x4C..0x54`).
3. Write `REG_BANK = 0`.
4. Write `REG_CMD = 9`.
5. Poll `REG_CMD`: `0x40` = running, `0x80` = success, `0x81` = failure.
6. On success `REG_FLAGS` bit 7 (`FLAG_EEPROM_WRITE`) is set and
   `REG_EEPROM_STATUS` is `0`.

The manager performs the 1-Wire write; the host does not need a raw
transaction.  After the write/verify/copy sequence the manager publishes the
map instead of immediately starting the PIO sample, leaving the DS2431 time
to finish its internal programming before the next 1-Wire cycle.  The first
write after boot can take several seconds while the manager reaches its idle
window; later writes are faster.

## DS2413 PIO

The autonomous manager samples the single DS2413 with Skip ROM + `0xF5` once
per cycle and stores the result in the last three bytes of the raw-mailbox TX
window (bank 1):

| Address | Meaning |
|---------|---------|
| `0x5D` | sample status (`0x00` = OK, `0xFF` = no DS2413, else `ow_status_t`) |
| `0x5E` | raw PIO byte returned by the device |
| `0x5F` | marker `0xA5` (the driver treats a different value as a stale window) |

The normal TX lengths (4..9 bytes) do not reach these bytes; only a full
20-byte generic transfer overwrites them temporarily.

The driver exposes `0x5E` as `/sys/bus/i2c/devices/<bus>-0042/pio`, so a
`state` read never performs a 1-Wire transaction.  A PIO write (`0x5A` +
data + complement) still uses a raw mailbox transaction; the bridge answers
`0xAA` on success.

On the bench the raw byte tracks the written latch value 0..3 as
`0xf0`, `0xd2`, `0x78`, `0x5a`.  `CMD=10`/`CMD=11` remain available in the
firmware for a manager-scheduled PIO transaction but the Linux driver now
uses the sampled value and the raw mailbox instead.

## Manager interaction

The map-based driver leaves the autonomous manager running.  DS2431 block
reads and DS2413 output use a short raw-mailbox transaction in the manager's
service window; no pause or reset is needed.  The DS2431 write uses
`REG_CMD=9` and the manager's own state machine.

## DS2413 latch encoding (bench)

On the current bench the sampled PIO byte maps to the two latch bits as
follows (also shown in the web console):

| latches | PIOB | PIOA | raw byte |
|---:|---:|---:|---|
| 0 | 0 | 0 | `0xf0` |
| 1 | 0 | 1 | `0xd2` |
| 2 | 1 | 0 | `0x78` |
| 3 | 1 | 1 | `0x5a` |

Writing uses the standard `0x5A` PIO Access Write with
`data = (latches & 3) | 0xFC` and its complement; the device acknowledges
with `0xAA`.
