/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Pure decode helpers shared by the kernel driver and host tests.
 *
 * Keep this file free of kernel APIs: it only needs the protocol header and
 * fixed-width types, so it compiles both as part of the module and as a
 * standalone userspace test.
 */
#ifndef AT32F421_DECODE_H
#define AT32F421_DECODE_H

#ifdef __KERNEL__
#include <linux/types.h>
#else
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#endif

#include "at32f421_regs.h"

struct at32_scratch_info {
	int16_t temp_raw;
	int8_t th;
	int8_t tl;
	uint8_t config;
	uint8_t resolution;
	bool crc_ok;
};

/* CRC-16/CCITT-FALSE, used for the bank-2 payload. */
static inline uint16_t at32_crc16_plain(const uint8_t *data, size_t len)
{
	uint16_t crc = 0xFFFF;
	size_t i;
	int b;

	for (i = 0; i < len; i++) {
		crc ^= (uint16_t)((uint16_t)data[i] << 8);
		for (b = 0; b < 8; b++)
			crc = (crc & 0x8000) ? (uint16_t)((crc << 1) ^ 0x1021)
					     : (uint16_t)(crc << 1);
	}
	return crc;
}

/* Dallas/Maxim CRC-8, used inside a DS18B20 scratchpad. */
static inline uint8_t at32_crc8_ds18b20(const uint8_t *data, size_t len)
{
	uint8_t crc = 0;
	size_t i;
	int b;

	for (i = 0; i < len; i++) {
		crc ^= data[i];
		for (b = 0; b < 8; b++)
			crc = (crc & 1) ? (uint8_t)((crc >> 1) ^ 0x8C)
					: (uint8_t)(crc >> 1);
	}
	return crc;
}

/* Convert a DS18B20 temperature register to milli-degrees, C-style.
 * Returns false for the 0x8000 "not converted" sentinel. */
static inline bool at32_temp_mc(int16_t raw, long *mc)
{
	if (raw == (int16_t)0x8000)
		return false;
	*mc = (long)raw * 1000 / 16;
	return true;
}

/* Decode the first eight bytes of a DS18B20 scratchpad and verify its CRC. */
static inline void at32_scratch_decode(const uint8_t *sp,
				       struct at32_scratch_info *out)
{
	out->temp_raw = (int16_t)(sp[0] | ((uint16_t)sp[1] << 8));
	out->th = (int8_t)sp[2];
	out->tl = (int8_t)sp[3];
	out->config = sp[4];
	out->resolution = (uint8_t)(9 + ((sp[4] >> 5) & 3));
	out->crc_ok = at32_crc8_ds18b20(sp, 8) == sp[8];
}

/* Validate a full bank-2 frame (AT32_SCRATCH_BANK_TOTAL bytes). */
static inline bool at32_scratch_bank_crc_ok(const uint8_t *bank)
{
	uint16_t stored = (uint16_t)(bank[AT32_SCRATCH_BANK_CRC_L] |
				     ((uint16_t)bank[AT32_SCRATCH_BANK_CRC_H] << 8));

	return at32_crc16_plain(bank, AT32_SCRATCH_BANK_SIZE) == stored;
}

static inline uint16_t at32_scratch_bank_valid(const uint8_t *bank)
{
	return (uint16_t)(bank[AT32_SCRATCH_BANK_VALID_L] |
			  ((uint16_t)bank[AT32_SCRATCH_BANK_VALID_H] << 8));
}

static inline uint16_t at32_scratch_bank_cycle(const uint8_t *bank)
{
	return (uint16_t)(bank[AT32_SCRATCH_BANK_CYCLE_L] |
			  ((uint16_t)bank[AT32_SCRATCH_BANK_CYCLE_H] << 8));
}

/* Return the ROM for a DS18B20 channel, or NULL.  The channel order matches
 * REG_TEMP: non-DS18B20 slots are skipped. */
static inline const uint8_t *at32_map_ds18b20_rom(const uint8_t *map,
						  int channel)
{
	int count = map[REG_DS18B20];
	int ds = 0;

	if (channel < 0 || count > (int)AT32_DEV_MAX)
		return (const uint8_t *)0;
	if (channel >= count)
		return (const uint8_t *)0;

	for (int i = 0; i < (int)AT32_DEV_MAX; i++) {
		const uint8_t *rom = &map[REG_ROMS + 8 * i];

		if (rom[0] != AT32_FAMILY_DS18B20)
			continue;
		if (ds == channel)
			return rom;
		ds++;
	}
	return (const uint8_t *)0;
}

#endif /* AT32F421_DECODE_H */
