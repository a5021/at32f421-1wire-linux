/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Host-side tests for kernel/at32f421_ioctl_check.h.
 *
 * Build and run with:
 *   make -C kernel host-test
 */
#include <stdio.h>

#include "at32f421_ioctl_check.h"

static int checks;
static int failures;

#define CHECK(cond) do {                                            \
    checks++;                                                       \
    if (!(cond)) {                                                  \
        failures++;                                                 \
        printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);      \
    }                                                               \
} while (0)

static void test_raw_lengths(void)
{
    CHECK(at32_raw_len_ok(0, 0));
    CHECK(at32_raw_len_ok(REG_RAW_TX_MAX, REG_RAW_RX_MAX));
    CHECK(at32_raw_len_ok(REG_RAW_TX_MAX, 0));
    CHECK(at32_raw_len_ok(0, REG_RAW_RX_MAX));
    CHECK(!at32_raw_len_ok(REG_RAW_TX_MAX + 1u, 0));
    CHECK(!at32_raw_len_ok(0, REG_RAW_RX_MAX + 1u));
    CHECK(!at32_raw_len_ok(255u, 255u));
}

static void test_pullup_clamp(void)
{
    CHECK(at32_pullup_clamp(0) == 0);
    CHECK(at32_pullup_clamp(1) == 1);
    CHECK(at32_pullup_clamp(9999) == 9999);
    CHECK(at32_pullup_clamp(AT32_PULLUP_MAX_MS) == AT32_PULLUP_MAX_MS);
    CHECK(at32_pullup_clamp(AT32_PULLUP_MAX_MS + 1u) == AT32_PULLUP_MAX_MS);
    CHECK(at32_pullup_clamp(65535u) == AT32_PULLUP_MAX_MS);
}

static void test_ds2431_block(void)
{
    CHECK(at32_ds2431_block_ok(0));
    CHECK(at32_ds2431_block_ok(1));
    CHECK(at32_ds2431_block_ok(15));
    CHECK(!at32_ds2431_block_ok(16));
    CHECK(!at32_ds2431_block_ok(255));
}

static void test_ds2431_window(void)
{
    CHECK(at32_ds2431_window_ok(0, 1));
    CHECK(at32_ds2431_window_ok(0, 32));
    CHECK(at32_ds2431_window_ok(8, 32));
    CHECK(at32_ds2431_window_ok(96, 32));
    CHECK(at32_ds2431_window_ok(120, 8));
    CHECK(!at32_ds2431_window_ok(120, 9));
    CHECK(!at32_ds2431_window_ok(1, 8));
    CHECK(!at32_ds2431_window_ok(0, 0));
    CHECK(!at32_ds2431_window_ok(0, 33));
    CHECK(!at32_ds2431_window_ok(128, 1));
    CHECK(!at32_ds2431_window_ok(248, 8));
}

static void test_ds2413_data(void)
{
    CHECK(at32_ds2413_data(0x00) == 0xFC);
    CHECK(at32_ds2413_data(0x01) == 0xFD);
    CHECK(at32_ds2413_data(0x02) == 0xFE);
    CHECK(at32_ds2413_data(0x03) == 0xFF);
    CHECK(at32_ds2413_data(0xFC) == 0xFC);
    CHECK(at32_ds2413_data(0xFF) == 0xFF);
    CHECK(at32_ds2413_data(0x04) == 0xFC);
}

int main(void)
{
    test_raw_lengths();
    test_pullup_clamp();
    test_ds2431_block();
    test_ds2431_window();
    test_ds2413_data();

    printf("%d checks, %d failure(s)\n", checks, failures);
    return failures ? 1 : 0;
}
