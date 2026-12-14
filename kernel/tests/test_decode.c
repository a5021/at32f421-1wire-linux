/* SPDX-License-Identifier: MIT */
/*
 * Host-side tests for protocol/at32f421_decode.h.
 *
 * The vectors come from protocol/at32f421_vectors.h, generated from the same
 * JSON that the Linux kernel host test and the web tests consume.
 */
#include <stdio.h>
#include <string.h>

#include "at32f421_decode.h"
#include "at32f421_vectors.h"

static int checks;
static int failures;

#define CHECK(cond) do {                                            \
    checks++;                                                       \
    if (!(cond)) {                                                  \
        failures++;                                                 \
        printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);      \
    }                                                               \
} while (0)

static void test_crc(void)
{
    for (size_t i = 0; i < at32_vec_crc16_plain_count; i++) {
        const struct at32_crc16_vector *v = &at32_vec_crc16_plain[i];

        CHECK(at32_crc16_plain(v->data, v->len) == v->crc);
    }
    for (size_t i = 0; i < at32_vec_crc8_ds18b20_count; i++) {
        const struct at32_crc8_vector *v = &at32_vec_crc8_ds18b20[i];

        CHECK(at32_crc8_ds18b20(v->data, v->len) == v->crc);
    }
    for (size_t i = 0; i < at32_vec_crc16_maxim_count; i++) {
        const struct at32_crc16_vector *v = &at32_vec_crc16_maxim[i];

        CHECK(at32_crc16_maxim(v->data, v->len) == v->crc);
    }
}

static void test_compatibility(void)
{
    CHECK(at32_map_version_compatible(AT32_MAP_VERSION));
    CHECK(!at32_map_version_compatible((uint8_t)(AT32_MAP_VERSION - 1u)));
    CHECK(at32_map_version_compatible((uint8_t)(AT32_MAP_VERSION + 1u)));
}

static void test_temperature(void)
{
    for (size_t i = 0; i < at32_vec_temperatures_count; i++) {
        const struct at32_temp_vector *v = &at32_vec_temperatures[i];
        long mc = 0;
        bool valid = at32_temp_mc(v->raw, &mc);

        CHECK(valid == v->valid);
        if (valid) {
            CHECK(mc == v->mc);
        }
    }
}

static void test_scratch_decode(void)
{
    for (size_t i = 0; i < at32_vec_scratchpads_count; i++) {
        const struct at32_scratch_vector *v = &at32_vec_scratchpads[i];
        struct at32_scratch_info info;

        at32_scratch_decode(v->sp, &info);
        CHECK(info.temp_raw == v->temp_raw);
        CHECK(info.th == v->th);
        CHECK(info.tl == v->tl);
        CHECK(info.config == v->config);
        CHECK(info.resolution == v->resolution);
        CHECK(info.crc_ok == v->crc_ok);
    }
}

static void test_bank2(void)
{
    for (size_t i = 0; i < at32_vec_bank2_count; i++) {
        const struct at32_bank2_vector *v = &at32_vec_bank2[i];
        uint8_t corrupt[AT32_SCRATCH_BANK_TOTAL];

        CHECK(at32_scratch_bank_crc_ok(v->frame) == v->crc_ok);
        if (v->crc_ok) {
            CHECK(at32_scratch_bank_valid(v->frame) == v->valid);
            CHECK(at32_scratch_bank_cycle(v->frame) == v->cycle);
        }

        memcpy(corrupt, v->frame, sizeof(corrupt));
        corrupt[0] ^= 0x01u;
        CHECK(!at32_scratch_bank_crc_ok(corrupt));
    }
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


static void test_info_page(void)
{
    uint8_t page[REG_INFO_SIZE];
    struct at32_info info;
    uint16_t crc;
    uint32_t caps = AT32_CAP_RAW_MAILBOX | AT32_CAP_W1_MASTER;

    memset(page, 0, sizeof(page));
    page[REG_INFO_MAGIC] = REG_INFO_MAGIC_VALUE;
    page[REG_INFO_VERSION] = REG_INFO_VERSION_VALUE;
    page[REG_INFO_BRIDGE_ID] = AT32_BRIDGE_ID_AT32F421;
    page[REG_INFO_FW_MAJOR] = 1;
    page[REG_INFO_FW_MINOR] = 2;
    page[REG_INFO_FW_PATCH] = 3;
    page[REG_INFO_CAPS] = (uint8_t)(caps & 0xFFu);
    page[REG_INFO_CAPS + 1u] = (uint8_t)((caps >> 8) & 0xFFu);
    page[REG_INFO_CAPS + 2u] = (uint8_t)((caps >> 16) & 0xFFu);
    page[REG_INFO_CAPS + 3u] = (uint8_t)((caps >> 24) & 0xFFu);
    page[REG_INFO_DEV_MAX] = DEV_MAX;
    page[REG_INFO_RAW_TX_MAX] = REG_RAW_TX_MAX;
    page[REG_INFO_RAW_RX_MAX] = REG_RAW_RX_MAX;
    page[REG_INFO_MAP_VERSION] = BRIDGE_MAP_VERSION;
    crc = at32_crc16_plain(page, REG_INFO_CRC_OFFSET);
    page[REG_INFO_CRC_L] = (uint8_t)(crc & 0xFFu);
    page[REG_INFO_CRC_H] = (uint8_t)(crc >> 8);

    CHECK(at32_info_parse(page, &info));
    CHECK(info.version == REG_INFO_VERSION_VALUE);
    CHECK(info.bridge_id == AT32_BRIDGE_ID_AT32F421);
    CHECK(info.fw_major == 1 && info.fw_minor == 2 && info.fw_patch == 3);
    CHECK(info.caps == caps);
    CHECK(info.max_devices == DEV_MAX);
    CHECK(info.raw_tx_max == REG_RAW_TX_MAX);
    CHECK(info.raw_rx_max == REG_RAW_RX_MAX);
    CHECK(info.map_version == BRIDGE_MAP_VERSION);

    page[REG_INFO_CRC_L] ^= 0x01u;
    CHECK(!at32_info_parse(page, &info));
    page[REG_INFO_CRC_L] ^= 0x01u;
    page[REG_INFO_MAGIC] = REG_MAGIC_VALUE;  /* legacy firmware clamps to bank 0 */
    CHECK(!at32_info_parse(page, &info));
}

int main(void)
{
    test_crc();
    test_compatibility();
    test_temperature();
    test_scratch_decode();
    test_bank2();
    test_channel_order();
    test_info_page();

    printf("%d checks, %d failure(s)\n", checks, failures);
    return failures ? 1 : 0;
}
