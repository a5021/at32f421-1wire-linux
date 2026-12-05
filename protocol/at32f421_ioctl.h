/* SPDX-License-Identifier: MIT */
/*
 * Userspace ABI for raw AT32F421 1-Wire transactions and the DS2431/DS2413
 * helpers.  The driver exposes /dev/at32f421_raw.
 */
#ifndef AT32F421_IOCTL_H
#define AT32F421_IOCTL_H

#include <linux/ioctl.h>
#include <linux/types.h>

struct at32_raw_req {
	__u8 ctrl;          /* MB_CTRL_* bits, START is added by the driver */
	__u8 tx_len;        /* 0..25 */
	__u8 rx_len;        /* 0..32 */
	__u16 pullup_ms;    /* strong pull-up duration */
	__u8 tx[25];
	__u8 rx[32];
	__u8 flags;         /* MB_FLAG_* result */
	__u8 status;        /* ow_status_t result */
};

struct at32_ds2431_req {
	__u8 block;         /* 0..15, 8-byte EEPROM block */
	__u8 data[8];
};

#define AT32_IOC_MAGIC          'W'
#define AT32_IOC_RAW_XFER       _IOWR(AT32_IOC_MAGIC, 1, struct at32_raw_req)
#define AT32_IOC_DS2431_READ    _IOWR(AT32_IOC_MAGIC, 2, struct at32_ds2431_req)
#define AT32_IOC_DS2431_WRITE   _IOW(AT32_IOC_MAGIC, 3, struct at32_ds2431_req)
#define AT32_IOC_DS2413_READ    _IOR(AT32_IOC_MAGIC, 4, __u8)
#define AT32_IOC_DS2413_WRITE   _IOW(AT32_IOC_MAGIC, 5, __u8)

#endif /* AT32F421_IOCTL_H */
