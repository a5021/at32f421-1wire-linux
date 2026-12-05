// SPDX-License-Identifier: GPL-2.0
/*
 * AT32F421 1-Wire-to-I2C bridge: Linux w1 bus master.
 *
 * The bridge keeps its autonomous sensor manager paused while this driver is
 * bound.  All bus access is performed through the raw mailbox (bank 1), which
 * lets the standard w1 slave drivers (w1_therm, w1_ds2431, w1_ds2413) work.
 */

#include <linux/delay.h>
#include <linux/i2c.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/slab.h>
#include <linux/sysfs.h>
#include <linux/w1.h>

#include "at32f421_regs.h"

#define AT32_RAW_TIMEOUT_MS     10000
#define AT32_MAP_RETRIES        5
#define AT32_I2C_RETRIES        3

struct at32f421 {
	struct i2c_client *client;
	struct mutex lock;
	struct w1_bus_master master;
	struct bin_attribute raw_attr;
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
	u8 tmp[1 + REG_RAW_RX_MAX];
	int ret;

	if (len < 0 || len > REG_RAW_RX_MAX)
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

static int at32_read_map(struct at32f421 *d)
{
	u8 map[AT32_MAP_SIZE];
	u16 crc;
	int ret;

	for (int attempt = 0; attempt < AT32_MAP_RETRIES; attempt++) {
		ret = at32_read_retry(d, 0, map, sizeof(map));
		if (ret)
			return ret;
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

static int at32_write_cmd(struct at32f421 *d, u8 cmd)
{
	return at32_write_retry(d, REG_CMD, &cmd, 1);
}

static int at32_pause_manager(struct at32f421 *d)
{
	int ret = at32_write_cmd(d, CMD_PAUSE);

	if (ret)
		return ret;
	/* The bridge only services its manager between I2C frames; leave long
	 * quiet windows so the current cycle can reach its idle state. */
	for (int i = 0; i < 25; i++) {
		u8 mgr;

		msleep(200);
		if (!at32_read_retry(d, REG_MGR, &mgr, 1) && (mgr & 0x80u))
			return 0;
	}
	return -ETIMEDOUT;
}

static int at32_raw_xfer(struct at32f421 *d, u8 ctrl, const u8 *tx,
			 u8 tx_len, u8 *rx, u8 rx_len, u16 pullup_ms,
			 u8 *flags_out)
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

	mutex_lock(&d->lock);

	ret = at32_write_retry(d, REG_BANK, &bank, 1);
	if (ret)
		goto out_unlock;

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

	/* Do not poll the mailbox while the bridge is working: its I2C slave
	 * only runs the 1-Wire state machine between frames, so a stream of
	 * status reads starves the operation.  Sleep for a conservative fixed
	 * window, then inspect the result once. */
	if (ctrl & MB_CTRL_SEARCH)
		wait_ms = 2000;
	else if (ctrl & (MB_CTRL_PULLUP_ONLY | MB_CTRL_STRONG))
		wait_ms = pullup_ms + 100;
	else
		wait_ms = 50;
	msleep(wait_ms);

	ret = at32_read_retry(d, REG_RAW_FLAGS, &flags, 1);
	if (ret)
		goto out_bank;
	if (!(flags & MB_FLAG_DONE)) {
		/* A search can take longer on a large bus.  Give it a few more
		 * quiet seconds, but do not poll between the sleeps. */
		if (!(ctrl & MB_CTRL_SEARCH)) {
			ret = -ETIMEDOUT;
			goto out_bank;
		}
		for (i = 0; i < 8; i++) {
			msleep(1000);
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
	if (flags & MB_FLAG_BUSY) {
		ret = -ETIMEDOUT;
		goto out_bank;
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

	ret = (status == OW_OK) ? 0 : -EIO;

out_bank:
	bank = 0;
	(void)at32_write_retry(d, REG_BANK, &bank, 1);
out_unlock:
	mutex_unlock(&d->lock);
	return ret;
}

static int at32_raw_search(struct at32f421 *d)
{
	return at32_raw_xfer(d, MB_CTRL_SEARCH, NULL, 0, NULL, 0, 0, NULL);
}

static u8 at32_reset_bus(void *data)
{
	struct at32f421 *d = data;
	u8 flags = 0;

	if (at32_raw_xfer(d, MB_CTRL_RESET_ONLY, NULL, 0, NULL, 0, 0, &flags))
		return (u8)-1;

	return (flags & MB_FLAG_PRESENCE) ? 0 : 1;
}

static void at32_write_byte(void *data, u8 byte)
{
	struct at32f421 *d = data;

	(void)at32_raw_xfer(d, MB_CTRL_NO_RESET, &byte, 1, NULL, 0, 0, NULL);
}

static u8 at32_read_byte(void *data)
{
	struct at32f421 *d = data;
	u8 byte = 0xFF;

	if (at32_raw_xfer(d, MB_CTRL_NO_RESET, NULL, 0, &byte, 1, 0, NULL))
		return 0xFF;
	return byte;
}

static u8 at32_touch_bit(void *data, u8 bit)
{
	struct at32f421 *d = data;
	u8 tx = bit ? 1u : 0u;
	u8 rx = 1u;

	if (at32_raw_xfer(d, MB_CTRL_TOUCH, &tx, 1, &rx, 1, 0, NULL))
		return 1u;
	return rx ? 1u : 0u;
}

static void at32_write_block(void *data, const u8 *buf, int count)
{
	struct at32f421 *d = data;
	int done = 0;

	while (done < count) {
		int n = min_t(int, count - done, REG_RAW_TX_MAX);

		if (at32_raw_xfer(d, MB_CTRL_NO_RESET, buf + done, (u8)n,
				  NULL, 0, 0, NULL))
			return;
		done += n;
	}
}

static u8 at32_read_block(void *data, u8 *buf, int count)
{
	struct at32f421 *d = data;
	int done = 0;

	while (done < count) {
		int n = min_t(int, count - done, REG_RAW_RX_MAX);

		if (at32_raw_xfer(d, MB_CTRL_NO_RESET, NULL, 0, buf + done,
				  (u8)n, 0, NULL))
			break;
		done += n;
	}
	return (u8)done;
}

static u8 at32_set_pullup(void *data, int duration_ms)
{
	struct at32f421 *d = data;
	u16 ms;

	if (duration_ms <= 0)
		return (u8)-1;
	ms = (u16)min_t(int, duration_ms, 65535);

	if (at32_raw_xfer(d, MB_CTRL_PULLUP_ONLY | MB_CTRL_STRONG, NULL, 0,
			  NULL, 0, ms, NULL))
		return (u8)-1;
	return 0;
}

static void at32_search(void *data, struct w1_master *master, u8 search_type,
			w1_slave_found_callback cb)
{
	struct at32f421 *d = data;
	u8 count;
	int ret;

	dev_info(&d->client->dev, "w1 search type=%u\n", search_type);
	ret = at32_raw_search(d);
	if (ret) {
		dev_warn(&d->client->dev, "raw search failed: %d\n", ret);
		return;
	}
	ret = at32_read_map(d);
	if (ret) {
		dev_warn(&d->client->dev, "map read after search failed: %d\n", ret);
		return;
	}

	count = d->map[REG_DEVICES];
	if (count > AT32_DEV_MAX)
		count = AT32_DEV_MAX;
	dev_info(&d->client->dev, "search found %u device(s)\n", count);

	for (u8 i = 0; i < count; i++) {
		const u8 *rom = &d->map[REG_ROMS + 8u * i];
		u64 id = 0;

		if (rom[0] == 0xFFu)
			continue;
		for (int b = 0; b < 8; b++)
			id |= (u64)rom[b] << (8 * b);
		dev_info(&d->client->dev, "slave %u: %016llx\n", i, id);
		cb(master, id);
	}
}

/* ------------------------------------------------------------------ */
/* sysfs                                                               */
/* ------------------------------------------------------------------ */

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

static ssize_t paused_show(struct device *dev, struct device_attribute *attr,
			   char *buf)
{
	struct at32f421 *d = dev_get_drvdata(dev);
	u8 mgr;

	if (at32_read_retry(d, REG_MGR, &mgr, 1))
		return -EIO;
	return sysfs_emit(buf, "%u\n", (mgr & 0x80u) ? 1u : 0u);
}
static DEVICE_ATTR_RO(paused);

static ssize_t health_show(struct device *dev, struct device_attribute *attr,
			   char *buf)
{
	struct at32f421 *d = dev_get_drvdata(dev);
	u8 health, err_bus;

	if (at32_read_retry(d, REG_HEALTH, &health, 1) ||
	    at32_read_retry(d, REG_ERR_BUS, &err_bus, 1))
		return -EIO;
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
	int ret = at32_raw_search(d);

	return ret ? ret : count;
}
static DEVICE_ATTR_WO(rescan);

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
	&dev_attr_paused.attr,
	&dev_attr_health.attr,
	&dev_attr_speed.attr,
	&dev_attr_rtc.attr,
	&dev_attr_rescan.attr,
	NULL,
};
ATTRIBUTE_GROUPS(at32);

/* ------------------------------------------------------------------ */
/* probe / remove                                                      */
/* ------------------------------------------------------------------ */

static int at32_probe(struct i2c_client *client)
{
	struct at32f421 *d;
	int ret;

	if (!i2c_check_functionality(client->adapter, I2C_FUNC_I2C))
		return -EOPNOTSUPP;

	d = devm_kzalloc(&client->dev, sizeof(*d), GFP_KERNEL);
	if (!d)
		return -ENOMEM;

	d->client = client;
	mutex_init(&d->lock);
	i2c_set_clientdata(client, d);

	ret = at32_read_map(d);
	if (ret) {
		dev_err(&client->dev, "bridge map read failed: %d\n", ret);
		return ret;
	}
	if (d->map[REG_MAGIC] != 0x5Au || d->map[REG_VERSION] < AT32_MAP_VERSION) {
		dev_err(&client->dev, "not an AT32F421 bridge (magic=0x%02x version=%u)\n",
			d->map[REG_MAGIC], d->map[REG_VERSION]);
		return -ENODEV;
	}

	ret = at32_pause_manager(d);
	if (ret) {
		dev_err(&client->dev, "could not pause bridge manager: %d\n", ret);
		return ret;
	}

	sysfs_bin_attr_init(&d->raw_attr);
	d->raw_attr.attr.name = "raw";
	d->raw_attr.attr.mode = 0444;
	d->raw_attr.size = AT32_MAP_SIZE;
	d->raw_attr.read = at32_raw_read;
	ret = sysfs_create_bin_file(&client->dev.kobj, &d->raw_attr);
	if (ret)
		return ret;

	ret = sysfs_create_groups(&client->dev.kobj, at32_groups);
	if (ret)
		goto err_remove_bin;

	d->master.data = d;
	d->master.reset_bus = at32_reset_bus;
	d->master.write_byte = at32_write_byte;
	d->master.read_byte = at32_read_byte;
	d->master.write_block = at32_write_block;
	d->master.read_block = at32_read_block;
	d->master.touch_bit = at32_touch_bit;
	d->master.set_pullup = at32_set_pullup;
	d->master.search = at32_search;
	d->master.dev_id = "at32f421";

	ret = w1_add_master_device(&d->master);
	if (ret) {
		dev_err(&client->dev, "w1_add_master_device failed: %d\n", ret);
		goto err_remove_group;
	}

	dev_info(&client->dev, "AT32F421 1-Wire bridge ready (map v%u)\n",
		 d->map[REG_VERSION]);
	return 0;

err_remove_group:
	sysfs_remove_group(&client->dev.kobj, &at32_group);
err_remove_bin:
	sysfs_remove_bin_file(&client->dev.kobj, &d->raw_attr);
	return ret;
}

static void at32_remove(struct i2c_client *client)
{
	struct at32f421 *d = i2c_get_clientdata(client);

	w1_remove_master_device(&d->master);
	sysfs_remove_groups(&client->dev.kobj, at32_groups);
	sysfs_remove_bin_file(&client->dev.kobj, &d->raw_attr);
	/* The raw path leaves the timer/DMA configured for the last primitive.
	 * A software reset returns the bridge to its autonomous manager; simply
	 * resuming it can leave the first pass stalled. */
	if (at32_write_cmd(d, CMD_SYSTEM_RESET))
		dev_warn(&client->dev, "bridge reset command failed\n");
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
MODULE_DESCRIPTION("AT32F421 1-Wire-to-I2C bridge w1 master");
MODULE_LICENSE("GPL");
MODULE_SOFTDEP("pre: wire");
