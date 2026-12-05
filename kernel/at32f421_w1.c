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
#include <linux/i2c.h>
#include <linux/kernel.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/slab.h>
#include <linux/sysfs.h>
#include <linux/uaccess.h>

#include "at32f421_regs.h"
#include "at32f421_ioctl.h"

#define AT32_MAP_RETRIES        5
#define AT32_I2C_RETRIES        3
#define AT32_RAW_WAIT_MS        250

struct at32f421 {
	struct i2c_client *client;
	struct mutex lock;
	struct bin_attribute raw_attr;
	struct miscdevice misc;
	u8 map[AT32_MAP_SIZE];
};

static int at32_i2c_read(struct at32f421 *d, u8 reg, u8 *buf, int len)
{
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
			.len = (u16)len,
			.buf = buf,
		},
	};
	int ret;

	ret = i2c_transfer(d->client->adapter, msgs, 2);
	if (ret < 0)
		return ret;
	return (ret == 2) ? 0 : -EIO;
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
	ret = i2c_master_send(d->client, tmp, len + 1);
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
		for (int off = 0; off < AT32_MAP_SIZE; off += 32) {
			ret = at32_read_retry(d, (u8)off, &map[off], 32);
			if (ret)
				return ret;
		}
		if (map[REG_MAGIC] != 0x5Au)
			return -ENODEV;
		if (map[REG_VERSION] < AT32_MAP_VERSION)
			return -EPROTO;
		crc = at32_crc16_ccitt(map, sizeof(map));
		if ((map[REG_MAP_CRC_L] == (u8)(crc & 0xFFu)) &&
		    (map[REG_MAP_CRC_H] == (u8)(crc >> 8))) {
			memcpy(d->map, map, sizeof(map));
			return 0;
		}
		usleep_range(1000, 2000);
	}
	return -EAGAIN;
}

static int at32_read_map(struct at32f421 *d)
{
	int ret;

	if (mutex_lock_interruptible(&d->lock))
		return -ERESTARTSYS;
	ret = at32_read_map_locked(d);
	mutex_unlock(&d->lock);
	return ret;
}

/* ------------------------------------------------------------------ */
/* raw mailbox and DS2431/DS2413 helpers                               */
/* ------------------------------------------------------------------ */

static int at32_raw_xfer_locked(struct at32f421 *d, u8 ctrl, const u8 *tx,
				u8 tx_len, u8 *rx, u8 rx_len, u16 pullup_ms,
				u8 *flags_out, u8 *status_out)
{
	u8 bank = 1;
	u8 hdr[4];
	u8 start = (u8)(ctrl | MB_CTRL_START);
	u8 flags = 0;
	u8 status = OW_BUS_ERROR;
	unsigned int wait_ms;
	int ret;
	int i;

	if (tx_len > REG_RAW_TX_MAX || rx_len > REG_RAW_RX_MAX)
		return -EINVAL;

	ret = at32_write_retry(d, REG_BANK, &bank, 1);
	if (ret)
		goto out;

	hdr[0] = tx_len;
	hdr[1] = rx_len;
	hdr[2] = (u8)(pullup_ms & 0xFFu);
	hdr[3] = (u8)(pullup_ms >> 8);
	ret = at32_write_retry(d, REG_RAW_TX_LEN, hdr, sizeof(hdr));
	if (ret)
		goto out_bank;

	if (tx_len) {
		ret = at32_write_retry(d, REG_RAW_TX, tx, tx_len);
		if (ret)
			goto out_bank;
	}

	ret = at32_write_retry(d, REG_RAW_CTRL, &start, 1);
	if (ret)
		goto out_bank;

	if (ctrl & MB_CTRL_SEARCH)
		wait_ms = 2000;
	else if (ctrl & (MB_CTRL_PULLUP_ONLY | MB_CTRL_STRONG))
		wait_ms = pullup_ms + AT32_RAW_WAIT_MS;
	else
		wait_ms = AT32_RAW_WAIT_MS;
	msleep(wait_ms);

	bank = 1;
	ret = at32_write_retry(d, REG_BANK, &bank, 1);
	if (ret)
		goto out_bank;
	ret = at32_read_retry(d, REG_RAW_FLAGS, &flags, 1);
	if (ret)
		goto out_bank;
	if (!(flags & MB_FLAG_DONE)) {
		if (!(ctrl & MB_CTRL_SEARCH)) {
			ret = -ETIMEDOUT;
			goto out_bank;
		}
		for (i = 0; i < 8; i++) {
			msleep(1000);
			bank = 1;
			ret = at32_write_retry(d, REG_BANK, &bank, 1);
			if (ret)
				goto out_bank;
			ret = at32_read_retry(d, REG_RAW_FLAGS, &flags, 1);
			if (ret)
				goto out_bank;
			if (flags & MB_FLAG_DONE)
				break;
		}
		if (!(flags & MB_FLAG_DONE)) {
			ret = -ETIMEDOUT;
			goto out_bank;
		}
	}

	ret = at32_read_retry(d, REG_RAW_STATUS, &status, 1);
	if (ret)
		goto out_bank;
	if (rx_len) {
		ret = at32_read_retry(d, REG_RAW_RX, rx, rx_len);
		if (ret)
			goto out_bank;
	}
	if (flags_out)
		*flags_out = flags;
	if (status_out)
		*status_out = status;
	ret = (status == OW_OK) ? 0 : -EIO;

out_bank:
	bank = 0;
	(void)at32_write_retry(d, REG_BANK, &bank, 1);
out:
	return ret;
}

static int at32_wait_paused(struct at32f421 *d)
{
	/* The bridge only dispatches the latched command and reaches MGR_WAIT
	 * between I2C frames; leave long quiet windows. */
	for (int i = 0; i < 4; i++) {
		u8 mgr;

		msleep(2000);
		if (!at32_read_retry(d, REG_MGR, &mgr, 1) && (mgr & 0x80u))
			return 0;
	}
	return -ETIMEDOUT;
}

static int at32_session_begin(struct at32f421 *d)
{
	u8 pause = CMD_PAUSE;
	u8 reset = CMD_SYSTEM_RESET;
	int ret;

	if (mutex_lock_interruptible(&d->lock))
		return -ERESTARTSYS;
	ret = at32_write_retry(d, REG_CMD, &pause, 1);
	if (!ret)
		ret = at32_wait_paused(d);
	if (ret) {
		/* A previous host transaction or a starved slave can leave the
		 * manager unreachable.  Reset the bridge and try the pause once
		 * more before giving up. */
		(void)at32_write_retry(d, REG_CMD, &reset, 1);
		msleep(1000);
		ret = at32_write_retry(d, REG_CMD, &pause, 1);
		if (!ret)
			ret = at32_wait_paused(d);
	}
	if (ret)
		mutex_unlock(&d->lock);
	return ret;
}

static void at32_session_end(struct at32f421 *d)
{
	u8 cmd = CMD_SYSTEM_RESET;

	(void)at32_write_retry(d, REG_CMD, &cmd, 1);
	msleep(2000);
	mutex_unlock(&d->lock);
}

static int at32_find_rom(struct at32f421 *d, u8 family, u8 *rom)
{
	u8 count = d->map[REG_DEVICES];

	if (count > AT32_DEV_MAX)
		count = AT32_DEV_MAX;
	for (u8 i = 0; i < count; i++) {
		const u8 *r = &d->map[REG_ROMS + 8u * i];

		if (r[0] == family) {
			memcpy(rom, r, 8);
			return 0;
		}
	}
	return -ENODEV;
}

static int at32_ds2431_read_locked(struct at32f421 *d, const u8 *rom,
				   u8 block, u8 *data)
{
	u8 tx[4];
	u16 addr = (u16)(block * 8u);

	(void)rom;
	/* The bus carries a single DS2431.  Skip ROM avoids the bridge's raw
	 * Match ROM path, which is unreliable on this hardware; the DS18B20s
	 * ignore the DS2431 commands. */
	tx[0] = 0xCCu;
	tx[1] = 0xF0u;                  /* Read Memory */
	tx[2] = (u8)(addr & 0xFFu);
	tx[3] = (u8)(addr >> 8);
	return at32_raw_xfer_locked(d, MB_CTRL_START, tx, sizeof(tx), data, 8,
				    0, NULL, NULL);
}


static int at32_ds2413_read_locked(struct at32f421 *d, const u8 *rom, u8 *val)
{
	u8 tx[2];

	(void)rom;
	/* Single DS2413: Skip ROM. */
	tx[0] = 0xCCu;
	tx[1] = 0xF5u;                  /* PIO Access Read */
	return at32_raw_xfer_locked(d, MB_CTRL_START, tx, sizeof(tx), val, 1,
				    0, NULL, NULL);
}

static int at32_ds2413_write_locked(struct at32f421 *d, const u8 *rom, u8 val)
{
	u8 tx[4];
	u8 ack = 0;
	u8 data = (u8)((val & 0x03u) | 0xFCu);
	int ret;

	(void)rom;
	tx[0] = 0xCCu;
	tx[1] = 0x5Au;                  /* PIO Access Write */
	tx[2] = data;
	tx[3] = (u8)~data;
	ret = at32_raw_xfer_locked(d, MB_CTRL_START, tx, sizeof(tx), &ack, 1,
				   0, NULL, NULL);
	if (ret)
		return ret;
	return (ack == 0xAAu) ? 0 : -EIO;
}

static int at32_eeprom_write(struct at32f421 *d,
			     const struct at32_ds2431_req *req)
{
	u8 tx[9];
	u8 bank = 1;
	u8 cmd = CMD_EEPROM_WRITE;
	u8 state;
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
	{
		u8 check = 0xFF;

		(void)at32_read_retry(d, REG_BANK, &check, 1);
		dev_dbg(&d->client->dev, "eeprom write: bank=%u tx_ret=%d\n",
			 check, ret);
	}
	if (!ret)
		ret = at32_write_retry(d, REG_CMD, &cmd, 1);
	if (ret) {
		mutex_unlock(&d->lock);
		return ret;
	}
	{
		u8 check = 0xFF;

		(void)at32_read_retry(d, REG_CMD, &check, 1);
		dev_dbg(&d->client->dev, "eeprom write: cmd after write=0x%02x\n",
			 check);
	}

	/* Wait until the slave has copied the staged block (0x40), then the
	 * manager runs the DS2431 write/verify/copy state machine. */
	for (int i = 0; i < 20; i++) {
		msleep(100);
		if (at32_read_retry(d, REG_CMD, &state, 1))
			continue;
		if (state == 0x40u)
			break;
		if (state == 0x80u) {
			mutex_unlock(&d->lock);
			return 0;
		}
		if (state == 0x81u) {
			mutex_unlock(&d->lock);
			return -EIO;
		}
	}
	mutex_unlock(&d->lock);

	for (int i = 0; i < 100; i++) {
		msleep(100);
		if (at32_read_retry(d, REG_CMD, &state, 1))
			continue;
		if (state == 0x80u)
			return 0;
		if (state == 0x81u)
			return -EIO;
	}
	return -ETIMEDOUT;
}

static long at32_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct at32f421 *d = container_of(file->private_data, struct at32f421,
					  misc);
	struct at32_ds2431_req req;
	u8 rom[8];
	u8 val;
	int ret;

	switch (cmd) {
	case AT32_IOC_RAW_XFER: {
		struct at32_raw_req raw;

		if (copy_from_user(&raw, (void __user *)arg, sizeof(raw)))
			return -EFAULT;
		if (raw.tx_len > REG_RAW_TX_MAX || raw.rx_len > REG_RAW_RX_MAX)
			return -EINVAL;
		ret = at32_session_begin(d);
		if (ret)
			return ret;
		ret = at32_raw_xfer_locked(d, raw.ctrl, raw.tx, raw.tx_len,
					   raw.rx, raw.rx_len, raw.pullup_ms,
					   &raw.flags, &raw.status);
		at32_session_end(d);
		if (copy_to_user((void __user *)arg, &raw, sizeof(raw)))
			return -EFAULT;
		return ret;
	}
	case AT32_IOC_DS2431_READ:
		if (copy_from_user(&req, (void __user *)arg, sizeof(req)))
			return -EFAULT;
		if (req.block >= 16)
			return -EINVAL;
		ret = at32_session_begin(d);
		if (ret)
			return ret;
		ret = at32_read_map_locked(d);
		if (!ret)
			ret = at32_find_rom(d, AT32_FAMILY_DS2431, rom);
		if (ret) {
			at32_session_end(d);
			return ret;
		}
		ret = at32_ds2431_read_locked(d, rom, req.block, req.data);
		at32_session_end(d);
		if (ret)
			return ret;
		return copy_to_user((void __user *)arg, &req, sizeof(req)) ?
			-EFAULT : 0;
	case AT32_IOC_DS2431_WRITE:
		if (copy_from_user(&req, (void __user *)arg, sizeof(req)))
			return -EFAULT;
		if (req.block >= 16)
			return -EINVAL;
		return at32_eeprom_write(d, &req);
	case AT32_IOC_DS2413_READ:
		ret = at32_session_begin(d);
		if (ret)
			return ret;
		ret = at32_read_map_locked(d);
		if (!ret)
			ret = at32_find_rom(d, AT32_FAMILY_DS2413, rom);
		if (ret) {
			at32_session_end(d);
			return ret;
		}
		ret = at32_ds2413_read_locked(d, rom, &val);
		at32_session_end(d);
		if (ret)
			return ret;
		return copy_to_user((void __user *)arg, &val, 1) ? -EFAULT : 0;
	case AT32_IOC_DS2413_WRITE:
		if (copy_from_user(&val, (void __user *)arg, 1))
			return -EFAULT;
		ret = at32_session_begin(d);
		if (ret)
			return ret;
		ret = at32_read_map_locked(d);
		if (!ret)
			ret = at32_find_rom(d, AT32_FAMILY_DS2413, rom);
		if (ret) {
			at32_session_end(d);
			return ret;
		}
		ret = at32_ds2413_write_locked(d, rom, val);
		at32_session_end(d);
		return ret;
	default:
		return -ENOTTY;
	}
}

static const struct file_operations at32_fops = {
	.owner = THIS_MODULE,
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
	size_t len = 0;
	u8 count;

	if (at32_read_map(d))
		return -EIO;
	count = d->map[REG_DS18B20];
	if (count > AT32_DEV_MAX)
		count = AT32_DEV_MAX;
	for (u8 i = 0; i < count; i++) {
		s16 raw = (s16)(d->map[REG_TEMP + 2 * i] |
				(d->map[REG_TEMP + 2 * i + 1] << 8));

		if (raw == (s16)0x8000)
			len += sysfs_emit_at(buf, len, "temp%u=invalid\n", i + 1);
		else
			len += sysfs_emit_at(buf, len, "temp%u=%ld\n", i + 1,
					     (long)raw * 1000 / 16);
	}
	return len;
}
static DEVICE_ATTR_RO(temps);

static ssize_t version_show(struct device *dev, struct device_attribute *attr,
			    char *buf)
{
	struct at32f421 *d = dev_get_drvdata(dev);

	if (at32_read_map(d))
		return -EIO;
	return sysfs_emit(buf, "%u\n", d->map[REG_VERSION]);
}
static DEVICE_ATTR_RO(version);

static ssize_t devices_show(struct device *dev, struct device_attribute *attr,
			    char *buf)
{
	struct at32f421 *d = dev_get_drvdata(dev);

	if (at32_read_map(d))
		return -EIO;
	return sysfs_emit(buf, "devices=%u ds18b20=%u\n",
			  d->map[REG_DEVICES], d->map[REG_DS18B20]);
}
static DEVICE_ATTR_RO(devices);

static ssize_t health_show(struct device *dev, struct device_attribute *attr,
			   char *buf)
{
	struct at32f421 *d = dev_get_drvdata(dev);
	u8 health, err_bus;

	if (at32_read_map(d))
		return -EIO;
	health = d->map[REG_HEALTH];
	err_bus = d->map[REG_ERR_BUS];
	return sysfs_emit(buf, "health=0x%02x err_bus=%u\n", health, err_bus);
}
static DEVICE_ATTR_RO(health);

static ssize_t speed_show(struct device *dev, struct device_attribute *attr,
			  char *buf)
{
	struct at32f421 *d = dev_get_drvdata(dev);
	u8 speed;

	if (at32_read_retry(d, REG_SPEED, &speed, 1))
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
	ret = at32_write_retry(d, REG_SPEED, &speed, 1);
	return ret ? ret : count;
}
static DEVICE_ATTR_RW(speed);

static ssize_t rtc_show(struct device *dev, struct device_attribute *attr,
			char *buf)
{
	struct at32f421 *d = dev_get_drvdata(dev);
	u8 raw[4];
	u32 value;

	if (at32_read_retry(d, 0x53, raw, sizeof(raw)))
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
	ret = at32_write_retry(d, 0x53, raw, sizeof(raw));
	return ret ? ret : count;
}
static DEVICE_ATTR_RW(rtc);

static ssize_t rescan_store(struct device *dev, struct device_attribute *attr,
			    const char *buf, size_t count)
{
	struct at32f421 *d = dev_get_drvdata(dev);
	u8 cmd = CMD_RESCAN;
	int ret = at32_write_retry(d, REG_CMD, &cmd, 1);

	return ret ? ret : count;
}
static DEVICE_ATTR_WO(rescan);

static ssize_t reset_store(struct device *dev, struct device_attribute *attr,
			   const char *buf, size_t count)
{
	struct at32f421 *d = dev_get_drvdata(dev);
	u8 cmd = CMD_SYSTEM_RESET;
	int ret = at32_write_retry(d, REG_CMD, &cmd, 1);

	msleep(1000);
	return ret ? ret : count;
}
static DEVICE_ATTR_WO(reset);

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
	ret = at32_read_map(d);
	if (ret)
		return ret;
	memcpy(buf, &d->map[off], count);
	return count;
}

static struct attribute *at32_attrs[] = {
	&dev_attr_version.attr,
	&dev_attr_devices.attr,
	&dev_attr_temps.attr,
	&dev_attr_health.attr,
	&dev_attr_speed.attr,
	&dev_attr_rtc.attr,
	&dev_attr_rescan.attr,
	&dev_attr_reset.attr,
	NULL,
};
ATTRIBUTE_GROUPS(at32);

/* ------------------------------------------------------------------ */
/* probe / remove                                                      */
/* ------------------------------------------------------------------ */

static int at32_probe(struct i2c_client *client)
{
	struct at32f421 *d;
	u8 hdr[2];
	int ret;

	if (!i2c_check_functionality(client->adapter, I2C_FUNC_I2C))
		return -EOPNOTSUPP;

	d = devm_kzalloc(&client->dev, sizeof(*d), GFP_KERNEL);
	if (!d)
		return -ENOMEM;

	d->client = client;
	mutex_init(&d->lock);
	i2c_set_clientdata(client, d);

	ret = at32_read_retry(d, 0, hdr, sizeof(hdr));
	if (ret) {
		dev_err(&client->dev, "bridge header read failed: %d\n", ret);
		return ret;
	}
	if (hdr[0] != 0x5Au || hdr[1] < AT32_MAP_VERSION) {
		dev_err(&client->dev, "not an AT32F421 bridge (magic=0x%02x version=%u)\n",
			hdr[0], hdr[1]);
		return -ENODEV;
	}

	ret = at32_read_map(d);
	if (ret) {
		dev_err(&client->dev, "bridge map read failed: %d\n", ret);
		return ret;
	}

	sysfs_bin_attr_init(&d->raw_attr);
	d->raw_attr.attr.name = "raw";
	d->raw_attr.attr.mode = 0444;
	d->raw_attr.size = AT32_MAP_SIZE;
	d->raw_attr.read = at32_raw_read;
	ret = sysfs_create_bin_file(&client->dev.kobj, &d->raw_attr);
	if (ret) {
		dev_err(&client->dev, "sysfs raw attr failed: %d\n", ret);
		return ret;
	}

	ret = sysfs_create_groups(&client->dev.kobj, at32_groups);
	if (ret) {
		dev_err(&client->dev, "sysfs group failed: %d\n", ret);
		goto err_remove_bin;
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

	dev_info(&client->dev, "AT32F421 bridge ready (map v%u, %u devices)\n",
		 d->map[REG_VERSION], d->map[REG_DEVICES]);
	return 0;

err_remove_group:
	sysfs_remove_groups(&client->dev.kobj, at32_groups);
err_remove_bin:
	sysfs_remove_bin_file(&client->dev.kobj, &d->raw_attr);
	return ret;
}

static void at32_remove(struct i2c_client *client)
{
	struct at32f421 *d = i2c_get_clientdata(client);

	misc_deregister(&d->misc);
	sysfs_remove_groups(&client->dev.kobj, at32_groups);
	sysfs_remove_bin_file(&client->dev.kobj, &d->raw_attr);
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
MODULE_LICENSE("GPL");
