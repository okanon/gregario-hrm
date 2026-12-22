/*
 * Persistent storage. See storage.h.
 *
 * Order at start, before settings_subsys_init() (which can succeed only
 * once per boot, so the partition must be checked before it):
 *   1. An erased partition is new: go to 3.
 *   2. Otherwise mount it with a temporary NVS instance, only to read the
 *      format mark (NVS ID STORAGE_MARK_ID). No mark, another version, or
 *      a failed mount: the data is not ours, erase the partition.
 *   3. settings_subsys_init(). On an error erase once and try again.
 *   4. Write the mark if it is missing, through the settings NVS instance,
 *      so the next start does not erase again.
 * On any error the firmware runs without storage until the next start.
 *
 * The temporary instance uses the same geometry as the settings NVS
 * backend (zephyr/subsys/settings/src/settings_nvs.c,
 * settings_backend_init()) and is not used after step 2: from step 3 the
 * settings subsystem is the only owner of the partition. Settings uses NVS
 * IDs from 0x8000 (names and values), so the mark at a low ID never
 * collides with a settings entry.
 *
 * SPDX-FileCopyrightText: Copyright (c) 2026 okanon
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <stdint.h>
#include <zephyr/devicetree.h>
#include <zephyr/kvss/nvs.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/settings/settings.h>
#include <zephyr/storage/flash_map.h>
#include <zephyr/sys/printk.h>

#include "system/storage.h"

LOG_MODULE_REGISTER(storage, CONFIG_APP_LOG_LEVEL);

/* The settings NVS backend uses zephyr,settings-partition when chosen and
 * storage_partition otherwise. This module checks storage_partition, so
 * the two must be the same. */
BUILD_ASSERT(!DT_HAS_CHOSEN(zephyr_settings_partition),
	     "settings must use storage_partition");
BUILD_ASSERT(!IS_ENABLED(CONFIG_BT_SETTINGS),
	     "Bluetooth settings are not used (no pairing, docs/requirements.md OI-04)");

#define STORAGE_PARTITION_ID PARTITION_ID(storage_partition)

/* NVS ID of the format mark; settings uses IDs from 0x8000. */
#define STORAGE_MARK_ID 1
/* "GHRM", then the format version. Raise the version when stored values
 * change incompatibly: the next start then erases and starts again. */
#define STORAGE_MAGIC   0x4d524847u
#define STORAGE_VERSION 1u

struct storage_mark {
	uint32_t magic;
	uint32_t version;
};

static const struct storage_mark mark = {
	.magic = STORAGE_MAGIC,
	.version = STORAGE_VERSION,
};

static bool ready;
static char status[16] = "off";

static void set_status(const char *s)
{
	snprintk(status, sizeof(status), "%s", s);
}

/* True when every byte of the partition is in the erased state. */
static int partition_erased(const struct flash_area *fa, bool *erased)
{
	uint8_t buf[64];
	uint8_t ev = flash_area_erased_val(fa);

	for (off_t off = 0; off < (off_t)fa->fa_size; off += sizeof(buf)) {
		int err = flash_area_read(fa, off, buf, sizeof(buf));

		if (err) {
			return err;
		}
		for (size_t i = 0; i < sizeof(buf); i++) {
			if (buf[i] != ev) {
				*erased = false;
				return 0;
			}
		}
	}
	*erased = true;
	return 0;
}

/* Geometry of the settings NVS backend (see the comment at the top). */
static int nvs_geometry(const struct flash_area *fa, struct nvs_fs *fs)
{
	struct flash_sector sector;
	uint32_t cnt = 1;
	size_t size;
	int err;

	err = flash_area_get_sectors(STORAGE_PARTITION_ID, &cnt, &sector);
	if (err != 0 && err != -ENOMEM) {
		return err;
	}
	size = CONFIG_SETTINGS_NVS_SECTOR_SIZE_MULT * sector.fs_size;
	if (size > UINT16_MAX) {
		return -EDOM;
	}

	fs->flash_device = fa->fa_dev;
	fs->offset = fa->fa_off;
	fs->sector_size = size;
	fs->sector_count = 0;
	for (size_t total = size;
	     fs->sector_count < CONFIG_SETTINGS_NVS_SECTOR_COUNT && total <= fa->fa_size;
	     total += size) {
		fs->sector_count++;
	}
	return 0;
}

static bool mark_ok(struct nvs_fs *fs)
{
	struct storage_mark m;

	return nvs_read(fs, STORAGE_MARK_ID, &m, sizeof(m)) == sizeof(m) &&
	       m.magic == mark.magic && m.version == mark.version;
}

/* Step 2: does the partition hold our data? Reads only, through a
 * temporary NVS instance that is dropped afterwards. NVS may repair or
 * rewrite sectors while mounting data that is not its own; such data is
 * erased next anyway. */
static bool partition_is_ours(const struct flash_area *fa)
{
	struct nvs_fs probe = {0};

	if (nvs_geometry(fa, &probe) != 0 || nvs_mount(&probe) != 0) {
		return false;
	}
	return mark_ok(&probe);
}

static int partition_erase(const struct flash_area *fa)
{
	int64_t start = k_uptime_get();
	int err = flash_area_erase(fa, 0, fa->fa_size);

	LOG_WRN("storage erased (%d), %lld ms", err, k_uptime_get() - start);
	return err;
}

/* Step 4. */
static int mark_write(void)
{
	struct nvs_fs *fs;
	int err = settings_storage_get((void **)&fs);

	if (err) {
		return err;
	}
	if (mark_ok(fs)) {
		return 0;
	}
	err = nvs_write(fs, STORAGE_MARK_ID, &mark, sizeof(mark));
	return err < 0 ? err : 0;
}

void storage_init(void)
{
	const struct flash_area *fa;
	bool erased = false;
	bool did_erase = false;
	int err;

	err = flash_area_open(STORAGE_PARTITION_ID, &fa);
	if (err) {
		goto fail;
	}

	/* Steps 1 and 2. */
	err = partition_erased(fa, &erased);
	if (err) {
		goto fail_close;
	}
	if (!erased && !partition_is_ours(fa)) {
		LOG_WRN("storage holds other data, erasing");
		err = partition_erase(fa);
		if (err) {
			goto fail_close;
		}
		did_erase = true;
	}

	/* Step 3. A failed init leaves the subsystem uninitialized, so it can
	 * be tried again after erasing. */
	err = settings_subsys_init();
	if (err && !did_erase) {
		LOG_WRN("settings init failed (%d), erasing", err);
		err = partition_erase(fa);
		if (!err) {
			did_erase = true;
			err = settings_subsys_init();
		}
	}
	if (err) {
		goto fail_close;
	}

	/* Step 4. */
	err = mark_write();
	if (err) {
		goto fail_close;
	}

	flash_area_close(fa);
	ready = true;
	set_status(did_erase ? "erased" : erased ? "new" : "ok");
	LOG_INF("storage %s", status);
	return;

fail_close:
	flash_area_close(fa);
fail:
	snprintk(status, sizeof(status), "off(%d)", err);
	LOG_ERR("storage not available (%d), running without it", err);
}

bool storage_ready(void)
{
	return ready;
}

const char *storage_status(void)
{
	return status;
}

int storage_load(const char *key, void *buf, size_t len)
{
	if (!ready) {
		return -ENODEV;
	}
	return (int)settings_load_one(key, buf, len);
}

int storage_save(const char *key, const void *buf, size_t len)
{
	if (!ready) {
		return -ENODEV;
	}
	return settings_save_one(key, buf, len);
}
