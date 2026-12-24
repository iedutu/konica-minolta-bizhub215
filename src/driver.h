//
// PAPPL printer driver for the bizhub 215 (GDI / JBIG over PJL).
//
// Copyright 2026 The bizhub215-app authors.
// SPDX-License-Identifier: GPL-3.0-or-later
//

#ifndef KM_DRIVER_H
#  define KM_DRIVER_H
#  include <pappl/pappl.h>

#  define KM_DRIVER_NAME	"km_bizhub215"
#  define KM_DRIVER_DESC	"KONICA MINOLTA bizhub 215"
#  define KM_DEVICE_ID		"MFG:KONICA MINOLTA;MDL:bizhub 215;CMD:GDI;CLS:PRINTER;"
#  define KM_USB_SCHEME		"km215usb"

extern bool	km_driver_cb(pappl_system_t *system, const char *driver_name, const char *device_uri, const char *device_id, pappl_pr_driver_data_t *data, ipp_t **attrs, void *cbdata);
extern const char *km_autoadd_cb(const char *device_info, const char *device_uri, const char *device_id, void *data);
extern void	km_register_device_scheme(void);

#endif // !KM_DRIVER_H
