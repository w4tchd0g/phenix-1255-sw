/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Phenix-1255 contributors
 *
 * HS USB host transport: vendor specific interface with one bulk endpoint
 * pair for the control channel and one for the sample channel. See
 * firmware/src/usb/_doc/usb.md.
 */

#ifndef PHENIX_TRANSPORT_USB_H_
#define PHENIX_TRANSPORT_USB_H_

#include <stdint.h>

/** Register the USB function and enable the USB device controller. */
int transport_usb_start(void);

/** Sample IN diagnostics since the USB session was opened. */
struct transport_usb_stats {
	/** RX packets not sent because every sample IN buffer was queued */
	uint32_t sample_in_full;
	/** Longest time queued sample IN data waited for the host to read it */
	uint32_t sample_in_max_wait_us;
};

void transport_usb_get_stats(struct transport_usb_stats *stats);

#endif /* PHENIX_TRANSPORT_USB_H_ */
