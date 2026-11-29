/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Phenix-1255 contributors
 *
 * Firmware update without a debugger: an MCUboot image is received in
 * chunks (control channel or web interface), written to slot 1 and, after
 * a confirmation on the front panel, installed by MCUboot at the next boot.
 */

#ifndef PHENIX_FW_UPDATE_H_
#define PHENIX_FW_UPDATE_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Values are shared with the wire protocol (enum phx_fw_state) */
enum fw_update_state {
	FW_UPDATE_IDLE = 0,
	FW_UPDATE_RECEIVING = 1,  /* Image is being written to slot 1 */
	FW_UPDATE_CONFIRM = 2,    /* Image complete, waiting for the front panel */
	FW_UPDATE_INSTALLING = 3, /* Accepted, the device reboots into MCUboot */
	FW_UPDATE_REJECTED = 4,   /* Declined on the front panel or not answered in time */
	FW_UPDATE_FAILED = 5,     /* Transfer, check or flash error; see result */
};

/* Who transfers the image; only that source may write to or abort it */
enum fw_update_source {
	FW_UPDATE_SRC_HOST,
	FW_UPDATE_SRC_WEB,
};

/* Longest version string of an MCUboot image ("255.255.65535+4294967295") */
#define FW_UPDATE_VERSION_LEN 25

struct fw_update_info {
	enum fw_update_state state;
	uint32_t size;     /* Image size announced at the start */
	uint32_t received; /* Bytes written so far */
	int result;        /* 0 or the negative errno value of the last failure */
	char version[FW_UPDATE_VERSION_LEN]; /* Version of the received image */
};

/** Log the state of the running image and release the flash caches. */
int fw_update_init(void);

/**
 * Start a transfer of size bytes with the given CRC-32 (IEEE 802.3).
 *
 * @retval -EBUSY  Stream running or another update in progress
 * @retval -EFBIG  Image larger than slot 1 allows
 */
int fw_update_begin(enum fw_update_source src, uint32_t size, uint32_t crc);

/**
 * Write the next chunk. offset must equal the number of bytes received so
 * far. Any error ends the transfer in FW_UPDATE_FAILED.
 */
int fw_update_write(enum fw_update_source src, uint32_t offset, const uint8_t *data, size_t len);

/**
 * Complete the transfer: flush, check the CRC and the MCUboot header and
 * ask for the confirmation on the front panel.
 */
int fw_update_finish(enum fw_update_source src);

/** Abort a transfer of src, e.g. when its connection ends. */
void fw_update_abort(enum fw_update_source src);

void fw_update_get_info(struct fw_update_info *info);

/**
 * Answer the confirmation (front panel or console). Accepting stops any
 * stream, marks slot 1 for a test boot and reboots shortly after.
 *
 * @retval -EPERM No update waits for a confirmation
 */
int fw_update_accept(void);
int fw_update_reject(void);

/**
 * Confirm the running image if it was installed as a test image. Called
 * when a host or a browser reaches the device: the new firmware has shown
 * that it can receive the next update. Without it MCUboot reverts to the
 * previous image at the next reset.
 */
void fw_update_image_ok(void);

/** false while the running image is a test image that may still revert */
bool fw_update_image_confirmed(void);

/** MCUboot image version of the running firmware ("0.1.0+0"), empty if unknown */
const char *fw_update_running_version(void);

/** Largest image that fits into slot 1 */
uint32_t fw_update_max_size(void);

const char *fw_update_state_str(enum fw_update_state state);

#endif /* PHENIX_FW_UPDATE_H_ */
