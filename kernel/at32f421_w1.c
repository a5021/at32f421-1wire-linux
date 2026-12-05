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
#include <linux/i2c.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/slab.h>
#include <linux/sysfs.h>

#include "at32f421_regs.h"

#define AT32_MAP_RETRIES        5
#define AT32_I2C_RETRIES        3

struct at32f421 {
	struct i2c_client *client;
	struct mutex lock;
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

static int at32_read_map(struct at32f421 *d)
{
	u8 map[AT32_MAP_SIZE];
	u16 crc;
	int ret;

	mutex_lock(&d->lock);
	for (int attempt = 0; attempt < AT32_MAP_RETRIES; attempt++) {
		for (int off = 0; off < AT32_MAP_SIZE; off += 32) {
			ret = at32_read_retry(d, (u8)off, &map[off], 32);
			if (ret)
				goto out;
		}
		if (map[REG_MAGIC] != 0x5Au) {
			ret = -ENODEV;
			goto out;
		}
		if (map[REG_VERSION] < AT32_MAP_VERSION) {
			ret = -EPROTO;
			goto out;
		}
		crc = at32_crc16_ccitt(map, sizeof(map));
		if ((map[REG_MAP_CRC_L] == (u8)(crc & 0xFFu)) &&
		    (map[REG_MAP_CRC_H] == (u8)(crc >> 8))) {
			memcpy(d->map, map, sizeof(map));
			ret = 0;
			goto out;
		}
		usleep_range(1000, 2000);
	}
	ret = -EAGAIN;
out:
	mutex_unlock(&d->lock);
	return ret;
}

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

	dev_info(&client->dev, "AT32F421 bridge ready (map v%u, %u devices)\n",
		 d->map[REG_VERSION], d->map[REG_DEVICES]);
	return 0;

err_remove_bin:
	sysfs_remove_bin_file(&client->dev.kobj, &d->raw_attr);
	return ret;
}

static void at32_remove(struct i2c_client *client)
{
	struct at32f421 *d = i2c_get_clientdata(client);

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
