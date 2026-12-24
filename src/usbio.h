//
// USB transport for the bizhub 215, built on Apple's IOUSBHost framework.
//
// The copier exposes three interfaces:
//   0  vendor-specific scanner channel   (bulk OUT 0x03, bulk IN 0x84/0x85, intr IN 0x87)
//   1  USB printer class, bidirectional  (bulk OUT 0x01, bulk IN 0x82)
//   2  USB printer class, FAX            (bulk OUT 0x06)  -- not used
//
// Each interface is claimed only while a job or scan runs and released
// afterwards, so the copier stays usable by other software in between.
//
// Copyright 2026 The bizhub215-app authors.
// SPDX-License-Identifier: GPL-3.0-or-later
//

#ifndef KM_USBIO_H
#  define KM_USBIO_H
#  include <stdbool.h>
#  include <stddef.h>
#  include <sys/types.h>
#  ifdef __cplusplus
extern "C" {
#  endif

#  define KM_USB_VENDOR_ID	0x132b		// KONICA MINOLTA
#  define KM_USB_PRODUCT_ID	0x20cb		// bizhub 215

#  define KM_USB_IF_SCANNER	0
#  define KM_USB_IF_PRINTER	1

typedef struct km_usb_s km_usb_t;

typedef struct km_usb_info_s		// Copier found on the bus
{
  char	serial[64];			// USB serial number (also the copier's serial)
  char	product[128];			// USB product string
} km_usb_info_t;

// Find attached bizhub 215 copiers; returns the number found (up to max).
extern int	km_usb_list(km_usb_info_t *info, int max);

// Claim one interface of the copier with the given serial (NULL = first one).
extern km_usb_t	*km_usb_open(const char *serial, int interface_number, char *err, size_t errlen);
extern void	km_usb_close(km_usb_t *usb);

// One bulk transfer.  Returns bytes transferred, or -1 on error/timeout
// (a timeout is reported with *timed_out set when the pointer is not NULL).
extern ssize_t	km_usb_write(km_usb_t *usb, const void *buf, size_t len, double timeout, bool *timed_out);
extern ssize_t	km_usb_read(km_usb_t *usb, void *buf, size_t len, double timeout, bool *timed_out);

// IEEE-1284 device ID (printer interface only); returns false if unavailable.
extern bool	km_usb_device_id(km_usb_t *usb, char *buf, size_t bufsize);

// USB printer-class port status (printer interface only): bit 5 = paper
// empty, bit 4 = selected, bit 3 = no error.  Returns -1 if unavailable.
extern int	km_usb_port_status(km_usb_t *usb);

// Last error text for the handle.
extern const char *km_usb_error(km_usb_t *usb);

#  ifdef __cplusplus
}
#  endif
#endif // !KM_USBIO_H
