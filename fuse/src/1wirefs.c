// SPDX-License-Identifier: MIT
/*
 * 1wirefs - expose AT32F421 1-Wire devices as a mounted filesystem.
 *
 * Primary backend: the standard w1 sysfs tree created by the at32f421_w1
 * kernel module (/sys/bus/w1/devices and /sys/bus/i2c/devices/<bus>-0042).
 * Fallback: direct access to the bridge's published register map over
 * /dev/i2c-N, read-only except for bridge control.
 */

#define FUSE_USE_VERSION 31

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <fuse3/fuse.h>
#include <getopt.h>
#include <linux/i2c-dev.h>
#include <linux/i2c.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#include "at32f421_ioctl.h"
#include "at32f421_regs.h"

#define SYSFS_W1        "/sys/bus/w1/devices"
#define SYSFS_I2C       "/sys/bus/i2c/devices"
#define TEXT_SIZE       4096
#define MAX_DEVICES     AT32_DEV_MAX

struct options {
	int bus;
	int addr;
	char *mount;
	char raw_dev[160];
	bool raw_dev_given;
	bool allow_other;
	bool foreground;
	bool debug;
};

static struct options g_opt = {
	.bus = 3,
	.addr = AT32_I2C_ADDR,
	.mount = (char *)"/run/1wire",
	.raw_dev = "/dev/at32f421_raw",
};

struct at32_map {
	uint8_t data[AT32_MAP_SIZE];
	bool valid;
};

static struct at32_map g_map;
static int g_i2c_fd = -1;
static int g_raw_fd = -1;
/* g_lock serialises fallback i2c writes; g_map_lock protects the map cache,
 * g_eeprom_lock the DS2431 cache, g_fd_lock the lazy raw-fd open.  FUSE runs
 * several worker threads, so every shared pointer/array needs one of these. */
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_map_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_eeprom_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_fd_lock = PTHREAD_MUTEX_INITIALIZER;

/* The DS2431 is 128 bytes and each raw block costs one bridge cycle.  Read it
 * once and serve the whole file from memory; invalidate on a successful
 * write. */
static uint8_t g_eeprom[128];
static bool g_eeprom_valid;

/* ------------------------------------------------------------------ */
/* Small helpers                                                       */
/* ------------------------------------------------------------------ */

static int read_file_bin(const char *path, uint8_t *buf, size_t size, off_t off)
{
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	ssize_t n;

	if (fd < 0)
		return -errno;
	n = pread(fd, buf, size, off);
	close(fd);
	if (n < 0)
		return -errno;
	return (int)n;
}

static int write_file_bin(const char *path, const uint8_t *buf, size_t size,
			  off_t off)
{
	int fd = open(path, O_WRONLY | O_CLOEXEC);
	ssize_t n;

	if (fd < 0)
		return -errno;
	n = pwrite(fd, buf, size, off);
	close(fd);
	if (n < 0)
		return -errno;
	return (int)n;
}

static int copy_out(const char *text, size_t len, char *buf, size_t size,
		    off_t off)
{
	if (off >= (off_t)len)
		return 0;
	if (off + (off_t)size > (off_t)len)
		size = len - (size_t)off;
	memcpy(buf, text + off, size);
	return (int)size;
}

/* ------------------------------------------------------------------ */
/* Direct I2C map fallback                                            */
/* ------------------------------------------------------------------ */

static int i2c_read_reg(uint8_t reg, uint8_t *buf, int len)
{
	struct i2c_msg msg;
	struct i2c_rdwr_ioctl_data data;

	if (g_i2c_fd < 0)
		return -ENODEV;
	if (len <= 0 || len > 256)
		return -EINVAL;

	/* Pointer write and read as two separate transfers: the Rockchip
	 * controller's combined write/read mode corrupts the last bits at
	 * 400 kHz, so mirror the kernel driver's split. */
	msg = (struct i2c_msg) {
		.addr = (uint16_t)g_opt.addr,
		.flags = 0,
		.len = 1,
		.buf = &reg,
	};
	data = (struct i2c_rdwr_ioctl_data) { .msgs = &msg, .nmsgs = 1 };
	if (ioctl(g_i2c_fd, I2C_RDWR, &data) < 0)
		return -errno;

	usleep(10);

	msg = (struct i2c_msg) {
		.addr = (uint16_t)g_opt.addr,
		.flags = I2C_M_RD,
		.len = (uint16_t)len,
		.buf = buf,
	};
	data = (struct i2c_rdwr_ioctl_data) { .msgs = &msg, .nmsgs = 1 };
	if (ioctl(g_i2c_fd, I2C_RDWR, &data) < 0)
		return -errno;
	return 0;
}

static int i2c_write_reg(uint8_t reg, const uint8_t *buf, int len)
{
	uint8_t tmp[1 + 64];
	struct i2c_msg msg = {
		.addr = (uint16_t)g_opt.addr,
		.flags = 0,
		.len = (uint16_t)(len + 1),
		.buf = tmp,
	};
	struct i2c_rdwr_ioctl_data data = { .msgs = &msg, .nmsgs = 1 };

	if (g_i2c_fd < 0)
		return -ENODEV;
	if (len < 0 || len > 64)
		return -EINVAL;
	tmp[0] = reg;
	if (len)
		memcpy(&tmp[1], buf, len);
	if (ioctl(g_i2c_fd, I2C_RDWR, &data) < 0)
		return -errno;
	return 0;
}

static bool map_refresh_locked(void)
{
	uint8_t map[AT32_MAP_SIZE];
	uint16_t crc;
	char path[160];
	int n;

	/* Prefer the kernel driver's snapshot: i2c-dev cannot claim the address
	 * while the i2c client is bound. */
	snprintf(path, sizeof(path), "%s/%d-%04x/raw", SYSFS_I2C, g_opt.bus,
		 g_opt.addr);
	n = read_file_bin(path, map, sizeof(map), 0);
	if (n != (int)sizeof(map)) {
		if (i2c_read_reg(0, map, sizeof(map)))
			return false;
	}
	if (map[REG_MAGIC] != REG_MAGIC_VALUE ||
	    !at32_map_version_compatible(map[REG_VERSION]))
		return false;
	crc = at32_crc16_ccitt(map, sizeof(map));
	if (map[REG_MAP_CRC_L] != (uint8_t)(crc & 0xFF) ||
	    map[REG_MAP_CRC_H] != (uint8_t)(crc >> 8))
		return false;
	memcpy(g_map.data, map, sizeof(map));
	g_map.valid = true;
	return true;
}

/* The bridge publishes once per ~1.3 s cycle.  A short cache lets one
 * directory traversal or a seven-file temperature read share one 256-byte
 * map read instead of fetching it for every file. */
#define MAP_CACHE_MS 200
static struct timespec g_map_ts;
static bool g_map_ts_valid;

static bool map_refresh_cached_locked(void)
{
	struct timespec now;
	long ms;

	if (g_map.valid && g_map_ts_valid) {
		clock_gettime(CLOCK_MONOTONIC, &now);
		ms = (now.tv_sec - g_map_ts.tv_sec) * 1000L +
		     (now.tv_nsec - g_map_ts.tv_nsec) / 1000000L;
		if (ms >= 0 && ms < MAP_CACHE_MS)
			return true;
	}
	if (!map_refresh_locked()) {
		g_map.valid = false;
		g_map_ts_valid = false;
		return false;
	}
	clock_gettime(CLOCK_MONOTONIC, &g_map_ts);
	g_map_ts_valid = true;
	return true;
}

static bool map_refresh(void)
{
	bool ok;

	pthread_mutex_lock(&g_map_lock);
	ok = map_refresh_locked();
	pthread_mutex_unlock(&g_map_lock);
	return ok;
}

/* Consistent full copy of the cached map for callers that need to walk it. */
static bool map_snapshot(uint8_t *out)
{
	bool ok;

	pthread_mutex_lock(&g_map_lock);
	ok = map_refresh_cached_locked();
	if (ok)
		memcpy(out, g_map.data, AT32_MAP_SIZE);
	pthread_mutex_unlock(&g_map_lock);
	return ok;
}

static void map_invalidate_cache(void)
{
	pthread_mutex_lock(&g_map_lock);
	g_map_ts_valid = false;
	pthread_mutex_unlock(&g_map_lock);
}

static bool bridge_sysfs_present(void)
{
	char path[128];
	struct stat st;

	snprintf(path, sizeof(path), "%s/%d-%04x", SYSFS_I2C, g_opt.bus,
		 g_opt.addr);
	return stat(path, &st) == 0;
}

static bool bridge_w1_mode(void)
{
	char path[192];
	char text[16];
	int fd, n;

	snprintf(path, sizeof(path), "%s/%d-%04x/mode", SYSFS_I2C,
		 g_opt.bus, g_opt.addr);
	fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return false;
	n = (int)read(fd, text, sizeof(text) - 1);
	close(fd);
	if (n <= 0)
		return false;
	text[n] = '\0';
	return strncmp(text, "w1", 2) == 0;
}

static uint32_t bridge_caps(void)
{
	char path[192];
	char text[32];
	int fd, n;
	unsigned long value;

	snprintf(path, sizeof(path), "%s/%d-%04x/caps", SYSFS_I2C,
		 g_opt.bus, g_opt.addr);
	fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd >= 0) {
		n = (int)read(fd, text, sizeof(text) - 1);
		close(fd);
		if (n > 0) {
			text[n] = '\0';
			value = strtoul(text, NULL, 0);
			return (uint32_t)value;
		}
	}
	return AT32_CAP_RAW_MAILBOX | AT32_CAP_STRONG_PULLUP |
	       AT32_CAP_PARASITE | AT32_CAP_SCRATCHPAD_BANK |
	       AT32_CAP_RTC | AT32_CAP_EEPROM_WRITE | AT32_CAP_PIO |
	       AT32_CAP_SEARCH | AT32_CAP_TOUCH | AT32_CAP_400K |
	       AT32_CAP_FAULT_INJECT;
}

/* ------------------------------------------------------------------ */
/* Raw-device helpers (DS2431 / DS2413)                                */
/* ------------------------------------------------------------------ */

static int raw_open_locked(void)
{
	if (g_raw_fd >= 0)
		close(g_raw_fd);
	g_raw_fd = open(g_opt.raw_dev, O_RDWR | O_CLOEXEC);
	return (g_raw_fd >= 0) ? 0 : -ENODEV;
}

static int raw_ensure(void)
{
	int ret;

	pthread_mutex_lock(&g_fd_lock);
	if (g_raw_fd < 0)
		g_raw_fd = open(g_opt.raw_dev, O_RDWR | O_CLOEXEC);
	ret = (g_raw_fd >= 0) ? 0 : -ENODEV;
	pthread_mutex_unlock(&g_fd_lock);
	return ret;
}

/* One ioctl, reopening the device once if the driver was rebound. */
static int raw_call(unsigned long request, void *arg)
{
	int ret;
	int err = 0;

	pthread_mutex_lock(&g_fd_lock);
	if (g_raw_fd < 0)
		g_raw_fd = open(g_opt.raw_dev, O_RDWR | O_CLOEXEC);
	if (g_raw_fd < 0) {
		err = errno;
		ret = -1;
		goto out;
	}
	ret = ioctl(g_raw_fd, request, arg);
	if (ret < 0 && (errno == ENODEV || errno == ENXIO)) {
		(void)raw_open_locked();
		if (g_raw_fd >= 0)
			ret = ioctl(g_raw_fd, request, arg);
	}
	if (ret < 0)
		err = errno;
out:
	pthread_mutex_unlock(&g_fd_lock);
	return ret < 0 ? -err : 0;
}

static int raw_ds2431_window(uint8_t offset, uint8_t len, uint8_t *data)
{
	struct at32_ds2431_window win;
	int ret;

	memset(&win, 0, sizeof(win));
	win.offset = offset;
	win.len = len;
	ret = raw_call(AT32_IOC_DS2431_WINDOW, &win);
	if (ret)
		return ret;
	memcpy(data, win.data, len);
	return 0;
}

/* Caller holds g_eeprom_lock. */
static int raw_ds2431_fill_locked(void)
{
	if (g_eeprom_valid)
		return 0;
	for (uint8_t off = 0; off < 128; off += 32) {
		int ret = raw_ds2431_window(off, 32, &g_eeprom[off]);

		if (ret)
			return ret;
	}
	g_eeprom_valid = true;
	return 0;
}

static int raw_ds2431_read(uint8_t off, uint8_t *buf, size_t size)
{
	int ret;

	pthread_mutex_lock(&g_eeprom_lock);
	ret = raw_ds2431_fill_locked();
	if (!ret)
		memcpy(buf, &g_eeprom[off], size);
	pthread_mutex_unlock(&g_eeprom_lock);
	return ret;
}

static int raw_ds2431_write(uint8_t block, const uint8_t data[8])
{
	struct at32_ds2431_req req;

	memset(&req, 0, sizeof(req));
	req.block = block;
	memcpy(req.data, data, 8);
	return raw_call(AT32_IOC_DS2431_WRITE, &req);
}

static uint8_t ds18b20_crc8(const uint8_t *data, size_t len)
{
	uint8_t crc = 0;

	for (size_t i = 0; i < len; i++) {
		crc ^= data[i];
		for (int b = 0; b < 8; b++)
			crc = (crc & 1) ? (uint8_t)((crc >> 1) ^ 0x8c)
					: (uint8_t)(crc >> 1);
	}
	return crc;
}

/* Match ROM + Read Scratchpad.  Back-to-back frames can be dropped by the
 * bridge, so retry a few times before giving up. */
static int raw_ds18b20_scratch(const uint8_t rom[8], uint8_t sp[9])
{
	struct at32_raw_req req;

	for (int attempt = 0; attempt < 3; attempt++) {
		memset(&req, 0, sizeof(req));
		req.tx[0] = 0x55;
		memcpy(&req.tx[1], rom, 8);
		req.tx[9] = 0xbe;
		req.tx_len = 10;
		req.rx_len = 9;
		if (!raw_call(AT32_IOC_RAW_XFER, &req) && req.status == OW_OK) {
			memcpy(sp, req.rx, 9);
			return 0;
		}
		if (attempt < 2)
			usleep(50000);
	}
	return -EIO;
}

/* Reproduce the w1_therm w1_slave layout from a live scratchpad read. */
static int format_w1_slave(const uint8_t rom[8], char *text, size_t size)
{
	uint8_t sp[9];
	char hex[27];
	uint8_t crc;
	int16_t raw;

	if (raw_ds18b20_scratch(rom, sp))
		return -EIO;

	for (int i = 0; i < 9; i++)
		snprintf(&hex[i * 3], sizeof(hex) - (size_t)i * 3, "%02x ", sp[i]);
	hex[26] = '\0';

	crc = ds18b20_crc8(sp, 8);
	raw = (int16_t)(sp[0] | (sp[1] << 8));
	if (raw == (int16_t)0x8000)
		snprintf(text, size, "%s : crc=%02x %s\nt=invalid\n", hex, crc,
			 crc == sp[8] ? "YES" : "NO");
	else
		snprintf(text, size, "%s : crc=%02x %s\n%s t=%d\n", hex, crc,
			 crc == sp[8] ? "YES" : "NO", hex,
			 (int)(raw * 1000 / 16));
	return 0;
}

static int raw_ds2413_read(uint8_t *value)
{
	return raw_call(AT32_IOC_DS2413_READ, value);
}

static int raw_ds2413_write(uint8_t value)
{
	return raw_call(AT32_IOC_DS2413_WRITE, &value);
}

static int ds2413_raw(uint8_t *value)
{
	char path[160];
	char text[32];
	int n;

	if (bridge_sysfs_present()) {
		snprintf(path, sizeof(path), "%s/%d-%04x/pio", SYSFS_I2C,
			 g_opt.bus, g_opt.addr);
		n = read_file_bin(path, (uint8_t *)text, sizeof(text) - 1, 0);
		if (n > 0) {
			char *end;
			unsigned long parsed;

			text[n] = '\0';
			errno = 0;
			parsed = strtoul(text, &end, 0);
			/* pio_show returns "0xNN\n" or "invalid\n"; do not turn
			 * the error marker into latch value 0. */
			if (errno || end == text ||
			    (*end != '\0' && !isspace((unsigned char)*end)))
				return -EIO;
			*value = (uint8_t)parsed;
			return 0;
		}
	}
	return raw_ds2413_read(value);
}

/* ------------------------------------------------------------------ */
/* Path resolution                                                     */
/* ------------------------------------------------------------------ */

enum node_kind {
	NODE_NONE = 0,
	NODE_ROOT,
	NODE_BRIDGE,
	NODE_DEVICES,
	NODE_DEVICE,
	NODE_FILE,
};

struct resolved {
	enum node_kind kind;
	char syspath[256];
	char name[64];
	bool writable;
	size_t size;
	uint8_t family;
};

static bool is_dir_device(const char *name)
{
	size_t len = strlen(name);

	if (len != 15 || name[2] != '-')
		return false;
	for (size_t i = 0; i < len; i++) {
		if (i == 2)
			continue;
		if (!isxdigit((unsigned char)name[i]))
			return false;
	}
	return true;
}

static void sysfs_device_path(char *out, size_t size, const char *id,
			      const char *file)
{
	snprintf(out, size, "%s/%s/%s", SYSFS_W1, id, file);
}

static int resolve(const char *path, struct resolved *r)
{
	char tmp[256];
	char *p;
	char *save = NULL;

	memset(r, 0, sizeof(*r));
	if (!strcmp(path, "/")) {
		r->kind = NODE_ROOT;
		return 0;
	}

	if (strlen(path) >= sizeof(tmp))
		return -ENAMETOOLONG;
	strncpy(tmp, path, sizeof(tmp) - 1);
	tmp[sizeof(tmp) - 1] = '\0';
	p = strtok_r(tmp, "/", &save);
	if (!p)
		return -ENOENT;

	if (!strcmp(p, "bridge")) {
		char *file = strtok_r(NULL, "/", &save);

		if (!file) {
			r->kind = NODE_BRIDGE;
			return 0;
		}
		if (strtok_r(NULL, "/", &save))
			return -ENOENT;
		r->kind = NODE_FILE;
		snprintf(r->name, sizeof(r->name), "%s", file);
		if (bridge_sysfs_present())
			snprintf(r->syspath, sizeof(r->syspath), "%s/%d-%04x/%s",
				 SYSFS_I2C, g_opt.bus, g_opt.addr, file);
		if (!strcmp(file, "raw"))
			r->size = AT32_MAP_SIZE;
		else
			r->size = TEXT_SIZE;
		r->writable = (!strcmp(file, "speed") ||
			       (!strcmp(file, "rtc") &&
				(bridge_caps() & AT32_CAP_RTC)) ||
			       (!strcmp(file, "rescan") &&
				(bridge_caps() & AT32_CAP_SEARCH)) ||
			       !strcmp(file, "reset"));
		return 0;
	}

	if (!strcmp(p, "devices")) {
		char *id = strtok_r(NULL, "/", &save);

		if (!id) {
			r->kind = NODE_DEVICES;
			return 0;
		}
		if (!is_dir_device(id))
			return -ENOENT;
		strncpy(r->name, id, sizeof(r->name) - 1);
		r->family = (uint8_t)strtoul(id, NULL, 16);
		char *file = strtok_r(NULL, "/", &save);

		if (!file) {
			r->kind = NODE_DEVICE;
			return 0;
		}
		if (strtok_r(NULL, "/", &save))
			return -ENOENT;
		r->kind = NODE_FILE;
		snprintf(r->name, sizeof(r->name), "%s", file);

		if (!strcmp(file, "id") || !strcmp(file, "family") ||
		    !strcmp(file, "rom")) {
			r->size = 64;
			return 0;
		}
		if (r->family == AT32_FAMILY_DS18B20) {
			if (!strcmp(file, "temperature") || !strcmp(file, "w1_slave")) {
				sysfs_device_path(r->syspath, sizeof(r->syspath), id, file);
				r->size = TEXT_SIZE;
				return 0;
			}
		} else if (r->family == AT32_FAMILY_DS2431) {
			if (!strcmp(file, "eeprom")) {
				sysfs_device_path(r->syspath, sizeof(r->syspath), id, file);
				r->size = 128;
				/* Block writes go through the firmware manager;
				 * the first write after boot can take a few
				 * seconds while the manager reaches its idle
				 * window. */
				r->writable = (bridge_caps() &
					       AT32_CAP_EEPROM_WRITE) != 0;
				return 0;
			}
		} else if (r->family == AT32_FAMILY_DS2413) {
			if (!strcmp(file, "state")) {
				if (bridge_sysfs_present())
					snprintf(r->syspath, sizeof(r->syspath),
						 "%s/%d-%04x/pio", SYSFS_I2C,
						 g_opt.bus, g_opt.addr);
				r->size = 64;
				return 0;
			}
			if (!strcmp(file, "latches") || !strcmp(file, "pins")) {
				r->size = 64;
				return 0;
			}
			if (!strcmp(file, "output")) {
				sysfs_device_path(r->syspath, sizeof(r->syspath), id, file);
				r->size = 64;
				r->writable = (bridge_caps() & AT32_CAP_PIO) != 0;
				return 0;
			}
		}
		return -ENOENT;
	}

	return -ENOENT;
}

/* ------------------------------------------------------------------ */
/* Fallback content generation                                         */
/* ------------------------------------------------------------------ */

static int fallback_bridge_file(const char *name, char *buf, size_t size,
				off_t off)
{
	char text[128];
	uint8_t map[AT32_MAP_SIZE];

	/* The raw file is a debug view and must be fresh; the small text files
	 * can share the short map cache. */
	if (!strcmp(name, "raw")) {
		if (!map_refresh() || !map_snapshot(map))
			return -EIO;
	} else if (!map_snapshot(map)) {
		return -EIO;
	}

	if (!strcmp(name, "version"))
		snprintf(text, sizeof(text), "%u\n", map[REG_VERSION]);
	else if (!strcmp(name, "devices"))
		snprintf(text, sizeof(text), "devices=%u ds18b20=%u\n",
			 map[REG_DEVICES], map[REG_DS18B20]);
	else if (!strcmp(name, "paused"))
		snprintf(text, sizeof(text), "%u\n",
			 (map[REG_MGR] & 0x80) ? 1u : 0u);
	else if (!strcmp(name, "health"))
		snprintf(text, sizeof(text), "health=0x%02x err_bus=%u\n",
			 map[REG_HEALTH], map[REG_ERR_BUS]);
	else if (!strcmp(name, "speed"))
		snprintf(text, sizeof(text), "%u\n",
			 map[REG_SPEED] ? 400 : 100);
	else if (!strcmp(name, "rtc"))
		snprintf(text, sizeof(text), "%u\n",
			 (unsigned)(map[REG_RTC_UNIX] |
				    (map[REG_RTC_UNIX + 1u] << 8) |
				    (map[REG_RTC_UNIX + 2u] << 16) |
				    ((unsigned)map[REG_RTC_UNIX + 3u] << 24)));
	else if (!strcmp(name, "raw"))
		return copy_out((const char *)map, AT32_MAP_SIZE, buf, size, off);
	else
		return -ENOENT;

	return copy_out(text, strlen(text), buf, size, off);
}

static int fallback_device_file(const char *id, uint8_t family,
				const char *file, char *buf, size_t size, off_t off)
{
	char text[128];
	uint8_t map[AT32_MAP_SIZE];
	uint32_t index = 0;
	uint8_t devices;

	if (!map_snapshot(map))
		return -EIO;
	devices = map[REG_DEVICES];
	if (devices > MAX_DEVICES)
		devices = MAX_DEVICES;

	for (uint32_t i = 0; i < devices; i++) {
		char rom[32];
		const uint8_t *r = &map[REG_ROMS + 8u * i];

		snprintf(rom, sizeof(rom), "%02x-%02x%02x%02x%02x%02x%02x%02x",
			 r[0], r[1], r[2], r[3], r[4], r[5], r[6], r[7]);
		if (!strcmp(rom, id))
			break;
		index++;
	}
	if (index >= devices)
		return -ENOENT;

	if (!strcmp(file, "id"))
		snprintf(text, sizeof(text), "%s\n", id);
	else if (!strcmp(file, "family"))
		snprintf(text, sizeof(text), "%02x\n", family);
	else if (family == AT32_FAMILY_DS18B20 && !strcmp(file, "temperature")) {
		uint32_t ds = 0;
		int16_t raw;

		for (uint32_t i = 0; i < index; i++) {
			if (map[REG_ROMS + 8u * i] == AT32_FAMILY_DS18B20)
				ds++;
		}
		raw = (int16_t)(map[REG_TEMP + 2u * ds] |
				(map[REG_TEMP + 2u * ds + 1u] << 8));
		if (raw == (int16_t)0x8000)
			snprintf(text, sizeof(text), "invalid\n");
		else
			snprintf(text, sizeof(text), "%d\n", (int)(raw * 1000 / 16));
	} else if (family == AT32_FAMILY_DS18B20 && !strcmp(file, "w1_slave")) {
		int ret = format_w1_slave(&map[REG_ROMS + 8u * index],
					  text, sizeof(text));

		if (ret)
			return ret;
	} else if (!strcmp(file, "rom")) {
		snprintf(text, sizeof(text), "%s\n", id);
	} else if (family == AT32_FAMILY_DS2431 && !strcmp(file, "eeprom")) {
		return copy_out((const char *)&map[REG_EEPROM], 8, buf, size, off);
	} else if (family == AT32_FAMILY_DS2413 && !strcmp(file, "state")) {
		uint8_t value;

		if (raw_ds2413_read(&value))
			return -EIO;
		snprintf(text, sizeof(text), "0x%02x\n", value);
	} else {
		return -ENOENT;
	}
	return copy_out(text, strlen(text), buf, size, off);
}

/* ------------------------------------------------------------------ */
/* FUSE operations                                                     */
/* ------------------------------------------------------------------ */

static void fill_stat(struct stat *st, mode_t mode, size_t size)
{
	memset(st, 0, sizeof(*st));
	st->st_mode = mode;
	st->st_nlink = S_ISDIR(mode) ? 2 : 1;
	st->st_size = (off_t)size;
	st->st_uid = 0;
	st->st_gid = 0;
	st->st_blksize = 4096;
	st->st_blocks = (size + 511) / 512;
}

static int fs_getattr(const char *path, struct stat *st,
		      struct fuse_file_info *fi)
{
	struct resolved r;
	int ret = resolve(path, &r);

	(void)fi;
	if (ret)
		return ret;

	switch (r.kind) {
	case NODE_ROOT:
	case NODE_BRIDGE:
	case NODE_DEVICES:
	case NODE_DEVICE:
		fill_stat(st, S_IFDIR | 0555, 0);
		break;
	case NODE_FILE:
		fill_stat(st, S_IFREG | (r.writable ? 0644 : 0444), r.size);
		break;
	default:
		return -ENOENT;
	}
	return 0;
}

static int list_devices(fuse_fill_dir_t filler, void *buf)
{
	char dir[256];
	DIR *d;
	struct dirent *de;
	uint8_t map[AT32_MAP_SIZE];

	/* In w1-master mode the mainline w1 tree is authoritative.  In
	 * snapshot mode the bridge ROM table is, and it lists every family,
	 * including ones this filesystem has no specialised files for. */
	if (bridge_w1_mode()) {
		d = opendir(SYSFS_W1);
		if (d) {
			while ((de = readdir(d)) != NULL) {
				if (is_dir_device(de->d_name))
					filler(buf, de->d_name, NULL, 0, 0);
			}
			closedir(d);
			return 0;
		}
	}
	if (map_snapshot(map)) {
		uint8_t devices = map[REG_DEVICES];

		if (devices > MAX_DEVICES)
			devices = MAX_DEVICES;
		for (uint32_t i = 0; i < devices; i++) {
			const uint8_t *r = &map[REG_ROMS + 8u * i];
			char name[32];

			if (r[0] == 0xFF)
				continue;
			snprintf(name, sizeof(name),
				 "%02x-%02x%02x%02x%02x%02x%02x%02x",
				 r[0], r[1], r[2], r[3], r[4], r[5], r[6], r[7]);
			filler(buf, name, NULL, 0, 0);
		}
		return 0;
	}

	d = opendir(SYSFS_W1);
	if (d) {
		while ((de = readdir(d)) != NULL) {
			if (is_dir_device(de->d_name))
				filler(buf, de->d_name, NULL, 0, 0);
		}
		closedir(d);
		return 0;
	}
	(void)dir;
	return -EIO;
}

static int fs_readdir(const char *path, void *buf, fuse_fill_dir_t filler,
		      off_t offset, struct fuse_file_info *fi,
		      enum fuse_readdir_flags flags)
{
	struct resolved r;
	int ret = resolve(path, &r);

	(void)offset;
	(void)fi;
	(void)flags;
	if (ret)
		return ret;

	filler(buf, ".", NULL, 0, 0);
	filler(buf, "..", NULL, 0, 0);

	switch (r.kind) {
	case NODE_ROOT:
		filler(buf, "bridge", NULL, 0, 0);
		filler(buf, "devices", NULL, 0, 0);
		break;
	case NODE_BRIDGE:
		filler(buf, "version", NULL, 0, 0);
		filler(buf, "mode", NULL, 0, 0);
		filler(buf, "caps", NULL, 0, 0);
		filler(buf, "bridge_id", NULL, 0, 0);
		filler(buf, "fw_version", NULL, 0, 0);
		filler(buf, "dev_max", NULL, 0, 0);
		filler(buf, "devices", NULL, 0, 0);
		filler(buf, "paused", NULL, 0, 0);
		filler(buf, "health", NULL, 0, 0);
		filler(buf, "speed", NULL, 0, 0);
		filler(buf, "rtc", NULL, 0, 0);
		filler(buf, "raw", NULL, 0, 0);
		filler(buf, "rescan", NULL, 0, 0);
		filler(buf, "reset", NULL, 0, 0);
		break;
	case NODE_DEVICES:
		return list_devices(filler, buf);
	case NODE_DEVICE:
		filler(buf, "id", NULL, 0, 0);
		filler(buf, "family", NULL, 0, 0);
		filler(buf, "rom", NULL, 0, 0);
		if (r.family == AT32_FAMILY_DS18B20) {
			filler(buf, "temperature", NULL, 0, 0);
			filler(buf, "w1_slave", NULL, 0, 0);
		} else if (r.family == AT32_FAMILY_DS2431) {
			filler(buf, "eeprom", NULL, 0, 0);
		} else if (r.family == AT32_FAMILY_DS2413) {
			filler(buf, "state", NULL, 0, 0);
			filler(buf, "latches", NULL, 0, 0);
			filler(buf, "pins", NULL, 0, 0);
			filler(buf, "output", NULL, 0, 0);
		}
		break;
	default:
		return -ENOENT;
	}
	return 0;
}

static int fs_open(const char *path, struct fuse_file_info *fi)
{
	struct resolved r;
	int ret = resolve(path, &r);

	if (ret)
		return ret;
	if (r.kind != NODE_FILE)
		return -EISDIR;
	if ((fi->flags & O_ACCMODE) != O_RDONLY && !r.writable)
		return -EACCES;
	/* All files are generated on demand and are shorter than the 4 KiB
	 * readahead window.  Without direct I/O the kernel can cache a short
	 * answer as a zero-padded page, which shows up as trailing NUL bytes
	 * under concurrent reads.  The EEPROM additionally needs block-sized
	 * reads, not page-sized readahead. */
	fi->direct_io = 1;
	return 0;
}

static int fs_read(const char *path, char *buf, size_t size, off_t off,
		   struct fuse_file_info *fi)
{
	struct resolved r;
	int ret = resolve(path, &r);

	(void)fi;
	if (ret)
		return ret;
	if (r.kind != NODE_FILE)
		return -EISDIR;

	if (r.family == AT32_FAMILY_DS2413 &&
	    (!strcmp(r.name, "latches") || !strcmp(r.name, "pins"))) {
		uint8_t raw;
		char text[16];
		unsigned latches, pins, value;

		if (ds2413_raw(&raw))
			return -EIO;
		/* The bench status byte carries the latch bits at 1 and 3 and
		 * the pin bits at 0 and 2. */
		latches = ((raw >> 1) & 1u) | (((raw >> 3) & 1u) << 1);
		pins = (raw & 1u) | (((raw >> 2) & 1u) << 1);
		value = !strcmp(r.name, "latches") ? latches : pins;
		snprintf(text, sizeof(text), "%u\n", value);
		return copy_out(text, strlen(text), buf, size, off);
	}

	if (bridge_w1_mode() && r.syspath[0]) {
		int n = read_file_bin(r.syspath, (uint8_t *)buf, size, off);

		if (n >= 0)
			return n;
	}

	if (raw_ensure() == 0) {
		if (r.family == AT32_FAMILY_DS2431 && !strcmp(r.name, "eeprom")) {
			int ret2;

			if (off >= 128)
				return 0;
			if (size > 128u - (size_t)off)
				size = 128u - (size_t)off;
			ret2 = raw_ds2431_read((uint8_t)off, (uint8_t *)buf, size);
			if (ret2)
				return ret2;
			return (int)size;
		}
	}

	if (r.syspath[0]) {
		int n = read_file_bin(r.syspath, (uint8_t *)buf, size, off);

		/* The PIO marker can go stale after a generic raw transfer;
		 * fall back to the raw ioctl instead of reporting it. */
		if (n > 0 && r.family == AT32_FAMILY_DS2413 &&
		    !strcmp(r.name, "state") && !memcmp(buf, "invalid", 7))
			n = -ENOENT;
		if (n >= 0 || n != -ENOENT)
			return n;
		/* No w1 slave (kernel w1 master not bound): use the map view. */
	}

	if (!strcmp(path, "/bridge/raw") || !strcmp(path, "/bridge/version") ||
	    !strcmp(path, "/bridge/devices") || !strcmp(path, "/bridge/paused") ||
	    !strcmp(path, "/bridge/health") || !strcmp(path, "/bridge/speed") ||
	    !strcmp(path, "/bridge/rtc"))
		return fallback_bridge_file(r.name, buf, size, off);

	/* /devices/<id>/... */
	char id[64];
	uint8_t family;
	const char *base = strrchr(path, '/');
	char dirpath[256];
	char *slash;

	if (!base)
		return -ENOENT;
	snprintf(dirpath, sizeof(dirpath), "%s", path);
	slash = strrchr(dirpath, '/');
	*slash = '\0';
	slash = strrchr(dirpath, '/');
	if (!slash)
		return -ENOENT;
	snprintf(id, sizeof(id), "%s", slash + 1);
	family = (uint8_t)strtoul(id, NULL, 16);

	return fallback_device_file(id, family, base + 1, buf, size, off);
}

static int fs_write(const char *path, const char *buf, size_t size, off_t off,
		    struct fuse_file_info *fi)
{
	struct resolved r;
	int ret = resolve(path, &r);

	(void)fi;
	if (ret)
		return ret;
	if (r.kind != NODE_FILE)
		return -EISDIR;
	if (!r.writable)
		return -EACCES;

	if (bridge_w1_mode() && r.syspath[0]) {
		int n = write_file_bin(r.syspath, (const uint8_t *)buf, size,
				       off);

		if (n >= 0)
			return n;
	}

	if (raw_ensure() == 0) {
		if (r.family == AT32_FAMILY_DS2431 && !strcmp(r.name, "eeprom")) {
			uint8_t data[8];

			if ((off & 7) || size != 8 || off < 0 || off >= 128)
				return -EINVAL;
			memcpy(data, buf, 8);
			pthread_mutex_lock(&g_eeprom_lock);
			ret = raw_ds2431_write((uint8_t)(off / 8), data);
			if (!ret)
				g_eeprom_valid = false;
			pthread_mutex_unlock(&g_eeprom_lock);
			if (!ret)
				map_invalidate_cache();
			return ret ? ret : 8;
		}
		if (r.family == AT32_FAMILY_DS2413 && !strcmp(r.name, "output")) {
			char text[32];
			unsigned value;

			if (size == 0 || size >= sizeof(text))
				return -EINVAL;
			memcpy(text, buf, size);
			text[size] = '\0';
			if (buf[0] >= '0' && buf[0] <= '9')
				value = (unsigned)strtoul(text, NULL, 0);
			else
				value = (unsigned char)buf[0];
			if (value > 3)
				return -EINVAL;
			ret = raw_ds2413_write((uint8_t)value);
			return ret ? ret : (int)size;
		}
	}

	if (r.syspath[0]) {
		int n = write_file_bin(r.syspath, (const uint8_t *)buf, size, off);

		return n;
	}

	/* Fallback: only bridge controls are writable. */
	pthread_mutex_lock(&g_lock);
	if (!strcmp(path, "/bridge/rescan")) {
		uint8_t cmd = CMD_RESCAN;
		ret = i2c_write_reg(REG_CMD, &cmd, 1);
	} else if (!strcmp(path, "/bridge/speed")) {
		char text[32];
		unsigned value;
		uint8_t speed;

		if (size >= sizeof(text))
			size = sizeof(text) - 1;
		memcpy(text, buf, size);
		text[size] = '\0';
		value = (unsigned)strtoul(text, NULL, 0);
		if (value != 100 && value != 400)
			ret = -EINVAL;
		else {
			speed = (value == 400) ? 1 : 0;
			ret = i2c_write_reg(REG_SPEED, &speed, 1);
		}
	} else if (!strcmp(path, "/bridge/rtc")) {
		char text[32];
		uint32_t value;
		uint8_t raw[4];

		if (size >= sizeof(text))
			size = sizeof(text) - 1;
		memcpy(text, buf, size);
		text[size] = '\0';
		value = (uint32_t)strtoul(text, NULL, 0);
		raw[0] = value & 0xFF;
		raw[1] = (value >> 8) & 0xFF;
		raw[2] = (value >> 16) & 0xFF;
		raw[3] = (value >> 24) & 0xFF;
		ret = i2c_write_reg(REG_RTC_UNIX, raw, 4);
	} else {
		ret = -EACCES;
	}
	pthread_mutex_unlock(&g_lock);
	if (!ret)
		map_invalidate_cache();

	return ret ? ret : (int)size;
}

static const struct fuse_operations fs_ops = {
	.getattr = fs_getattr,
	.readdir = fs_readdir,
	.open = fs_open,
	.read = fs_read,
	.write = fs_write,
};

/* ------------------------------------------------------------------ */
/* main                                                                */
/* ------------------------------------------------------------------ */

/* Resolve the per-instance misc device from the bridge's sysfs node.  Newer
 * drivers expose raw_dev there; older ones only have the legacy name. */
static void resolve_raw_dev(void)
{
	char path[192];
	char name[128];
	int fd, n;

	snprintf(path, sizeof(path), "%s/%d-%04x/raw_dev", SYSFS_I2C,
		 g_opt.bus, g_opt.addr);
	fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return;
	n = (int)read(fd, name, sizeof(name) - 1);
	close(fd);
	if (n <= 0)
		return;
	name[n] = '\0';
	while (n > 0 && (name[n - 1] == '\n' || name[n - 1] == '\r'))
		name[--n] = '\0';
	if (n == 0)
		return;
	snprintf(g_opt.raw_dev, sizeof(g_opt.raw_dev), "/dev/%s", name);
}

static void usage(const char *prog)
{
	fprintf(stderr,
		"Usage: %s [--bus N] [--addr 0x42] [--mount DIR] [--raw-dev PATH] [--allow-other] [--foreground] [--debug]\n",
		prog);
}

static bool parse_int_arg(const char *s, long min, long max, int *out)
{
	char *end;
	long v;

	errno = 0;
	v = strtol(s, &end, 0);
	if (errno || end == s || *end != '\0' || v < min || v > max)
		return false;
	*out = (int)v;
	return true;
}

int main(int argc, char **argv)
{
	static const struct option opts[] = {
		{ "bus", required_argument, NULL, 'b' },
		{ "addr", required_argument, NULL, 'a' },
		{ "mount", required_argument, NULL, 'm' },
		{ "raw-dev", required_argument, NULL, 'r' },
		{ "allow-other", no_argument, NULL, 'o' },
		{ "foreground", no_argument, NULL, 'f' },
		{ "debug", no_argument, NULL, 'd' },
		{ "help", no_argument, NULL, 'h' },
		{ NULL, 0, NULL, 0 },
	};
	char mount[256];
	char bus[32];
	char *fuse_argv[8];
	int fuse_argc = 0;
	int c;

	strncpy(mount, g_opt.mount, sizeof(mount) - 1);

	while ((c = getopt_long(argc, argv, "b:a:m:r:ofdh", opts, NULL)) != -1) {
		switch (c) {
		case 'b':
			if (!parse_int_arg(optarg, 0, 255, &g_opt.bus)) {
				fprintf(stderr, "invalid --bus: %s\n", optarg);
				return 1;
			}
			break;
		case 'a':
			if (!parse_int_arg(optarg, 0, 0x7f, &g_opt.addr)) {
				fprintf(stderr, "invalid --addr: %s\n", optarg);
				return 1;
			}
			break;
		case 'm':
			strncpy(mount, optarg, sizeof(mount) - 1);
			mount[sizeof(mount) - 1] = '\0';
			break;
		case 'r':
			strncpy(g_opt.raw_dev, optarg,
				sizeof(g_opt.raw_dev) - 1);
			g_opt.raw_dev[sizeof(g_opt.raw_dev) - 1] = '\0';
			g_opt.raw_dev_given = true;
			break;
		case 'o':
			g_opt.allow_other = true;
			break;
		case 'f':
			g_opt.foreground = true;
			break;
		case 'd':
			g_opt.debug = true;
			break;
		case 'h':
			usage(argv[0]);
			return 0;
		default:
			usage(argv[0]);
			return 1;
		}
	}

	if (!g_opt.raw_dev_given)
		resolve_raw_dev();

	snprintf(bus, sizeof(bus), "/dev/i2c-%d", g_opt.bus);
	g_i2c_fd = open(bus, O_RDWR | O_CLOEXEC);
	/* A missing i2c device is not fatal: sysfs may provide everything. */

	g_raw_fd = open(g_opt.raw_dev, O_RDWR | O_CLOEXEC);
	if (g_raw_fd < 0)
		fprintf(stderr, "1wirefs: %s unavailable; EEPROM/PIO writes disabled\n",
			g_opt.raw_dev);

	if (!bridge_sysfs_present())
		fprintf(stderr, "1wirefs: kernel bridge not found, using read-only map fallback\n");

	fuse_argv[fuse_argc++] = argv[0];
	fuse_argv[fuse_argc++] = mount;
	if (g_opt.allow_other)
		fuse_argv[fuse_argc++] = (char *)"-o";
	if (g_opt.allow_other)
		fuse_argv[fuse_argc++] = (char *)"allow_other";
	if (g_opt.debug) {
		fuse_argv[fuse_argc++] = (char *)"-f";
		fuse_argv[fuse_argc++] = (char *)"-d";
	} else if (g_opt.foreground) {
		fuse_argv[fuse_argc++] = (char *)"-f";
	}
	fuse_argv[fuse_argc] = NULL;

	return fuse_main(fuse_argc, fuse_argv, &fs_ops, NULL);
}
