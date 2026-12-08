/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Pure validation helpers for the /dev/at32f421_raw ioctl ABI.
 *
 * Kept out of the kernel driver so the same rules can be compiled and tested
 * as a userspace host test.  No kernel APIs are used here.
 */
#ifndef AT32F421_IOCTL_CHECK_H
#define AT32F421_IOCTL_CHECK_H

#ifdef __KERNEL__
#include <linux/types.h>
#else
#include <stdbool.h>
#include <stdint.h>
#endif

#include "at32f421_regs.h"

#define AT32_PULLUP_MAX_MS 10000u

static inline bool at32_raw_len_ok(uint8_t tx_len, uint8_t rx_len)
{
	return tx_len <= REG_RAW_TX_MAX && rx_len <= REG_RAW_RX_MAX;
}

static inline uint16_t at32_pullup_clamp(uint16_t pullup_ms)
{
	return pullup_ms > AT32_PULLUP_MAX_MS ? AT32_PULLUP_MAX_MS : pullup_ms;
}

static inline bool at32_ds2431_block_ok(uint8_t block)
{
	return block < 16u;
}

static inline bool at32_ds2431_window_ok(uint8_t offset, uint8_t len)
{
	return ((offset & 7u) == 0u) && offset < 128u &&
	       len >= 1u && len <= 32u &&
	       (uint16_t)offset + (uint16_t)len <= 128u;
}

static inline uint8_t at32_ds2413_data(uint8_t value)
{
	return (uint8_t)((value & 0x03u) | 0xFCu);
}

#endif /* AT32F421_IOCTL_CHECK_H */
