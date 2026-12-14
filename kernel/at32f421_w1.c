// SPDX-License-Identifier: GPL-2.0
/*
 * AT32F421 1-Wire-to-I2C bridge: Linux i2c client and sysfs.
 *
 * The bridge's autonomous manager keeps the published register map fresh.
 * This driver exposes that map through a small sysfs ABI (including a
 * temperatures summary); 1wirefs turns the same map into a per-device
 * filesystem.
 * The raw-transaction w1 master remains available in the firmware protocol
 * for future work, but is intentionally not bound here: parasite-powered
 * DS18B20 scratchpad reads are marginal on this bus without a conversion.
 */

#include <linux/delay.h>
#include <linux/fs.h>
#include <linux/hwmon.h>
#include <linux/i2c.h>
#include <linux/jiffies.h>
#include <linux/kernel.h>
#include <linux/kref.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/property.h>
#include <linux/idr.h>
#include <linux/xarray.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/sysfs.h>
#include <linux/timekeeping.h>
#include <linux/uaccess.h>
#include <linux/kconfig.h>
#if IS_ENABLED(CONFIG_W1)
#include <linux/w1.h>
#endif

#include "at32f421_regs.h"
#include "at32f421_ioctl.h"
#include "at32f421_ioctl_check.h"
#include "at32f421_decode.h"

#define AT32_MAP_RETRIES        5
#define AT32_I2C_RETRIES        3
#define AT32_MAP_CACHE_MS_DEF   100
#define FAULT_UNLOCK_KEY        0xA5u
#define AT32_LEGACY_CAPS        (AT32_CAP_RAW_MAILBOX | AT32_CAP_STRONG_PULLUP | \
				 AT32_CAP_PARASITE | AT32_CAP_SCRATCHPAD_BANK | \
				 AT32_CAP_RTC | AT32_CAP_EEPROM_WRITE | \
				 AT32_CAP_PIO | AT32_CAP_SEARCH | AT32_CAP_TOUCH | \
				 AT32_CAP_400K | AT32_CAP_FAULT_INJECT)

struct at32f421 {
	struct kref ref;
	atomic_t active;
	wait_queue_head_t drain;
	bool dead;
	struct i2c_client *client;
	struct mutex lock;
	/* Serialises the pointer-write + read pair.  The Rockchip i2c driver
	 * uses its combined write/read mode when both messages are submitted in
	 * one transfer; that mode corrupts the last bits at high speed, so the
	 * driver uses two ordinary transfers and must keep them atomic here. */
	struct mutex io_lock;
	bool split_xfer;
	bool mailbox_created;
	unsigned int post_stop_us;
	int raw_id;
	struct at32_info info;
	bool info_valid;
	u32 caps;
	u8 dev_max;
	bool w1_mode;
	u16 w1_pullup_ms;
#if IS_ENABLED(CONFIG_W1)
	struct w1_bus_master w1_bus;
#endif
	struct bin_attribute raw_attr;
	struct bin_attribute mailbox_attr;
	struct miscdevice misc;
	u8 map[AT32_MAP_SIZE];
	unsigned long map_ts;
	bool map_valid;
	u8 scratch[AT32_SCRATCH_BANK_SIZE];
	u16 scratch_valid;
	unsigned long scratch_ts;
	bool scratch_valid_cache;
	char labels[AT32_DEV_MAX][24];
#if IS_ENABLED(CONFIG_HWMON)
	struct device *hwmon;
#endif
};

static unsigned int map_cache_ms = AT32_MAP_CACHE_MS_DEF;
module_param(map_cache_ms, uint, 0644);
MODULE_PARM_DESC(map_cache_ms,
		 "bridge map cache lifetime in milliseconds (0 = always read)");

static unsigned int settle_us = 5;
module_param(settle_us, uint, 0644);
MODULE_PARM_DESC(settle_us,
		 "delay between the register pointer write and the read, us");

static int split_xfer = -1;
module_param(split_xfer, int, 0644);
MODULE_PARM_DESC(split_xfer,
		 "use separate write/read transfers: -1 auto, 0 combined, 1 split");

static unsigned int scratch_cache_ms = 1000;
module_param(scratch_cache_ms, uint, 0644);
MODULE_PARM_DESC(scratch_cache_ms,
		 "scratchpad bank cache lifetime in milliseconds (0 = always read)");

static bool at32_has_cap(struct at32f421 *d, u32 cap)
{
	return (d->caps & cap) == cap;
}

static bool w1_master;
module_param(w1_master, bool, 0444);
MODULE_PARM_DESC(w1_master,
		 "register a mainline w1 bus master and pause the snapshot manager");

static int at32_i2c_read(struct at32f421 *d, u8 reg, u8 *buf, int len)
{
	int ret;

	if (len < 0)
		return -EINVAL;
	if (!len)
		return 0;

	mutex_lock(&d->io_lock);
	if (d->split_xfer) {
		ret = i2c_master_send(d->client, &reg, 1);
		if (ret == 1) {
			/* Some controllers (the RK3x I2C block at 400 kHz) corrupt
			 * the tail of a combined write/read, so use two transfers
			 * and leave the bridge time to finish STOP handling. */
			if (d->post_stop_us)
				usleep_range(d->post_stop_us,
					     d->post_stop_us + 5);
			ret = i2c_master_recv(d->client, buf, len);
		}
		if (ret >= 0 && ret != len)
			ret = -EIO;
	} else {
		struct i2c_msg msgs[2] = {
			{
				.addr = d->client->addr,
				.flags = 0,
				.len = 1,
				.buf = &reg,
			},
			{
				.addr = d->client->addr,
				.flags = I2C_M_RD,
				.len = len,
				.buf = buf,
			},
		};

		ret = i2c_transfer(d->client->adapter, msgs, 2);
		if (ret == 2)
			ret = 0;
		else if (ret >= 0)
			ret = -EIO;
	}
	mutex_unlock(&d->io_lock);

	return ret;
}

static int at32_i2c_write(struct at32f421 *d, u8 reg, const u8 *buf, int len)
{
	u8 tmp[1 + 32];
	int ret;

	if (len < 0 || len > 32)
		return -EINVAL;
	tmp[0] = reg;
	if (len)
		memcpy(&tmp[1], buf, len);
	mutex_lock(&d->io_lock);
	ret = i2c_master_send(d->client, tmp, len + 1);
	mutex_unlock(&d->io_lock);
	if (ret < 0)
		return ret;
	return (ret == len + 1) ? 0 : -EIO;
}

static int at32_read_retry(struct at32f421 *d, u8 reg, u8 *buf, int len)
{
	int ret = -EIO;

	for (int i = 0; i < AT32_I2C_RETRIES; i++) {
		ret = at32_i2c_read(d, reg, buf, len);
		if (!ret)
			return 0;
		usleep_range(1000, 2000);
	}
	return ret;
}

static int at32_write_retry(struct at32f421 *d, u8 reg, const u8 *buf, int len)
{
	int ret = -EIO;

	for (int i = 0; i < AT32_I2C_RETRIES; i++) {
		ret = at32_i2c_write(d, reg, buf, len);
		if (!ret)
			return 0;
		usleep_range(1000, 2000);
	}
	return ret;
}

static int at32_read_map_locked(struct at32f421 *d)
{
	u8 map[AT32_MAP_SIZE];
	u16 crc;
	int ret;

	for (int attempt = 0; attempt < AT32_MAP_RETRIES; attempt++) {
		bool bad = false;

		for (int off = 0; off < AT32_MAP_SIZE; off += 32) {
			ret = at32_read_retry(d, (u8)off, &map[off], 32);
			if (ret) {
				bad = true;
				break;
			}
		}
		if (!bad && map[REG_MAGIC] == REG_MAGIC_VALUE &&
		    at32_map_version_compatible(map[REG_VERSION])) {
			crc = at32_crc16_ccitt(map, sizeof(map));
			if ((map[REG_MAP_CRC_L] == (u8)(crc & 0xFFu)) &&
			    (map[REG_MAP_CRC_H] == (u8)(crc >> 8))) {
				memcpy(d->map, map, sizeof(map));
				return 0;
			}
		}
		/* A transient bus error or a torn read is retried; magic and
		 * version mismatches are not terminal by themselves. */
		usleep_range(2000, 5000);
	}
	return -EAGAIN;
}

static int at32_read_map_cached_locked(struct at32f421 *d)
{
	int ret;

	if (d->map_valid && map_cache_ms &&
	    time_before(jiffies, d->map_ts + msecs_to_jiffies(map_cache_ms)))
		return 0;
	ret = at32_read_map_locked(d);
	if (ret)
		return ret;
	d->map_valid = true;
	d->map_ts = jiffies;
	return 0;
}

static int at32_read_map(struct at32f421 *d)
{
	int ret;

	if (mutex_lock_interruptible(&d->lock))
		return -ERESTARTSYS;
	ret = at32_read_map_cached_locked(d);
	mutex_unlock(&d->lock);
	return ret;
}

static void at32_scratch_invalidate(struct at32f421 *d)
{
	d->scratch_valid_cache = false;
}

static int at32_read_scratch_locked(struct at32f421 *d)
{
	u8 bank = AT32_BANK_SCRATCH;
	u8 buf[AT32_SCRATCH_BANK_TOTAL];
	int ret = 0, attempt, off;

	if (!at32_has_cap(d, AT32_CAP_SCRATCHPAD_BANK))
		return -EOPNOTSUPP;
	if (d->scratch_valid_cache && scratch_cache_ms &&
	    time_before(jiffies,
			d->scratch_ts + msecs_to_jiffies(scratch_cache_ms)))
		return 0;

	for (attempt = 0; attempt < 3; attempt++) {
		bank = AT32_BANK_SCRATCH;
		ret = at32_write_retry(d, REG_BANK, &bank, 1);
		if (ret)
			break;
		for (off = 0; off < (int)sizeof(buf); off += 32) {
			int len = min_t(int, 32, (int)sizeof(buf) - off);

			ret = at32_read_retry(d, (u8)off, &buf[off], len);
			if (ret)
				break;
		}
		bank = AT32_BANK_MAP;
		(void)at32_write_retry(d, REG_BANK, &bank, 1);
		if (ret)
			break;

		if (at32_scratch_bank_crc_ok(buf)) {
			memcpy(d->scratch, buf, AT32_SCRATCH_BANK_SIZE);
			d->scratch_valid = at32_scratch_bank_valid(buf);
			d->scratch_ts = jiffies;
			d->scratch_valid_cache = true;
			return 0;
		}
		ret = -EAGAIN;
	}
	return ret ? ret : -EAGAIN;
}

/* Copy a consistent slice of the last validated snapshot.  The copy happens
 * under d->lock so a concurrent refresh cannot tear it. */
static int at32_map_snapshot(struct at32f421 *d, size_t off, u8 *buf,
			     size_t len)
{
	int ret;

	if (off + len > AT32_MAP_SIZE)
		return -EINVAL;
	if (mutex_lock_interruptible(&d->lock))
		return -ERESTARTSYS;
	ret = at32_read_map_cached_locked(d);
	if (!ret)
		memcpy(buf, &d->map[off], len);
	mutex_unlock(&d->lock);
	return ret;
}

static void at32_map_invalidate(struct at32f421 *d)
{
	d->map_valid = false;
}

/* ------------------------------------------------------------------ */
/* raw mailbox and DS2431/DS2413 helpers                               */
/* ------------------------------------------------------------------ */

static int at32_raw_run(struct at32f421 *d, u8 ctrl, const u8 *tx,
			u8 tx_len, u8 *rx, u8 rx_len, u16 pullup_ms,
			unsigned int timeout_ms, u8 *flags_out, u8 *status_out)
{
	u8 bank = 1;
	u8 hdr[4];
	u8 start = (u8)(ctrl | MB_CTRL_START);
	u8 flags = 0;
	u8 status = OW_BUS_ERROR;
	unsigned long deadline;
	int ret;

	if (!at32_has_cap(d, AT32_CAP_RAW_MAILBOX))
		return -EOPNOTSUPP;
	if (!at32_raw_len_ok(tx_len, rx_len))
		return -EINVAL;

	if (mutex_lock_interruptible(&d->lock))
		return -ERESTARTSYS;
	ret = at32_write_retry(d, REG_BANK, &bank, 1);
	if (!ret) {
		hdr[0] = tx_len;
		hdr[1] = rx_len;
		hdr[2] = (u8)(pullup_ms & 0xFFu);
		hdr[3] = (u8)(pullup_ms >> 8);
		ret = at32_write_retry(d, REG_RAW_TX_LEN, hdr, sizeof(hdr));
	}
	if (!ret && tx_len)
		ret = at32_write_retry(d, REG_RAW_TX, tx, tx_len);
	if (!ret)
		ret = at32_write_retry(d, REG_RAW_CTRL, &start, 1);
	bank = 0;
	(void)at32_write_retry(d, REG_BANK, &bank, 1);
	mutex_unlock(&d->lock);
	if (ret)
		return ret;

	deadline = jiffies + msecs_to_jiffies(timeout_ms);
	for (;;) {
		if (d->w1_mode)
			usleep_range(1000, 2000);
		else
			msleep(20);

		if (mutex_lock_interruptible(&d->lock))
			return -ERESTARTSYS;
		bank = 1;
		if (at32_write_retry(d, REG_BANK, &bank, 1)) {
			ret = -EIO;
		} else {
			ret = at32_read_retry(d, REG_RAW_FLAGS, &flags, 1);
			if (!ret && (flags & MB_FLAG_DONE)) {
				ret = at32_read_retry(d, REG_RAW_STATUS,
						      &status, 1);
				if (!ret && rx_len)
					ret = at32_read_retry(d, REG_RAW_RX,
							      rx, rx_len);
			}
		}
		bank = 0;
		(void)at32_write_retry(d, REG_BANK, &bank, 1);
		mutex_unlock(&d->lock);

		if (ret)
			return ret;
		if (flags & MB_FLAG_DONE)
			break;
		if (time_after(jiffies, deadline))
			return -ETIMEDOUT;
	}

	if (flags_out)
		*flags_out = flags;
	if (status_out)
		*status_out = status;
	return (status == OW_OK) ? 0 : -EIO;
}

static int at32_cmd_wait(struct at32f421 *d, unsigned int timeout_ms);

static int at32_eeprom_write(struct at32f421 *d,
			     const struct at32_ds2431_req *req)
{
	u8 tx[9];
	u8 bank = 1;
	u8 cmd = CMD_EEPROM_WRITE;
	int ret;

	if (!at32_has_cap(d, AT32_CAP_EEPROM_WRITE))
		return -EOPNOTSUPP;
	memcpy(tx, req->data, 8);
	tx[8] = req->block;

	if (mutex_lock_interruptible(&d->lock))
		return -ERESTARTSYS;
	ret = at32_write_retry(d, REG_BANK, &bank, 1);
	if (!ret)
		ret = at32_write_retry(d, REG_RAW_TX, tx, sizeof(tx));
	bank = 0;
	(void)at32_write_retry(d, REG_BANK, &bank, 1);
	if (!ret)
		ret = at32_write_retry(d, REG_CMD, &cmd, 1);
	mutex_unlock(&d->lock);
	if (ret)
		return ret;

	return at32_cmd_wait(d, 20000);
}

/* Wait for a manager command.  The bridge only dispatches a command between
 * I2C frames and only starts it at its inter-cycle wait, so hammering REG_CMD
 * actually delays it: leave an initial quiet window and then poll slowly. */
static int at32_cmd_wait(struct at32f421 *d, unsigned int timeout_ms)
{
	unsigned long deadline = jiffies + msecs_to_jiffies(timeout_ms);
	u8 state = 0;
	int ret;

	msleep(300);
	for (;;) {
		/* REG_CMD is inside the bank-1 mailbox window; take d->lock so
		 * a concurrent raw transaction cannot switch banks under us. */
		if (mutex_lock_interruptible(&d->lock))
			return -ERESTARTSYS;
		ret = at32_read_retry(d, REG_CMD, &state, 1);
		mutex_unlock(&d->lock);
		if (ret)
			return -EIO;
		if (state == 0x80u)
			return 0;
		if (state == 0x81u)
			return -EIO;
		if (time_after(jiffies, deadline))
			return -ETIMEDOUT;
		msleep(200);
	}
}

static long at32_ioctl_do(struct at32f421 *d, unsigned int cmd,
			  unsigned long arg)
{
	struct at32_ds2431_req req;
	u8 val;
	int ret;

	switch (cmd) {
	case AT32_IOC_RAW_XFER: {
		struct at32_raw_req raw;
		u16 pullup;

		if (copy_from_user(&raw, (void __user *)arg, sizeof(raw)))
			return -EFAULT;
		if (!at32_raw_len_ok(raw.tx_len, raw.rx_len))
			return -EINVAL;
		pullup = at32_pullup_clamp(raw.pullup_ms);
		ret = at32_raw_run(d, raw.ctrl, raw.tx, raw.tx_len,
				   raw.rx, raw.rx_len, pullup,
				   (unsigned int)pullup + 5000u,
				   &raw.flags, &raw.status);
		if (copy_to_user((void __user *)arg, &raw, sizeof(raw)))
			return -EFAULT;
		return ret;
	}
	case AT32_IOC_DS2431_READ:
		if (copy_from_user(&req, (void __user *)arg, sizeof(req)))
			return -EFAULT;
		if (!at32_ds2431_block_ok(req.block))
			return -EINVAL;
		{
			u8 tx[4];
			u16 addr = (u16)(req.block * 8u);

			tx[0] = 0xCCu;
			tx[1] = 0xF0u;
			tx[2] = (u8)(addr & 0xFFu);
			tx[3] = (u8)(addr >> 8);
			ret = at32_raw_run(d, MB_CTRL_START, tx, 4, req.data, 8,
					   0, 5000, NULL, NULL);
		}
		if (ret)
			return ret;
		return copy_to_user((void __user *)arg, &req, sizeof(req)) ?
			-EFAULT : 0;
	case AT32_IOC_DS2431_WINDOW: {
		struct at32_ds2431_window win;
		u8 tx[4];

		if (copy_from_user(&win, (void __user *)arg, sizeof(win)))
			return -EFAULT;
		if (!at32_ds2431_window_ok(win.offset, win.len))
			return -EINVAL;
		tx[0] = 0xCCu;
		tx[1] = 0xF0u;
		tx[2] = win.offset;
		tx[3] = 0u;
		ret = at32_raw_run(d, MB_CTRL_START, tx, 4, win.data, win.len,
				   0, 5000, NULL, NULL);
		if (ret)
			return ret;
		return copy_to_user((void __user *)arg, &win, sizeof(win)) ?
			-EFAULT : 0;
	}
	case AT32_IOC_DS2431_WRITE:
		if (copy_from_user(&req, (void __user *)arg, sizeof(req)))
			return -EFAULT;
		if (!at32_ds2431_block_ok(req.block))
			return -EINVAL;
		return at32_eeprom_write(d, &req);
	case AT32_IOC_DS2413_READ: {
		u8 tx[2] = { 0xCCu, 0xF5u };

		if (!at32_has_cap(d, AT32_CAP_PIO))
			return -EOPNOTSUPP;
		ret = at32_raw_run(d, MB_CTRL_START, tx, 2, &val, 1, 0, 5000,
				   NULL, NULL);
		if (ret)
			return ret;
		return copy_to_user((void __user *)arg, &val, 1) ? -EFAULT : 0;
	}
	case AT32_IOC_DS2413_WRITE: {
		u8 tx[4];
		u8 ack = 0;
		u8 data;

		if (!at32_has_cap(d, AT32_CAP_PIO))
			return -EOPNOTSUPP;
		if (copy_from_user(&val, (void __user *)arg, 1))
			return -EFAULT;
		data = at32_ds2413_data(val);
		tx[0] = 0xCCu;
		tx[1] = 0x5Au;
		tx[2] = data;
		tx[3] = (u8)~data;
		ret = at32_raw_run(d, MB_CTRL_START, tx, 4, &ack, 1, 0, 5000,
				   NULL, NULL);
		if (ret)
			return ret;
		return (ack == 0xAAu) ? 0 : -EIO;
	}
	default:
		return -ENOTTY;
	}
}

static void at32_free(struct kref *ref)
{
	struct at32f421 *d = container_of(ref, struct at32f421, ref);

	kfree(d);
}

/* misc_open() calls ->open() before it stores the miscdevice in
 * file->private_data, and newer kernels no longer embed a cdev in
 * struct miscdevice.  Map the allocated minor to the instance so several
 * bridges can coexist without a single global pointer. */
static DEFINE_XARRAY(at32_raw_xa);

static int at32_open(struct inode *inode, struct file *file)
{
	struct at32f421 *d;

	d = xa_load(&at32_raw_xa, iminor(inode));
	if (!d || READ_ONCE(d->dead))
		return -ENODEV;
	kref_get(&d->ref);
	return 0;
}

static int at32_release(struct inode *inode, struct file *file)
{
	struct miscdevice *misc = file->private_data;
	struct at32f421 *d = container_of(misc, struct at32f421, misc);

	kref_put(&d->ref, at32_free);
	return 0;
}

/* Keep the device alive for the duration of an ioctl and let remove() drain
 * in-flight calls before the i2c client goes away. */
static long at32_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct miscdevice *misc = file->private_data;
	struct at32f421 *d = container_of(misc, struct at32f421, misc);
	long ret;

	if (READ_ONCE(d->dead))
		return -ENODEV;
	atomic_inc(&d->active);
	ret = at32_ioctl_do(d, cmd, arg);
	if (atomic_dec_and_test(&d->active))
		wake_up_all(&d->drain);
	return ret;
}

static const struct file_operations at32_fops = {
	.owner = THIS_MODULE,
	.open = at32_open,
	.release = at32_release,
	.unlocked_ioctl = at32_ioctl,
	.compat_ioctl = at32_ioctl,
	.llseek = noop_llseek,
};

/* ------------------------------------------------------------------ */
/* sysfs                                                               */
/* ------------------------------------------------------------------ */

static ssize_t temps_show(struct device *dev, struct device_attribute *attr,
			  char *buf)
{
	struct at32f421 *d = dev_get_drvdata(dev);
	u8 map[AT32_MAP_SIZE];
	size_t len = 0;
	u8 count;

	if (at32_map_snapshot(d, 0, map, sizeof(map)))
		return -EIO;
	count = map[REG_DS18B20];
	if (count > AT32_DEV_MAX)
		count = AT32_DEV_MAX;
	for (u8 i = 0; i < count; i++) {
		s16 raw = (s16)(map[REG_TEMP + 2 * i] |
				(map[REG_TEMP + 2 * i + 1] << 8));
		long mc;

		if (!at32_temp_mc(raw, &mc))
			len += sysfs_emit_at(buf, len, "temp%u=invalid\n", i + 1);
		else
			len += sysfs_emit_at(buf, len, "temp%u=%ld\n", i + 1, mc);
	}
	return len;
}
static DEVICE_ATTR_RO(temps);

static ssize_t scratchpads_show(struct device *dev,
				struct device_attribute *attr, char *buf)
{
	struct at32f421 *d = dev_get_drvdata(dev);
	char *out;
	size_t len = 0;
	int ret, ds = 0;
	u8 count;

	out = kzalloc(PAGE_SIZE, GFP_KERNEL);
	if (!out)
		return -ENOMEM;
	if (mutex_lock_interruptible(&d->lock)) {
		kfree(out);
		return -ERESTARTSYS;
	}
	ret = at32_read_map_cached_locked(d);
	if (!ret)
		ret = at32_read_scratch_locked(d);
	if (ret) {
		mutex_unlock(&d->lock);
		kfree(out);
		return ret;
	}

	count = d->map[REG_DS18B20];
	if (count > AT32_DEV_MAX)
		count = AT32_DEV_MAX;
	for (int i = 0; i < AT32_DEV_MAX && ds < count; i++) {
		const u8 *rom = &d->map[REG_ROMS + 8 * i];

		if (rom[0] != AT32_FAMILY_DS18B20)
			continue;
		if (d->scratch_valid & (1u << ds)) {
			const u8 *sp = &d->scratch[ds * AT32_SCRATCH_STRIDE];
			struct at32_scratch_info info;

			at32_scratch_decode(sp, &info);
			len += scnprintf(out + len, PAGE_SIZE - len,
				"%d %02x-%02x%02x%02x%02x%02x%02x%02x "
				"th=%d tl=%d cfg=0x%02x res=%u crc=%s\n",
				ds, rom[0], rom[1], rom[2], rom[3], rom[4],
				rom[5], rom[6], rom[7],
				info.th, info.tl, info.config,
				(unsigned)info.resolution,
				info.crc_ok ? "ok" : "bad");
		} else {
			len += scnprintf(out + len, PAGE_SIZE - len,
				"%d %02x-%02x%02x%02x%02x%02x%02x%02x not-read\n",
				ds, rom[0], rom[1], rom[2], rom[3], rom[4],
				rom[5], rom[6], rom[7]);
		}
		ds++;
	}
	mutex_unlock(&d->lock);
	memcpy(buf, out, len);
	kfree(out);
	return len;
}
static DEVICE_ATTR_RO(scratchpads);

static ssize_t version_show(struct device *dev, struct device_attribute *attr,
			    char *buf)
{
	struct at32f421 *d = dev_get_drvdata(dev);
	u8 version;

	if (at32_map_snapshot(d, REG_VERSION, &version, 1))
		return -EIO;
	return sysfs_emit(buf, "%u\n", version);
}
static DEVICE_ATTR_RO(version);

static ssize_t devices_show(struct device *dev, struct device_attribute *attr,
			    char *buf)
{
	struct at32f421 *d = dev_get_drvdata(dev);
	u8 info[2];

	if (at32_map_snapshot(d, REG_DEVICES, info, sizeof(info)))
		return -EIO;
	return sysfs_emit(buf, "devices=%u ds18b20=%u\n",
			  info[0], info[1]);
}
static DEVICE_ATTR_RO(devices);

static ssize_t health_show(struct device *dev, struct device_attribute *attr,
			   char *buf)
{
	struct at32f421 *d = dev_get_drvdata(dev);
	u8 info[2];

	if (at32_map_snapshot(d, REG_HEALTH, info, sizeof(info)))
		return -EIO;
	return sysfs_emit(buf, "health=0x%02x err_bus=%u\n", info[0], info[1]);
}
static DEVICE_ATTR_RO(health);

/* DS2413 PIO state sampled by the bridge once per autonomous cycle.  The
 * firmware mirrors it into the last bytes of the raw-mailbox RX window, so
 * this is a short register read with no 1-Wire transaction and no stall. */
static ssize_t pio_show(struct device *dev, struct device_attribute *attr,
			char *buf)
{
	struct at32f421 *d = dev_get_drvdata(dev);
	u8 info[3] = { 0 };
	int ret = -EIO;

	if (!at32_has_cap(d, AT32_CAP_PIO))
		return -EOPNOTSUPP;
	/* The marker is written once per publish and then stays put, so a
	 * single corrupt byte on the bus should not turn into a permanent
	 * "invalid".  Retry a few times before believing it. */
	for (int attempt = 0; attempt < 4; attempt++) {
		u8 bank = 1;

		if (mutex_lock_interruptible(&d->lock))
			return -ERESTARTSYS;
		ret = at32_write_retry(d, REG_BANK, &bank, 1);
		if (!ret)
			ret = at32_read_retry(d,
					      REG_RAW_TX + REG_RAW_TX_MAX - 3u,
					      info, sizeof(info));
		bank = 0;
		(void)at32_write_retry(d, REG_BANK, &bank, 1);
		mutex_unlock(&d->lock);
		if (!ret && info[2] == 0xA5u)
			break;
		usleep_range(1000, 2000);
	}
	if (ret)
		return -EIO;
	if (info[2] != 0xA5u)
		return sysfs_emit(buf, "invalid\n");
	return sysfs_emit(buf, "0x%02x\n", info[1]);
}
static DEVICE_ATTR_RO(pio);

static ssize_t speed_show(struct device *dev, struct device_attribute *attr,
			  char *buf)
{
	struct at32f421 *d = dev_get_drvdata(dev);
	u8 speed;
	int ret;

	if (mutex_lock_interruptible(&d->lock))
		return -ERESTARTSYS;
	ret = at32_read_retry(d, REG_SPEED, &speed, 1);
	mutex_unlock(&d->lock);
	if (ret)
		return -EIO;
	return sysfs_emit(buf, "%u\n", speed ? 400 : 100);
}

static ssize_t speed_store(struct device *dev, struct device_attribute *attr,
			   const char *buf, size_t count)
{
	struct at32f421 *d = dev_get_drvdata(dev);
	u8 speed;
	u32 value;
	int ret;

	ret = kstrtou32(buf, 0, &value);
	if (ret)
		return ret;
	if (value != 100 && value != 400)
		return -EINVAL;
	if (value == 400 && !at32_has_cap(d, AT32_CAP_400K))
		return -EOPNOTSUPP;
	speed = (value == 400) ? 1u : 0u;
	if (mutex_lock_interruptible(&d->lock))
		return -ERESTARTSYS;
	ret = at32_write_retry(d, REG_SPEED, &speed, 1);
	if (!ret)
		at32_map_invalidate(d);
	mutex_unlock(&d->lock);
	return ret ? ret : count;
}
static DEVICE_ATTR_RW(speed);

static ssize_t rtc_show(struct device *dev, struct device_attribute *attr,
			char *buf)
{
	struct at32f421 *d = dev_get_drvdata(dev);
	u8 raw[4];
	u32 value;
	int ret;

	if (!at32_has_cap(d, AT32_CAP_RTC))
		return -EOPNOTSUPP;
	if (mutex_lock_interruptible(&d->lock))
		return -ERESTARTSYS;
	ret = at32_read_retry(d, REG_RTC_UNIX, raw, sizeof(raw));
	mutex_unlock(&d->lock);
	if (ret)
		return -EIO;
	value = (u32)raw[0] | ((u32)raw[1] << 8) |
		((u32)raw[2] << 16) | ((u32)raw[3] << 24);
	return sysfs_emit(buf, "%u\n", value);
}

static ssize_t rtc_store(struct device *dev, struct device_attribute *attr,
			 const char *buf, size_t count)
{
	struct at32f421 *d = dev_get_drvdata(dev);
	u8 raw[4];
	u32 value;
	int ret;

	ret = kstrtou32(buf, 0, &value);
	if (ret)
		return ret;
	if (!at32_has_cap(d, AT32_CAP_RTC))
		return -EOPNOTSUPP;
	raw[0] = (u8)(value & 0xFFu);
	raw[1] = (u8)((value >> 8) & 0xFFu);
	raw[2] = (u8)((value >> 16) & 0xFFu);
	raw[3] = (u8)((value >> 24) & 0xFFu);
	if (mutex_lock_interruptible(&d->lock))
		return -ERESTARTSYS;
	ret = at32_write_retry(d, REG_RTC_UNIX, raw, sizeof(raw));
	if (!ret)
		at32_map_invalidate(d);
	mutex_unlock(&d->lock);
	return ret ? ret : count;
}
static DEVICE_ATTR_RW(rtc);

static ssize_t selected_show(struct device *dev,
			     struct device_attribute *attr, char *buf)
{
	struct at32f421 *d = dev_get_drvdata(dev);
	u8 sel;
	int ret;

	if (mutex_lock_interruptible(&d->lock))
		return -ERESTARTSYS;
	ret = at32_read_retry(d, REG_SELECTED, &sel, 1);
	mutex_unlock(&d->lock);
	if (ret)
		return -EIO;
	return sysfs_emit(buf, "%u\n", sel & 0x0Fu);
}

static ssize_t selected_store(struct device *dev,
			      struct device_attribute *attr, const char *buf,
			      size_t count)
{
	struct at32f421 *d = dev_get_drvdata(dev);
	u32 value;
	u8 sel;
	int ret;

	ret = kstrtou32(buf, 0, &value);
	if (ret)
		return ret;
	if (value > 15u)
		return -EINVAL;
	sel = (u8)value;
	if (mutex_lock_interruptible(&d->lock))
		return -ERESTARTSYS;
	ret = at32_write_retry(d, REG_SELECTED, &sel, 1);
	if (!ret)
		at32_map_invalidate(d);
	mutex_unlock(&d->lock);
	return ret ? ret : count;
}
static DEVICE_ATTR_RW(selected);


static ssize_t mode_show(struct device *dev, struct device_attribute *attr,
			 char *buf)
{
	struct at32f421 *d = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%s\n", d->w1_mode ? "w1" : "snapshot");
}
static DEVICE_ATTR_RO(mode);

static ssize_t bridge_id_show(struct device *dev,
			      struct device_attribute *attr, char *buf)
{
	struct at32f421 *d = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%u\n",
			  d->info_valid ? d->info.bridge_id :
					  AT32_BRIDGE_ID_AT32F421);
}
static DEVICE_ATTR_RO(bridge_id);

static ssize_t fw_version_show(struct device *dev,
			       struct device_attribute *attr, char *buf)
{
	struct at32f421 *d = dev_get_drvdata(dev);

	if (!d->info_valid)
		return sysfs_emit(buf, "0.0.0\n");
	return sysfs_emit(buf, "%u.%u.%u\n", d->info.fw_major,
			  d->info.fw_minor, d->info.fw_patch);
}
static DEVICE_ATTR_RO(fw_version);

static ssize_t caps_show(struct device *dev, struct device_attribute *attr,
			 char *buf)
{
	struct at32f421 *d = dev_get_drvdata(dev);

	return sysfs_emit(buf, "0x%08x\n", d->caps);
}
static DEVICE_ATTR_RO(caps);

static ssize_t dev_max_show(struct device *dev, struct device_attribute *attr,
			    char *buf)
{
	struct at32f421 *d = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%u\n", d->dev_max);
}
static DEVICE_ATTR_RO(dev_max);

static umode_t at32_attr_is_visible(struct kobject *kobj,
				    struct attribute *attr, int n)
{
	struct device *dev = kobj_to_dev(kobj);
	struct at32f421 *d = dev_get_drvdata(dev);

	if (!d)
		return attr->mode;
	if (!strcmp(attr->name, "scratchpads") &&
	    !at32_has_cap(d, AT32_CAP_SCRATCHPAD_BANK))
		return 0;
	if (!strcmp(attr->name, "pio") && !at32_has_cap(d, AT32_CAP_PIO))
		return 0;
	if (!strcmp(attr->name, "fault") &&
	    !at32_has_cap(d, AT32_CAP_FAULT_INJECT))
		return 0;
	if (!strcmp(attr->name, "rtc") && !at32_has_cap(d, AT32_CAP_RTC))
		return 0;
	if (!strcmp(attr->name, "mailbox") &&
	    !at32_has_cap(d, AT32_CAP_RAW_MAILBOX))
		return 0;
	return attr->mode;
}

static ssize_t raw_dev_show(struct device *dev, struct device_attribute *attr,
			    char *buf)
{
	struct at32f421 *d = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%s\n", d->misc.name ? d->misc.name : "");
}
static DEVICE_ATTR_RO(raw_dev);

static ssize_t rescan_store(struct device *dev, struct device_attribute *attr,
			    const char *buf, size_t count)
{
	struct at32f421 *d = dev_get_drvdata(dev);
	u8 cmd = CMD_RESCAN;
	int ret;

	if (!at32_has_cap(d, AT32_CAP_SEARCH))
		return -EOPNOTSUPP;
	if (mutex_lock_interruptible(&d->lock))
		return -ERESTARTSYS;
	ret = at32_write_retry(d, REG_CMD, &cmd, 1);
	if (!ret) {
		at32_map_invalidate(d);
		at32_scratch_invalidate(d);
	}
	mutex_unlock(&d->lock);
	return ret ? ret : count;
}
static DEVICE_ATTR_WO(rescan);

static ssize_t reset_store(struct device *dev, struct device_attribute *attr,
			   const char *buf, size_t count)
{
	struct at32f421 *d = dev_get_drvdata(dev);
	u8 cmd = CMD_SYSTEM_RESET;
	int ret;

	if (mutex_lock_interruptible(&d->lock))
		return -ERESTARTSYS;
	ret = at32_write_retry(d, REG_CMD, &cmd, 1);
	at32_map_invalidate(d);
	at32_scratch_invalidate(d);
	mutex_unlock(&d->lock);
	if (!ret)
		msleep(1000);
	return ret ? ret : count;
}
static DEVICE_ATTR_WO(reset);

static ssize_t clear_store(struct device *dev, struct device_attribute *attr,
			   const char *buf, size_t count)
{
	struct at32f421 *d = dev_get_drvdata(dev);
	u8 cmd = CMD_CLEAR_COUNTERS;
	int ret;

	if (mutex_lock_interruptible(&d->lock))
		return -ERESTARTSYS;
	ret = at32_write_retry(d, REG_CMD, &cmd, 1);
	if (!ret) {
		at32_map_invalidate(d);
		at32_scratch_invalidate(d);
	}
	mutex_unlock(&d->lock);
	return ret ? ret : count;
}
static DEVICE_ATTR_WO(clear);

static ssize_t fault_store(struct device *dev, struct device_attribute *attr,
			   const char *buf, size_t count)
{
	struct at32f421 *d = dev_get_drvdata(dev);
	u32 value;
	u8 key = FAULT_UNLOCK_KEY;
	u8 code;
	int ret;

	ret = kstrtou32(buf, 0, &value);
	if (ret)
		return ret;
	if (value < 1 || value > 10)
		return -EINVAL;
	if (!at32_has_cap(d, AT32_CAP_FAULT_INJECT))
		return -EOPNOTSUPP;
	code = (u8)value;

	if (mutex_lock_interruptible(&d->lock))
		return -ERESTARTSYS;
	ret = at32_write_retry(d, REG_FAULT, &key, 1);
	if (!ret)
		ret = at32_write_retry(d, REG_FAULT, &code, 1);
	at32_map_invalidate(d);
	mutex_unlock(&d->lock);
	return ret ? ret : count;
}
static DEVICE_ATTR_WO(fault);

static ssize_t at32_raw_read(struct file *filp, struct kobject *kobj,
			     const struct bin_attribute *attr, char *buf,
			     loff_t off, size_t count)
{
	struct device *dev = kobj_to_dev(kobj);
	struct at32f421 *d = dev_get_drvdata(dev);
	int ret;

	if (off >= AT32_MAP_SIZE)
		return 0;
	if (off + count > AT32_MAP_SIZE)
		count = AT32_MAP_SIZE - off;
	ret = at32_map_snapshot(d, (size_t)off, buf, count);
	if (ret)
		return ret;
	return count;
}

static ssize_t at32_mailbox_read(struct file *filp, struct kobject *kobj,
				 const struct bin_attribute *attr, char *buf,
				 loff_t off, size_t count)
{
	struct device *dev = kobj_to_dev(kobj);
	struct at32f421 *d = dev_get_drvdata(dev);
	u8 bank = 1;
	int ret;

	if (off >= REG_RAW_MB_SIZE)
		return 0;
	if (off + count > REG_RAW_MB_SIZE)
		count = REG_RAW_MB_SIZE - off;

	if (mutex_lock_interruptible(&d->lock))
		return -ERESTARTSYS;
	ret = at32_write_retry(d, REG_BANK, &bank, 1);
	if (!ret)
		ret = at32_read_retry(d, (u8)(REG_RAW_BASE + off), buf, count);
	bank = 0;
	(void)at32_write_retry(d, REG_BANK, &bank, 1);
	mutex_unlock(&d->lock);
	return ret ? ret : count;
}

#if IS_ENABLED(CONFIG_HWMON)
#define AT32_TEMP_CFG (HWMON_T_INPUT | HWMON_T_LABEL | HWMON_T_MAX | \
		       HWMON_T_MIN | HWMON_T_FAULT)

static const struct hwmon_channel_info *const at32_hwmon_info[] = {
	HWMON_CHANNEL_INFO(temp,
		AT32_TEMP_CFG, AT32_TEMP_CFG, AT32_TEMP_CFG, AT32_TEMP_CFG,
		AT32_TEMP_CFG, AT32_TEMP_CFG, AT32_TEMP_CFG, AT32_TEMP_CFG,
		AT32_TEMP_CFG, AT32_TEMP_CFG, AT32_TEMP_CFG, AT32_TEMP_CFG,
		AT32_TEMP_CFG, AT32_TEMP_CFG, AT32_TEMP_CFG, AT32_TEMP_CFG),
	NULL
};

static int at32_hwmon_read(struct device *dev, enum hwmon_sensor_types type,
			   u32 attr, int channel, long *val)
{
	struct at32f421 *d = dev_get_drvdata(dev);
	int ret;

	if (type != hwmon_temp)
		return -EOPNOTSUPP;
	if (channel < 0 || channel >= AT32_DEV_MAX)
		return -EINVAL;
	if (READ_ONCE(d->dead))
		return -ENODEV;
	if (mutex_lock_interruptible(&d->lock))
		return -ERESTARTSYS;

	ret = at32_read_map_cached_locked(d);
	if (ret)
		goto out;
	if (channel >= d->map[REG_DS18B20]) {
		ret = -ENODEV;
		goto out;
	}

	switch (attr) {
	case hwmon_temp_input: {
		s16 raw = (s16)(d->map[REG_TEMP + 2 * channel] |
				(d->map[REG_TEMP + 2 * channel + 1] << 8));
		long mc;

		if (!at32_temp_mc(raw, &mc)) {
			ret = -ENODATA;
			break;
		}
		*val = mc;
		ret = 0;
		break;
	}
	case hwmon_temp_fault:
		*val = d->map[REG_TEMP_STATUS + channel] != OW_OK;
		ret = 0;
		break;
	case hwmon_temp_max:
	case hwmon_temp_min:
		ret = at32_read_scratch_locked(d);
		if (ret)
			break;
		if (!(d->scratch_valid & (1u << channel))) {
			ret = -ENODATA;
			break;
		}
		{
			struct at32_scratch_info info;

			at32_scratch_decode(&d->scratch[channel *
						AT32_SCRATCH_STRIDE], &info);
			*val = (long)(attr == hwmon_temp_max ? info.th :
							       info.tl) * 1000;
		}
		ret = 0;
		break;
	default:
		ret = -EOPNOTSUPP;
		break;
	}

out:
	mutex_unlock(&d->lock);
	return ret;
}

static int at32_hwmon_read_string(struct device *dev,
				  enum hwmon_sensor_types type, u32 attr,
				  int channel, const char **str)
{
	struct at32f421 *d = dev_get_drvdata(dev);
	const u8 *rom;
	int ret;

	if (type != hwmon_temp || attr != hwmon_temp_label)
		return -EOPNOTSUPP;
	if (channel < 0 || channel >= AT32_DEV_MAX)
		return -EINVAL;
	if (READ_ONCE(d->dead))
		return -ENODEV;
	if (mutex_lock_interruptible(&d->lock))
		return -ERESTARTSYS;

	ret = at32_read_map_cached_locked(d);
	if (ret)
		goto out;
	if (channel >= d->map[REG_DS18B20]) {
		ret = -ENODEV;
		goto out;
	}
	rom = at32_map_ds18b20_rom(d->map, channel);
	if (!rom) {
		ret = -ENODEV;
		goto out;
	}
	snprintf(d->labels[channel], sizeof(d->labels[channel]),
		 "%02x-%02x%02x%02x%02x%02x%02x%02x",
		 rom[0], rom[1], rom[2], rom[3], rom[4], rom[5], rom[6], rom[7]);
	*str = d->labels[channel];
	ret = 0;

out:
	mutex_unlock(&d->lock);
	return ret;
}

static const struct hwmon_ops at32_hwmon_ops = {
	.visible = 0444,
	.read = at32_hwmon_read,
	.read_string = at32_hwmon_read_string,
};

static const struct hwmon_chip_info at32_hwmon_chip = {
	.ops = &at32_hwmon_ops,
	.info = at32_hwmon_info,
};
#endif /* CONFIG_HWMON */

static struct attribute *at32_attrs[] = {
	&dev_attr_version.attr,
	&dev_attr_mode.attr,
	&dev_attr_bridge_id.attr,
	&dev_attr_fw_version.attr,
	&dev_attr_caps.attr,
	&dev_attr_dev_max.attr,
	&dev_attr_devices.attr,
	&dev_attr_temps.attr,
	&dev_attr_scratchpads.attr,
	&dev_attr_health.attr,
	&dev_attr_pio.attr,
	&dev_attr_speed.attr,
	&dev_attr_rtc.attr,
	&dev_attr_selected.attr,
	&dev_attr_raw_dev.attr,
	&dev_attr_rescan.attr,
	&dev_attr_reset.attr,
	&dev_attr_clear.attr,
	&dev_attr_fault.attr,
	NULL,
};
static const struct attribute_group at32_group = {
	.attrs = at32_attrs,
	.is_visible = at32_attr_is_visible,
};
static const struct attribute_group *at32_groups[] = {
	&at32_group,
	NULL,
};

/* ------------------------------------------------------------------ */
/* probe / remove                                                      */
/* ------------------------------------------------------------------ */

static DEFINE_IDA(at32_ida);

static bool at32_adapter_needs_split(struct i2c_client *client)
{
	struct device_node *np;

	if (split_xfer >= 0)
		return split_xfer != 0;
	np = client->adapter->dev.of_node;
	if (np && of_device_is_compatible(np, "rockchip,rk3x-i2c"))
		return true;
	return false;
}

static int at32_wait_paused(struct at32f421 *d, bool paused)
{
	unsigned long deadline = jiffies + msecs_to_jiffies(5000);
	u8 mgr;

	for (;;) {
		int ret;

		if (mutex_lock_interruptible(&d->lock))
			return -ERESTARTSYS;
		ret = at32_read_retry(d, REG_MGR, &mgr, 1);
		mutex_unlock(&d->lock);
		if (ret)
			return ret;
		if (!!(mgr & 0x80u) == paused)
			return 0;
		if (time_after(jiffies, deadline))
			return -ETIMEDOUT;
		msleep(20);
	}
}

static int at32_set_paused(struct at32f421 *d, bool paused)
{
	u8 cmd = paused ? CMD_PAUSE : CMD_RESUME;
	int ret;

	if (mutex_lock_interruptible(&d->lock))
		return -ERESTARTSYS;
	ret = at32_write_retry(d, REG_CMD, &cmd, 1);
	mutex_unlock(&d->lock);
	if (ret)
		return ret;
	return at32_wait_paused(d, paused);
}

#if IS_ENABLED(CONFIG_W1)
static int at32_w1_raw(struct at32f421 *d, u8 ctrl, const u8 *tx, u8 tx_len,
		       u8 *rx, u8 rx_len, u16 pullup_ms,
		       unsigned int timeout_ms, u8 *flags_out)
{
	u8 flags = 0;
	u8 status = OW_BUS_ERROR;
	int ret;

	ret = at32_raw_run(d, ctrl, tx, tx_len, rx, rx_len, pullup_ms,
			   timeout_ms, &flags, &status);
	if (flags_out)
		*flags_out = flags;
	if (ret)
		return ret;
	return (flags & MB_FLAG_ERROR) ? -EIO : 0;
}

static u8 at32_w1_touch_bit_cb(void *data, u8 bit)
{
	struct at32f421 *d = data;
	u8 tx = bit ? 1u : 0u;
	u8 rx = 1u;

	if (at32_w1_raw(d, MB_CTRL_TOUCH, &tx, 1, &rx, 1, 0, 1000,
			NULL))
		return 1u;
	return rx & 1u;
}

static u8 at32_w1_read_bit_cb(void *data)
{
	return at32_w1_touch_bit_cb(data, 1u);
}

static void at32_w1_write_bit_cb(void *data, u8 bit)
{
	(void)at32_w1_touch_bit_cb(data, bit ? 1u : 0u);
}

static u8 at32_w1_reset_bus_cb(void *data)
{
	struct at32f421 *d = data;
	u8 flags = 0;

	if (at32_w1_raw(d, MB_CTRL_RESET_ONLY, NULL, 0, NULL, 0, 0, 1000,
			&flags))
		return 1u;
	return (flags & MB_FLAG_PRESENCE) ? 0u : 1u;
}

static u8 at32_w1_read_byte_cb(void *data)
{
	struct at32f421 *d = data;
	u8 val = 0xFFu;

	(void)at32_w1_raw(d, MB_CTRL_NO_RESET, NULL, 0, &val, 1, 0, 1000,
			  NULL);
	return val;
}

static void at32_w1_write_byte_cb(void *data, u8 byte)
{
	struct at32f421 *d = data;
	u16 ms = d->w1_pullup_ms;
	u8 ctrl = MB_CTRL_NO_RESET;

	if (ms) {
		ctrl |= MB_CTRL_STRONG;
		d->w1_pullup_ms = 0;
	}
	(void)at32_w1_raw(d, ctrl, &byte, 1, NULL, 0, ms,
			  ms ? (unsigned int)ms + 2000u : 1000u, NULL);
}

static u8 at32_w1_read_block_cb(void *data, u8 *buf, int len)
{
	struct at32f421 *d = data;

	if (len <= 0)
		return 0;
	if (len > REG_RAW_RX_MAX)
		len = REG_RAW_RX_MAX;
	if (at32_w1_raw(d, MB_CTRL_NO_RESET, NULL, 0, buf, (u8)len, 0, 1000,
			NULL))
		return 0;
	return (u8)len;
}

static void at32_w1_write_block_cb(void *data, const u8 *buf, int len)
{
	struct at32f421 *d = data;
	int off = 0;

	while (off < len) {
		int chunk = min_t(int, REG_RAW_TX_MAX, len - off);
		bool last = (off + chunk) >= len;
		u16 ms = last ? d->w1_pullup_ms : 0;
		u8 ctrl = MB_CTRL_NO_RESET;

		if (ms) {
			ctrl |= MB_CTRL_STRONG;
			d->w1_pullup_ms = 0;
		}
		if (at32_w1_raw(d, ctrl, buf + off, (u8)chunk, NULL, 0, ms,
				ms ? (unsigned int)ms + 2000u : 1000u, NULL))
			return;
		off += chunk;
	}
}

static u8 at32_w1_triplet_cb(void *data, u8 bdir)
{
	u8 id = at32_w1_touch_bit_cb(data, 1u);
	u8 comp = at32_w1_touch_bit_cb(data, 1u);
	u8 ret;

	if (id && comp)
		return 0x03u;
	if (!id && !comp) {
		ret = bdir ? 0x04u : 0x00u;
	} else {
		bdir = id;
		ret = id ? 0x05u : 0x02u;
	}
	(void)at32_w1_touch_bit_cb(data, bdir);
	return ret;
}

static u8 at32_w1_set_pullup_cb(void *data, int delay)
{
	struct at32f421 *d = data;
	u16 ms;

	if (delay > 0) {
		ms = (u16)min_t(int, delay, AT32_PULLUP_MAX_MS);
		d->w1_pullup_ms = ms;
		return 0;
	}
	if (!d->w1_pullup_ms)
		return 0;
	ms = d->w1_pullup_ms;
	d->w1_pullup_ms = 0;
	if (at32_w1_raw(d, MB_CTRL_PULLUP_ONLY | MB_CTRL_STRONG,
			NULL, 0, NULL, 0, ms, (unsigned int)ms + 2000u, NULL))
		return 0xFFu;
	return 0;
}
#endif /* CONFIG_W1 */

static bool at32_read_info(struct at32f421 *d)
{
	u8 page[REG_INFO_SIZE];
	u8 bank = AT32_BANK_INFO;
	struct at32_info info;
	int ret;

	mutex_lock(&d->lock);
	ret = at32_write_retry(d, REG_BANK, &bank, 1);
	if (!ret)
		ret = at32_read_retry(d, 0, page, sizeof(page));
	bank = AT32_BANK_MAP;
	(void)at32_write_retry(d, REG_BANK, &bank, 1);
	mutex_unlock(&d->lock);
	if (ret || !at32_info_parse(page, &info))
		return false;
	d->info = info;
	d->info_valid = true;
	d->caps = info.caps;
	d->dev_max = info.max_devices ? min_t(u8, info.max_devices, AT32_DEV_MAX) :
				    AT32_DEV_MAX;
	return true;
}

static void at32_rtc_sync(struct at32f421 *d)
{
	u32 now = (u32)ktime_get_real_seconds();
	u32 rtc = (u32)d->map[REG_RTC_UNIX] |
		  ((u32)d->map[REG_RTC_UNIX + 1u] << 8) |
		  ((u32)d->map[REG_RTC_UNIX + 2u] << 16) |
		  ((u32)d->map[REG_RTC_UNIX + 3u] << 24);
	u8 raw[4];
	s32 diff;

	if (!at32_has_cap(d, AT32_CAP_RTC))
		return;
	/* A cold bridge has no RTC battery; keep a battery-backed value if it
	 * is already close to the host clock. */
	if (now < 1600000000u)
		return;
	diff = (s32)(now - rtc);
	if (rtc != 0u && diff > -60 && diff < 60)
		return;

	raw[0] = (u8)(now & 0xFFu);
	raw[1] = (u8)((now >> 8) & 0xFFu);
	raw[2] = (u8)((now >> 16) & 0xFFu);
	raw[3] = (u8)((now >> 24) & 0xFFu);
	if (!at32_write_retry(d, REG_RTC_UNIX, raw, sizeof(raw))) {
		at32_map_invalidate(d);
		dev_info(&d->client->dev, "bridge RTC synced to %u\n", now);
	}
}

static int at32_probe(struct i2c_client *client)
{
	struct at32f421 *d;
	u8 hdr[2];
	int ret;

	if (!i2c_check_functionality(client->adapter, I2C_FUNC_I2C))
		return -EOPNOTSUPP;

	d = kzalloc(sizeof(*d), GFP_KERNEL);
	if (!d)
		return -ENOMEM;
	kref_init(&d->ref);
	atomic_set(&d->active, 0);
	init_waitqueue_head(&d->drain);

	d->client = client;
	mutex_init(&d->lock);
	mutex_init(&d->io_lock);
	i2c_set_clientdata(client, d);

	d->split_xfer = device_property_read_bool(&client->dev,
						 "a5021,split-transfers") ||
			at32_adapter_needs_split(client);
	if (split_xfer > 0)
		d->split_xfer = true;
	d->post_stop_us = settle_us;
	(void)device_property_read_u32(&client->dev, "a5021,post-stop-us",
				       &d->post_stop_us);

	ret = at32_read_retry(d, 0, hdr, sizeof(hdr));
	if (ret) {
		dev_err(&client->dev, "bridge header read failed: %d\n", ret);
		goto err_free;
	}
	if (hdr[0] != REG_MAGIC_VALUE || !at32_map_version_compatible(hdr[1])) {
		dev_err(&client->dev, "not an AT32F421 bridge (magic=0x%02x version=%u)\n",
			hdr[0], hdr[1]);
		ret = -ENODEV;
		goto err_free;
	}

	ret = at32_read_map(d);
	if (ret) {
		dev_err(&client->dev, "bridge map read failed: %d\n", ret);
		goto err_free;
	}
	d->caps = AT32_LEGACY_CAPS;
	d->dev_max = AT32_DEV_MAX;
	if (!at32_read_info(d))
		dev_info(&client->dev,
			 "no bridge info page; using map v%u legacy defaults\n",
			 d->map[REG_VERSION]);
	d->w1_mode = w1_master ||
		     device_property_read_bool(&client->dev, "a5021,w1-master");
	if (d->w1_mode) {
		if (!at32_has_cap(d, AT32_CAP_W1_MASTER)) {
			dev_warn(&client->dev,
				 "w1 master requested but bridge lacks the capability; staying in snapshot mode\n");
			d->w1_mode = false;
		} else if (!IS_ENABLED(CONFIG_W1)) {
			dev_warn(&client->dev,
				 "w1 master requested but kernel has no CONFIG_W1; staying in snapshot mode\n");
			d->w1_mode = false;
		} else {
			ret = at32_set_paused(d, true);
			if (ret) {
				dev_err(&client->dev,
					"failed to pause bridge manager: %d\n",
					ret);
				goto err_free;
			}
		}
	}
	if (!d->w1_mode)
		at32_rtc_sync(d);

	sysfs_bin_attr_init(&d->raw_attr);
	d->raw_attr.attr.name = "raw";
	d->raw_attr.attr.mode = 0444;
	d->raw_attr.size = AT32_MAP_SIZE;
	d->raw_attr.read = at32_raw_read;
	ret = sysfs_create_bin_file(&client->dev.kobj, &d->raw_attr);
	if (ret) {
		dev_err(&client->dev, "sysfs raw attr failed: %d\n", ret);
		goto err_free;
	}

	if (at32_has_cap(d, AT32_CAP_RAW_MAILBOX)) {
		sysfs_bin_attr_init(&d->mailbox_attr);
		d->mailbox_attr.attr.name = "mailbox";
		d->mailbox_attr.attr.mode = 0444;
		d->mailbox_attr.size = REG_RAW_MB_SIZE;
		d->mailbox_attr.read = at32_mailbox_read;
		ret = sysfs_create_bin_file(&client->dev.kobj,
					    &d->mailbox_attr);
		if (ret) {
			dev_err(&client->dev, "sysfs mailbox attr failed: %d\n",
				ret);
			goto err_remove_bin;
		}
		d->mailbox_created = true;
	}

	ret = sysfs_create_groups(&client->dev.kobj, at32_groups);
	if (ret) {
		dev_err(&client->dev, "sysfs group failed: %d\n", ret);
		goto err_remove_mailbox;
	}

	d->raw_id = ida_alloc(&at32_ida, GFP_KERNEL);
	if (d->raw_id < 0) {
		ret = d->raw_id;
		dev_err(&client->dev, "no raw device id: %d\n", ret);
		goto err_remove_group;
	}
	d->misc.minor = MISC_DYNAMIC_MINOR;
	d->misc.name = devm_kasprintf(&client->dev, GFP_KERNEL,
				      "at32f421_raw%d", d->raw_id);
	if (!d->misc.name) {
		ret = -ENOMEM;
		ida_free(&at32_ida, d->raw_id);
		goto err_remove_group;
	}
	d->misc.fops = &at32_fops;
	d->misc.parent = &client->dev;
	ret = misc_register(&d->misc);
	if (ret) {
		dev_err(&client->dev, "misc register failed: %d\n", ret);
		ida_free(&at32_ida, d->raw_id);
		goto err_remove_group;
	}
	{
		void *old = xa_store(&at32_raw_xa, d->misc.minor, d,
				     GFP_KERNEL);

		if (xa_is_err(old)) {
			ret = xa_err(old);
			dev_err(&client->dev, "raw device map failed: %d\n",
				ret);
			misc_deregister(&d->misc);
			ida_free(&at32_ida, d->raw_id);
			goto err_remove_group;
		}
	}

#if IS_ENABLED(CONFIG_HWMON)
	d->hwmon = hwmon_device_register_with_info(&client->dev, "at32f421",
						   d, &at32_hwmon_chip, NULL);
	if (IS_ERR(d->hwmon)) {
		ret = PTR_ERR(d->hwmon);
		d->hwmon = NULL;
		dev_err(&client->dev, "hwmon register failed: %d\n", ret);
		xa_erase(&at32_raw_xa, d->misc.minor);
		misc_deregister(&d->misc);
		ida_free(&at32_ida, d->raw_id);
		goto err_remove_group;
	}
#endif

#if IS_ENABLED(CONFIG_W1)
	if (d->w1_mode) {
		d->w1_bus.data = d;
		d->w1_bus.touch_bit = at32_w1_touch_bit_cb;
		d->w1_bus.read_bit = at32_w1_read_bit_cb;
		d->w1_bus.write_bit = at32_w1_write_bit_cb;
		d->w1_bus.reset_bus = at32_w1_reset_bus_cb;
		d->w1_bus.read_byte = at32_w1_read_byte_cb;
		d->w1_bus.write_byte = at32_w1_write_byte_cb;
		d->w1_bus.read_block = at32_w1_read_block_cb;
		d->w1_bus.write_block = at32_w1_write_block_cb;
		d->w1_bus.triplet = at32_w1_triplet_cb;
		d->w1_bus.set_pullup = at32_w1_set_pullup_cb;
		ret = w1_add_master_device(&d->w1_bus);
		if (ret) {
			dev_err(&client->dev,
				"w1_add_master_device failed: %d\n", ret);
			(void)at32_set_paused(d, false);
			d->w1_mode = false;
			goto err_remove_hwmon;
		}
	}
#endif

	dev_info(&client->dev,
		 "bridge ready (id %u, fw %u.%u.%u, info %s, map v%u, caps 0x%08x, mode %s, %u devices, %s transfers)\n",
		 d->info_valid ? d->info.bridge_id : AT32_BRIDGE_ID_AT32F421,
		 d->info.fw_major, d->info.fw_minor, d->info.fw_patch,
		 d->info_valid ? "v1" : "legacy", d->map[REG_VERSION],
		 d->caps, d->w1_mode ? "w1" : "snapshot", d->map[REG_DEVICES],
		 d->split_xfer ? "split" : "combined");
	return 0;

err_remove_hwmon:
#if IS_ENABLED(CONFIG_HWMON)
	if (d->hwmon) {
		hwmon_device_unregister(d->hwmon);
		d->hwmon = NULL;
	}
#endif
	xa_erase(&at32_raw_xa, d->misc.minor);
	misc_deregister(&d->misc);
	ida_free(&at32_ida, d->raw_id);
err_remove_group:
	sysfs_remove_groups(&client->dev.kobj, at32_groups);
err_remove_mailbox:
	if (d->mailbox_created)
		sysfs_remove_bin_file(&client->dev.kobj, &d->mailbox_attr);
err_remove_bin:
	sysfs_remove_bin_file(&client->dev.kobj, &d->raw_attr);
err_free:
	if (d->w1_mode) {
		(void)at32_set_paused(d, false);
		d->w1_mode = false;
	}
	kref_put(&d->ref, at32_free);
	return ret;
}

static void at32_remove(struct i2c_client *client)
{
	struct at32f421 *d = i2c_get_clientdata(client);

	if (!d)
		return;
	WRITE_ONCE(d->dead, true);
#if IS_ENABLED(CONFIG_W1)
	if (d->w1_mode) {
		w1_remove_master_device(&d->w1_bus);
		d->w1_mode = false;
		(void)at32_set_paused(d, false);
	}
#endif
#if IS_ENABLED(CONFIG_HWMON)
	if (d->hwmon) {
		hwmon_device_unregister(d->hwmon);
		d->hwmon = NULL;
	}
#endif
	xa_erase(&at32_raw_xa, d->misc.minor);
	misc_deregister(&d->misc);
	ida_free(&at32_ida, d->raw_id);
	sysfs_remove_groups(&client->dev.kobj, at32_groups);
	if (d->mailbox_created)
		sysfs_remove_bin_file(&client->dev.kobj, &d->mailbox_attr);
	sysfs_remove_bin_file(&client->dev.kobj, &d->raw_attr);
	i2c_set_clientdata(client, NULL);
	/* Let ioctls that started before the device was marked dead finish
	 * before the i2c client is torn down. */
	if (!wait_event_timeout(d->drain, atomic_read(&d->active) == 0,
				msecs_to_jiffies(30000)))
		dev_warn(&client->dev, "in-flight ioctl drain timed out\n");
	kref_put(&d->ref, at32_free);
}

static const struct i2c_device_id at32_id[] = {
	{ "at32f421_w1", 0 },
	{ }
};
MODULE_DEVICE_TABLE(i2c, at32_id);

static const struct of_device_id at32_of_match[] = {
	{ .compatible = "a5021,1wire-bridge" },
	{ .compatible = "a5021,at32f421-1wire" },
	{ }
};
MODULE_DEVICE_TABLE(of, at32_of_match);

static struct i2c_driver at32_driver = {
	.driver = {
		.name = "at32f421_w1",
		.of_match_table = at32_of_match,
	},
	.probe = at32_probe,
	.remove = at32_remove,
	.id_table = at32_id,
};
module_i2c_driver(at32_driver);

MODULE_AUTHOR("a5021");
MODULE_DESCRIPTION("AT32F421 1-Wire-to-I2C bridge sysfs driver");
MODULE_VERSION("0.11.0");
MODULE_LICENSE("GPL");
