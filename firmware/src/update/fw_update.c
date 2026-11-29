/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Phenix-1255 contributors
 */

#include <errno.h>
#include <stdio.h>
#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/devicetree.h>
#include <zephyr/dfu/flash_img.h>
#include <zephyr/dfu/mcuboot.h>
#include <zephyr/logging/log.h>
#include <zephyr/storage/flash_map.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/crc.h>

#include "board/board_io.h"
#include "config/config_store.h"
#include "control/control.h"
#include "stream/stream.h"
#include "update/fw_update.h"

LOG_MODULE_REGISTER(fw_update, LOG_LEVEL_INF);

#define SLOT0_ID DT_PARTITION_ID(DT_NODELABEL(slot0_partition))
#define SLOT1_ID DT_PARTITION_ID(DT_NODELABEL(slot1_partition))

/* Time for the user to walk to the device */
#define CONFIRM_TIMEOUT K_SECONDS(120)
/* Lets hosts and browsers see FW_UPDATE_INSTALLING before the link drops */
#define REBOOT_DELAY K_MSEC(1500)

/* Header of an MCUboot image (bootutil/image.h) */
#define IMAGE_MAGIC    0x96f3b83dU
#define IMAGE_HDR_SIZE 32U

/* Received bytes after which a writer yields the CPU (one flash sector) */
#define YIELD_EVERY 8192U

/* Bytes read per step of the CRC check */
#define CHECK_CHUNK 256U
/* The CRC check of a full slot takes longer than the watchdog timeout */
#define CHECK_YIELD_EVERY (64U * 1024U)

static K_MUTEX_DEFINE(lock);

static struct fw_update_info info;
static enum fw_update_source owner;
static uint32_t expected_crc;
static uint32_t running_crc;
/* Bytes skipped at the start of slot 1 (swap using offset) */
static uint32_t slot_offset;
static bool image_confirmed = true;
/* MCUboot version of the running image, from its header in slot 0 */
static char running_version[FW_UPDATE_VERSION_LEN];

/*
 * Image writer with its block buffer. Only the CPU accesses it (the flash
 * driver programs through the ROM API from this buffer), so this file may
 * be placed in SRAMX.
 */
static struct flash_img_context img;

/*
 * Every state change goes through here: the yellow LED shows an update in
 * progress also on a dimmed or missing display, most visibly while the
 * device waits for the confirmation. The network state of the LED returns
 * when the update ends.
 */
static void set_state(enum fw_update_state state)
{
	info.state = state;

	switch (state) {
	case FW_UPDATE_RECEIVING:
	case FW_UPDATE_INSTALLING:
		board_led_override(BOARD_LED_INFO, BOARD_LED_ON);
		break;
	case FW_UPDATE_CONFIRM:
		board_led_override(BOARD_LED_INFO, BOARD_LED_BLINK_FAST);
		break;
	case FW_UPDATE_IDLE:
	case FW_UPDATE_REJECTED:
	case FW_UPDATE_FAILED:
	default:
		board_led_override_clear(BOARD_LED_INFO);
		break;
	}
}

static void reboot_work_handler(struct k_work *work)
{
	ARG_UNUSED(work);

	LOG_WRN("Rebooting to install firmware %s", info.version);
	control_reboot(false);
}

static K_WORK_DELAYABLE_DEFINE(reboot_work, reboot_work_handler);

static void confirm_timeout_handler(struct k_work *work)
{
	ARG_UNUSED(work);

	k_mutex_lock(&lock, K_FOREVER);
	if (info.state == FW_UPDATE_CONFIRM) {
		LOG_WRN("Update not confirmed in time, discarded");
		set_state(FW_UPDATE_REJECTED);
		info.result = -ETIMEDOUT;
	}
	k_mutex_unlock(&lock);
}

static K_WORK_DELAYABLE_DEFINE(confirm_timeout_work, confirm_timeout_handler);

const char *fw_update_state_str(enum fw_update_state state)
{
	switch (state) {
	case FW_UPDATE_IDLE:
		return "idle";
	case FW_UPDATE_RECEIVING:
		return "receiving";
	case FW_UPDATE_CONFIRM:
		return "confirm";
	case FW_UPDATE_INSTALLING:
		return "installing";
	case FW_UPDATE_REJECTED:
		return "rejected";
	case FW_UPDATE_FAILED:
		return "failed";
	}

	return "?";
}

/*
 * Flash program and erase lock interrupts, so every flash operation needs a
 * stopped stream (see config_store.c) and is followed by the release of the
 * flash caches. Called with lock held.
 */
static int flash_op_begin(void)
{
	return stream_idle_lock();
}

static void flash_op_end(void)
{
	config_store_release_flash_caches();
	stream_idle_unlock();
}

static void fail(int err, const char *what)
{
	LOG_ERR("Update failed: %s (%d)", what, err);
	set_state(FW_UPDATE_FAILED);
	info.result = err;
	if (img.flash_area != NULL) {
		flash_area_close(img.flash_area);
		img.flash_area = NULL;
	}
}

static uint32_t first_sector_size(const struct flash_area *fa)
{
#if defined(CONFIG_MCUBOOT_BOOTLOADER_MODE_SWAP_USING_OFFSET)
	struct flash_sector sector;
	uint32_t count = 1;
	int ret = flash_area_sectors(fa, &count, &sector);

	/* -ENOMEM: more sectors than requested, the first one is filled in */
	if (ret == 0 || ret == -ENOMEM) {
		return (uint32_t)sector.fs_size;
	}
	return 0;
#else
	ARG_UNUSED(fa);
	return 0;
#endif
}

uint32_t fw_update_max_size(void)
{
	const struct flash_area *fa;
	uint32_t size = 0;
	uint32_t sector;

	if (flash_area_open(SLOT1_ID, &fa) == 0) {
		sector = first_sector_size(fa);
		/* One sector for the offset and one for the MCUboot trailer, 8 KB each */
		size = (uint32_t)fa->fa_size - 2U * MAX(sector, 8192U);
		flash_area_close(fa);
	}

	return size;
}

static bool busy(void)
{
	return info.state == FW_UPDATE_RECEIVING || info.state == FW_UPDATE_CONFIRM ||
	       info.state == FW_UPDATE_INSTALLING;
}

int fw_update_begin(enum fw_update_source src, uint32_t size, uint32_t crc)
{
	int ret;

	k_mutex_lock(&lock, K_FOREVER);

	if (busy()) {
		ret = -EBUSY;
		goto out;
	}
	if (size < IMAGE_HDR_SIZE) {
		ret = -EINVAL;
		goto out;
	}
	if (size > fw_update_max_size()) {
		ret = -EFBIG;
		goto out;
	}

	ret = flash_op_begin();
	if (ret < 0) {
		goto out;
	}
	/* Erases the first sector of slot 1 if needed; the rest is erased while writing */
	ret = flash_img_init_id(&img, SLOT1_ID);
	flash_op_end();
	if (ret < 0) {
		LOG_ERR("Opening slot 1 failed (%d)", ret);
		goto out;
	}

	memset(&info, 0, sizeof(info));
	set_state(FW_UPDATE_RECEIVING);
	info.size = size;
	owner = src;
	expected_crc = crc;
	running_crc = 0;
	slot_offset = first_sector_size(img.flash_area);
	LOG_INF("Receiving firmware image, %u bytes (%s)", size,
		(src == FW_UPDATE_SRC_WEB) ? "web" : "host");

out:
	k_mutex_unlock(&lock);
	return ret;
}

static void format_version(const struct mcuboot_img_header *hdr, char *buf, size_t len)
{
	snprintf(buf, len, "%u.%u.%u+%u", hdr->h.v1.sem_ver.major, hdr->h.v1.sem_ver.minor,
		 hdr->h.v1.sem_ver.revision, hdr->h.v1.sem_ver.build_num);
}

static int check_header(const uint8_t *hdr)
{
	uint32_t magic = sys_get_le32(&hdr[0]);
	uint16_t hdr_size = sys_get_le16(&hdr[8]);
	uint32_t img_size = sys_get_le32(&hdr[12]);

	if (magic != IMAGE_MAGIC) {
		LOG_ERR("Not an MCUboot image (magic 0x%08x); use zephyr.signed.bin", magic);
		return -EINVAL;
	}
	/* The image is followed by the hash TLVs, so it is shorter than the file */
	if ((uint32_t)hdr_size + img_size >= info.size) {
		LOG_ERR("Image header does not match the file size");
		return -EINVAL;
	}

	return 0;
}

int fw_update_write(enum fw_update_source src, uint32_t offset, const uint8_t *data, size_t len)
{
	bool sector_done = false;
	int ret;

	k_mutex_lock(&lock, K_FOREVER);

	if (info.state != FW_UPDATE_RECEIVING || owner != src) {
		ret = -EPERM;
		goto out;
	}
	if (offset != info.received || len > info.size - info.received) {
		fail(-EINVAL, "chunk out of order or beyond the image");
		ret = -EINVAL;
		goto out;
	}
	/* The header arrives in the first chunk of every transport */
	if (offset == 0U) {
		ret = (len >= IMAGE_HDR_SIZE) ? check_header(data) : -EINVAL;
		if (ret < 0) {
			fail(ret, "invalid image header");
			goto out;
		}
	}

	ret = flash_op_begin();
	if (ret < 0) {
		fail(ret, "stream started during the update");
		goto out;
	}
	ret = flash_img_buffered_write(&img, data, len, false);
	flash_op_end();
	if (ret < 0) {
		fail(ret, "flash write");
		goto out;
	}

	running_crc = crc32_ieee_update(running_crc, data, len);
	sector_done = (info.received / YIELD_EVERY) != ((info.received + len) / YIELD_EVERY);
	info.received += (uint32_t)len;

out:
	k_mutex_unlock(&lock);
	if (sector_done) {
		/*
		 * Flash programming keeps the CPU busy. A sender that is always
		 * ahead (web upload over TCP) would otherwise keep the calling
		 * thread running until the watchdog feeder starves.
		 */
		k_msleep(1);
	}
	return ret;
}

/* Reads the image back from slot 1: checks what is in the flash, not what was sent */
static int check_flash_crc(void)
{
	const struct flash_area *fa;
	uint8_t buf[CHECK_CHUNK];
	uint32_t crc = 0;
	int ret;

	ret = flash_area_open(SLOT1_ID, &fa);
	if (ret < 0) {
		return ret;
	}

	for (uint32_t pos = 0; pos < info.size && ret == 0; pos += CHECK_CHUNK) {
		size_t n = MIN(CHECK_CHUNK, info.size - pos);

		ret = flash_area_read(fa, slot_offset + pos, buf, n);
		crc = crc32_ieee_update(crc, buf, n);
		if ((pos % CHECK_YIELD_EVERY) == 0U) {
			/* Lets the watchdog feeder and the lower priority threads run */
			k_msleep(1);
		}
	}
	flash_area_close(fa);

	if (ret == 0 && crc != expected_crc) {
		LOG_ERR("CRC mismatch: flash 0x%08x, expected 0x%08x", crc, expected_crc);
		ret = -EBADMSG;
	}

	return ret;
}

int fw_update_finish(enum fw_update_source src)
{
	struct mcuboot_img_header hdr;
	int ret;

	k_mutex_lock(&lock, K_FOREVER);

	if (info.state != FW_UPDATE_RECEIVING || owner != src) {
		ret = -EPERM;
		goto out;
	}
	if (info.received != info.size) {
		fail(-EINVAL, "image incomplete");
		ret = -EINVAL;
		goto out;
	}
	if (running_crc != expected_crc) {
		fail(-EBADMSG, "CRC of the received data does not match");
		ret = -EBADMSG;
		goto out;
	}

	ret = flash_op_begin();
	if (ret < 0) {
		fail(ret, "stream started during the update");
		goto out;
	}
	/* Closes the flash area of the writer */
	ret = flash_img_buffered_write(&img, NULL, 0, true);
	flash_op_end();
	if (ret < 0) {
		fail(ret, "flash write");
		goto out;
	}

	ret = check_flash_crc();
	if (ret < 0) {
		fail(ret, "CRC check of slot 1");
		goto out;
	}

	ret = boot_read_bank_header(SLOT1_ID, &hdr, sizeof(hdr));
	if (ret < 0) {
		fail(ret, "reading the image header");
		goto out;
	}
	format_version(&hdr, info.version, sizeof(info.version));

	set_state(FW_UPDATE_CONFIRM);
	k_work_reschedule(&confirm_timeout_work, CONFIRM_TIMEOUT);
	LOG_WRN("Firmware %s received, confirm on the front panel", info.version);

out:
	k_mutex_unlock(&lock);
	return ret;
}

void fw_update_abort(enum fw_update_source src)
{
	k_mutex_lock(&lock, K_FOREVER);
	if (info.state == FW_UPDATE_RECEIVING && owner == src) {
		fail(-ECONNABORTED, "transfer aborted");
	}
	k_mutex_unlock(&lock);
}

void fw_update_get_info(struct fw_update_info *out)
{
	k_mutex_lock(&lock, K_FOREVER);
	*out = info;
	k_mutex_unlock(&lock);
}

int fw_update_accept(void)
{
	int ret;

	k_mutex_lock(&lock, K_FOREVER);
	if (info.state != FW_UPDATE_CONFIRM) {
		k_mutex_unlock(&lock);
		return -EPERM;
	}
	k_work_cancel_delayable(&confirm_timeout_work);

	/*
	 * The session stays open while the slot is marked, so that a polling
	 * host sees FW_UPDATE_INSTALLING. Only a stream started in the meantime
	 * is stopped first; control_shutdown() takes the session lock, which
	 * the control commands hold while they call into this module, so this
	 * lock is released for it.
	 */
	ret = flash_op_begin();
	if (ret == -EBUSY) {
		k_mutex_unlock(&lock);
		control_shutdown();
		k_mutex_lock(&lock, K_FOREVER);
		if (info.state != FW_UPDATE_CONFIRM) {
			/* Answered from another input in the meantime */
			k_mutex_unlock(&lock);
			return -EPERM;
		}
		ret = flash_op_begin();
	}
	if (ret == 0) {
		/* Test boot: MCUboot reverts unless the new image confirms itself */
		ret = boot_request_upgrade(BOOT_UPGRADE_TEST);
		flash_op_end();
	}
	if (ret < 0) {
		fail(ret, "marking slot 1 for the update");
	} else {
		set_state(FW_UPDATE_INSTALLING);
		LOG_WRN("Firmware %s accepted", info.version);
		k_work_reschedule(&reboot_work, REBOOT_DELAY);
	}
	k_mutex_unlock(&lock);

	return ret;
}

int fw_update_reject(void)
{
	int ret = 0;

	k_mutex_lock(&lock, K_FOREVER);
	if (info.state == FW_UPDATE_CONFIRM) {
		k_work_cancel_delayable(&confirm_timeout_work);
		set_state(FW_UPDATE_REJECTED);
		info.result = -ECANCELED;
		LOG_WRN("Firmware %s rejected", info.version);
	} else {
		ret = -EPERM;
	}
	k_mutex_unlock(&lock);

	return ret;
}

void fw_update_image_ok(void)
{
	int ret;

	k_mutex_lock(&lock, K_FOREVER);
	if (image_confirmed) {
		k_mutex_unlock(&lock);
		return;
	}

	/* Retried at the next contact if a stream runs */
	ret = flash_op_begin();
	if (ret == 0) {
		ret = boot_write_img_confirmed();
		flash_op_end();
		if (ret == 0) {
			image_confirmed = true;
			LOG_INF("Running firmware confirmed");
		} else {
			LOG_ERR("Confirming the running firmware failed (%d)", ret);
		}
	}
	k_mutex_unlock(&lock);
}

bool fw_update_image_confirmed(void)
{
	return image_confirmed;
}

const char *fw_update_running_version(void)
{
	return running_version;
}

int fw_update_init(void)
{
	/* MCUboot programs the flash during a swap and leaves the caches cleared */
	config_store_release_flash_caches();

	struct mcuboot_img_header hdr;

	if (boot_read_bank_header(SLOT0_ID, &hdr, sizeof(hdr)) == 0) {
		format_version(&hdr, running_version, sizeof(running_version));
	}

	image_confirmed = boot_is_img_confirmed();
	if (image_confirmed) {
		LOG_INF("Running image %s is confirmed", running_version);
	} else {
		LOG_WRN("Running image %s is a test image: it is confirmed at the first host "
			"session or web request, otherwise the next reset reverts it",
			running_version);
	}

	return 0;
}
