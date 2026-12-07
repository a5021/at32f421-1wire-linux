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
#include <linux/slab.h>
#include <linux/sysfs.h>
#include <linux/timekeeping.h>
#include <linux/uaccess.h>

#include "at32f421_regs.h"
#include "at32f421_ioctl.h"

#define AT32_MAP_RETRIES        5
#define AT32_I2C_RETRIES        3
#define AT32_MAP_CACHE_MS_DEF   100
#define AT32_PULLUP_MAX_MS      10000
#define FAULT_UNLOCK_KEY        0xA5u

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

static unsigned int scratch_cache_ms = 1000;
module_param(scratch_cache_ms, uint, 0644);
MODULE_PARM_DESC(scratch_cache_ms,
		 "scratchpad bank cache lifetime in milliseconds (0 = always read)");

static int at32_i2c_read(struct at32f421 *d, u8 reg, u8 *buf, int len)
{
	int ret;

	if (len < 0)
		return -EINVAL;
	if (!len)
		return 0;

	mutex_lock(&d->io_lock);
	ret = i2c_master_send(d->client, &reg, 1);
	if (ret == 1) {
		/* Give the bridge a moment to finish the STOP handling before
		 * the new START; this removes the rare BUSERR seen when many
		 * readers run at 400 kHz. */
		usleep_range(settle_us, settle_us + 5);
		ret = i2c_master_recv(d->client, buf, len);
	}
	mutex_unlock(&d->io_lock);

	if (ret < 0)
		return ret;
	return (ret == len) ? 0 : -EIO;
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
		if (!bad && map[REG_MAGIC] == 0x5Au &&
		    map[REG_VERSION] >= AT32_MAP_VERSION) {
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

static u16 at32_crc16_plain(const u8 *data, size_t len)
{
	u16 crc = 0xFFFF;
	size_t i;
	int b;

	for (i = 0; i < len; i++) {
		crc ^= (u16)((u16)data[i] << 8);
		for (b = 0; b < 8; b++)
			crc = (crc & 0x8000) ? (u16)((crc << 1) ^ 0x1021)
					     : (u16)(crc << 1);
	}
	return crc;
}

static u8 at32_crc8_ds18b20(const u8 *data, size_t len)
{
	u8 crc = 0;
	size_t i;
	int b;

	for (i = 0; i < len; i++) {
		crc ^= data[i];
		for (b = 0; b < 8; b++)
			crc = (crc & 1) ? (u8)((crc >> 1) ^ 0x8C) : (u8)(crc >> 1);
	}
	return crc;
}

static void at32_scratch_invalidate(struct at32f421 *d)
{
	d->scratch_valid_cache = false;
}

static int at32_read_scratch_locked(struct at32f421 *d)
{
	u8 bank = AT32_BANK_SCRATCH;
	u8 buf[AT32_SCRATCH_BANK_TOTAL];
	u16 crc, stored;
	int ret = 0, attempt, off;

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

		stored = buf[AT32_SCRATCH_BANK_CRC_L] |
			 ((u16)buf[AT32_SCRATCH_BANK_CRC_H] << 8);
		crc = at32_crc16_plain(buf, AT32_SCRATCH_BANK_SIZE);
		if (crc == stored) {
			memcpy(d->scratch, buf, AT32_SCRATCH_BANK_SIZE);
			d->scratch_valid =
				buf[AT32_SCRATCH_BANK_VALID_L] |
				((u16)buf[AT32_SCRATCH_BANK_VALID_H] << 8);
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

	if (tx_len > REG_RAW_TX_MAX || rx_len > REG_RAW_RX_MAX)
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
		if (raw.tx_len > REG_RAW_TX_MAX || raw.rx_len > REG_RAW_RX_MAX)
			return -EINVAL;
		pullup = (raw.pullup_ms > AT32_PULLUP_MAX_MS)
			 ? AT32_PULLUP_MAX_MS : raw.pullup_ms;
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
		if (req.block >= 16)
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
		if ((win.offset & 7u) || win.offset >= 128u ||
		    win.len == 0u || win.len > 32u ||
		    win.offset + win.len > 128u)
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
		if (req.block >= 16)
			return -EINVAL;
		return at32_eeprom_write(d, &req);
	case AT32_IOC_DS2413_READ: {
		u8 tx[2] = { 0xCCu, 0xF5u };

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

		if (copy_from_user(&val, (void __user *)arg, 1))
			return -EFAULT;
		data = (u8)((val & 0x03u) | 0xFCu);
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

/* Single bridge instance.  misc_open() calls ->open() before it stores the
 * miscdevice in file->private_data, so ->open() uses this global. */
static struct at32f421 *g_at32;

static int at32_open(struct inode *inode, struct file *file)
{
	struct at32f421 *d = READ_ONCE(g_at32);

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

		if (raw == (s16)0x8000)
			len += sysfs_emit_at(buf, len, "temp%u=invalid\n", i + 1);
		else
			len += sysfs_emit_at(buf, len, "temp%u=%ld\n", i + 1,
					     (long)raw * 1000 / 16);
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
			bool crc_ok = at32_crc8_ds18b20(sp, 8) == sp[8];

			len += scnprintf(out + len, PAGE_SIZE - len,
				"%d %02x-%02x%02x%02x%02x%02x%02x%02x "
				"th=%d tl=%d cfg=0x%02x res=%u crc=%s\n",
				ds, rom[0], rom[1], rom[2], rom[3], rom[4],
				rom[5], rom[6], rom[7],
				(s8)sp[2], (s8)sp[3], sp[4],
				9 + ((sp[4] >> 5) & 3), crc_ok ? "ok" : "bad");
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


static ssize_t rescan_store(struct device *dev, struct device_attribute *attr,
			    const char *buf, size_t count)
{
	struct at32f421 *d = dev_get_drvdata(dev);
	u8 cmd = CMD_RESCAN;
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

static const u8 *at32_ds18b20_rom(struct at32f421 *d, int channel)
{
	int ds = 0;

	for (int i = 0; i < AT32_DEV_MAX; i++) {
		const u8 *rom = &d->map[REG_ROMS + 8 * i];

		if (rom[0] != AT32_FAMILY_DS18B20)
			continue;
		if (ds == channel)
			return rom;
		ds++;
	}
	return NULL;
}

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

		if (raw == (s16)0x8000) {
			ret = -ENODATA;
			break;
		}
		*val = (long)raw * 1000 / 16;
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
		*val = (long)(s8)d->scratch[channel * AT32_SCRATCH_STRIDE +
					   (attr == hwmon_temp_max ? 2 : 3)] *
		       1000;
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
	rom = at32_ds18b20_rom(d, channel);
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
	&dev_attr_devices.attr,
	&dev_attr_temps.attr,
	&dev_attr_scratchpads.attr,
	&dev_attr_health.attr,
	&dev_attr_pio.attr,
	&dev_attr_speed.attr,
	&dev_attr_rtc.attr,
	&dev_attr_selected.attr,
	&dev_attr_rescan.attr,
	&dev_attr_reset.attr,
	&dev_attr_clear.attr,
	&dev_attr_fault.attr,
	NULL,
};
ATTRIBUTE_GROUPS(at32);

/* ------------------------------------------------------------------ */
/* probe / remove                                                      */
/* ------------------------------------------------------------------ */

static void at32_rtc_sync(struct at32f421 *d)
{
	u32 now = (u32)ktime_get_real_seconds();
	u32 rtc = (u32)d->map[REG_RTC_UNIX] |
		  ((u32)d->map[REG_RTC_UNIX + 1u] << 8) |
		  ((u32)d->map[REG_RTC_UNIX + 2u] << 16) |
		  ((u32)d->map[REG_RTC_UNIX + 3u] << 24);
	u8 raw[4];
	s32 diff;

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

	ret = at32_read_retry(d, 0, hdr, sizeof(hdr));
	if (ret) {
		dev_err(&client->dev, "bridge header read failed: %d\n", ret);
		goto err_free;
	}
	if (hdr[0] != 0x5Au || hdr[1] < AT32_MAP_VERSION) {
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

	sysfs_bin_attr_init(&d->mailbox_attr);
	d->mailbox_attr.attr.name = "mailbox";
	d->mailbox_attr.attr.mode = 0444;
	d->mailbox_attr.size = REG_RAW_MB_SIZE;
	d->mailbox_attr.read = at32_mailbox_read;
	ret = sysfs_create_bin_file(&client->dev.kobj, &d->mailbox_attr);
	if (ret) {
		dev_err(&client->dev, "sysfs mailbox attr failed: %d\n", ret);
		goto err_remove_bin;
	}

	ret = sysfs_create_groups(&client->dev.kobj, at32_groups);
	if (ret) {
		dev_err(&client->dev, "sysfs group failed: %d\n", ret);
		goto err_remove_mailbox;
	}

	d->misc.minor = MISC_DYNAMIC_MINOR;
	d->misc.name = "at32f421_raw";
	d->misc.fops = &at32_fops;
	d->misc.parent = &client->dev;
	ret = misc_register(&d->misc);
	if (ret) {
		dev_err(&client->dev, "misc register failed: %d\n", ret);
		goto err_remove_group;
	}

#if IS_ENABLED(CONFIG_HWMON)
	d->hwmon = hwmon_device_register_with_info(&client->dev, "at32f421",
						   d, &at32_hwmon_chip, NULL);
	if (IS_ERR(d->hwmon)) {
		ret = PTR_ERR(d->hwmon);
		d->hwmon = NULL;
		dev_err(&client->dev, "hwmon register failed: %d\n", ret);
		misc_deregister(&d->misc);
		goto err_remove_group;
	}
#endif

	WRITE_ONCE(g_at32, d);
	dev_info(&client->dev, "AT32F421 bridge ready (map v%u, %u devices)\n",
		 d->map[REG_VERSION], d->map[REG_DEVICES]);
	return 0;

err_remove_group:
	sysfs_remove_groups(&client->dev.kobj, at32_groups);
err_remove_mailbox:
	sysfs_remove_bin_file(&client->dev.kobj, &d->mailbox_attr);
err_remove_bin:
	sysfs_remove_bin_file(&client->dev.kobj, &d->raw_attr);
err_free:
	kref_put(&d->ref, at32_free);
	return ret;
}

static void at32_remove(struct i2c_client *client)
{
	struct at32f421 *d = i2c_get_clientdata(client);

	if (!d)
		return;
	WRITE_ONCE(d->dead, true);
#if IS_ENABLED(CONFIG_HWMON)
	if (d->hwmon) {
		hwmon_device_unregister(d->hwmon);
		d->hwmon = NULL;
	}
#endif
	WRITE_ONCE(g_at32, NULL);
	misc_deregister(&d->misc);
	sysfs_remove_groups(&client->dev.kobj, at32_groups);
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
MODULE_VERSION("0.10.29");
MODULE_LICENSE("GPL");
