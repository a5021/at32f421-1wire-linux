/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Host-side tests for kernel/at32f421_decode.h.
 *
 * Build and run with:
 *   make -C kernel host-test
 */
#include <stdio.h>
#include <string.h>

#include "../at32f421_decode.h"

static int checks;
static int failures;

#define CHECK(cond) do {						\
	checks++;							\
	if (!(cond)) {							\
		failures++;						\
		printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);	\
	}								\
} while (0)

static void make_scratch(uint8_t *sp, int16_t raw, int8_t th, int8_t tl,
			 uint8_t config)
{
	memset(sp, 0, AT32_SCRATCH_STRIDE);
	sp[0] = (uint8_t)(raw & 0xFF);
	sp[1] = (uint8_t)(((uint16_t)raw >> 8) & 0xFF);
	sp[2] = (uint8_t)th;
	sp[3] = (uint8_t)tl;
	sp[4] = config;
	sp[5] = 0xFF;
	sp[6] = 0x1F;
	sp[7] = 0x0C;
	sp[8] = at32_crc8_ds18b20(sp, 8);
}

static void test_crc(void)
{
	static const uint8_t vector[] = "123456789";
	static const uint8_t scratch[] = {
		0xBE, 0x01, 75, 70, 0x7F, 0xFF, 0x02, 0x10
	};

	CHECK(at32_crc16_plain(vector, 9) == 0x29B1);
	CHECK(at32_crc16_plain(NULL, 0) == 0xFFFF);
	CHECK(at32_crc8_ds18b20(scratch, 8) == 0xFE);
}

static void test_temperature(void)
{
	long mc = 0;

	CHECK(at32_temp_mc(0x0191, &mc) && mc == 25062);
	CHECK(at32_temp_mc(16, &mc) && mc == 1000);
	CHECK(at32_temp_mc(0, &mc) && mc == 0);
	/* C truncates toward zero: -0.0625 C is -62 mC, not -63. */
	CHECK(at32_temp_mc(-1, &mc) && mc == -62);
	CHECK(at32_temp_mc(-16, &mc) && mc == -1000);
	CHECK(!at32_temp_mc((int16_t)0x8000, &mc));
}

static void test_scratch_decode(void)
{
	uint8_t sp[AT32_SCRATCH_STRIDE];
	struct at32_scratch_info info;

	make_scratch(sp, 0x0191, -128, -1, 0x5F);
	at32_scratch_decode(sp, &info);
	CHECK(info.temp_raw == 0x0191);
	CHECK(info.th == -128);
	CHECK(info.tl == -1);
	CHECK(info.config == 0x5F);
	CHECK(info.resolution == 11);
	CHECK(info.crc_ok);

	sp[8] ^= 0x01;
	at32_scratch_decode(sp, &info);
	CHECK(!info.crc_ok);

	for (uint8_t i = 0; i < 4; i++) {
		uint8_t config = (uint8_t)(0x1F | (i << 5));

		make_scratch(sp, 400, 25, 20, config);
		at32_scratch_decode(sp, &info);
		CHECK(info.resolution == 9 + i);
	}
}

static void test_bank2(void)
{
	uint8_t bank[AT32_SCRATCH_BANK_TOTAL];
	uint16_t crc;

	memset(bank, 0, sizeof(bank));
	for (int i = 0; i < (int)AT32_DEV_MAX; i++)
		make_scratch(&bank[i * AT32_SCRATCH_STRIDE], 400 + i, 30, 20, 0x7F);
	crc = at32_crc16_plain(bank, AT32_SCRATCH_BANK_SIZE);
	bank[AT32_SCRATCH_BANK_CRC_L] = (uint8_t)(crc & 0xFF);
	bank[AT32_SCRATCH_BANK_CRC_H] = (uint8_t)(crc >> 8);
	bank[AT32_SCRATCH_BANK_VALID_L] = 0x05;
	bank[AT32_SCRATCH_BANK_VALID_H] = 0x80;
	bank[AT32_SCRATCH_BANK_CYCLE_L] = 0x34;
	bank[AT32_SCRATCH_BANK_CYCLE_H] = 0x12;

	CHECK(at32_scratch_bank_crc_ok(bank));
	CHECK(at32_scratch_bank_valid(bank) == 0x8005);
	CHECK(at32_scratch_bank_cycle(bank) == 0x1234);

	bank[0] ^= 0x01;
	CHECK(!at32_scratch_bank_crc_ok(bank));
}

static void put_rom(uint8_t *map, int slot, uint8_t family, uint8_t tag)
{
	uint8_t *rom = &map[REG_ROMS + 8 * slot];

	memset(rom, 0, 8);
	rom[0] = family;
	rom[1] = tag;
}

static void test_channel_order(void)
{
	uint8_t map[AT32_MAP_SIZE];
	const uint8_t *rom;

	memset(map, 0, sizeof(map));
	map[REG_DS18B20] = 3;
	put_rom(map, 0, AT32_FAMILY_DS18B20, 1);
	put_rom(map, 1, AT32_FAMILY_DS2431, 2);
	put_rom(map, 2, AT32_FAMILY_DS18B20, 8);
	put_rom(map, 3, AT32_FAMILY_DS2413, 3);
	put_rom(map, 4, AT32_FAMILY_DS18B20, 15);

	rom = at32_map_ds18b20_rom(map, 0);
	CHECK(rom && rom[1] == 1);
	rom = at32_map_ds18b20_rom(map, 1);
	CHECK(rom && rom[1] == 8);
	rom = at32_map_ds18b20_rom(map, 2);
	CHECK(rom && rom[1] == 15);
	CHECK(at32_map_ds18b20_rom(map, 3) == NULL);
	CHECK(at32_map_ds18b20_rom(map, -1) == NULL);

	map[REG_DS18B20] = 99;
	CHECK(at32_map_ds18b20_rom(map, 16) == NULL);

	map[REG_DS18B20] = 2;
	CHECK(at32_map_ds18b20_rom(map, 2) == NULL);
}

int main(void)
{
	test_crc();
	test_temperature();
	test_scratch_decode();
	test_bank2();
	test_channel_order();

	printf("%d checks, %d failure(s)\n", checks, failures);
	return failures ? 1 : 0;
}
