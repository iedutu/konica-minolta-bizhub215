//
// bizhub 215 scanner protocol (the "magicolor" 03-command family).
//
// Every command is   03 <cmd> <arglen LE32> <args...>
// sent as one 64-byte bulk OUT transfer on USB; replies come back on the
// scanner's second bulk IN pipe.  Commands used:
//
//   0d  request status      reply 11 bytes; byte 1 bit 0 = ADF has paper
//   0c  set parameters      13-byte block, no reply
//   0b  get geometry        reply 8 bytes: data px, lines, px/line, lines (LE16)
//   09  request error       reply 1 byte, 0 = OK
//   08  start scan          arg1 = total bytes (LE32), arg2 = 1 byte 00
//   0e  read data           arg = block length; reply 5-byte ack + data
//
// Never sent: 0a (abort) and 11 (session close).  On the sibling bizhub 206
// "11 01" wedges the bulk pipes until the copier is power-cycled.
//
// Copyright 2026 The bizhub215-app authors.
// SPDX-License-Identifier: GPL-3.0-or-later
//

#ifndef KM_SCANNER_H
#  define KM_SCANNER_H
#  include <stdbool.h>
#  include <stddef.h>
#  include <sys/types.h>

typedef enum km_scan_color_e
{
  KM_SCAN_LINEART = 0x00,		// 1 bit, 1 = black
  KM_SCAN_GRAY    = 0x02,		// 8 bit, 0 = black
  KM_SCAN_COLOR   = 0x03		// 8 bit RGB, line-planar from the device
} km_scan_color_t;

typedef enum km_scan_source_e
{
  KM_SCAN_PLATEN     = 0x00,
  KM_SCAN_ADF        = 0x01,
  KM_SCAN_ADF_DUPLEX = 0x02
} km_scan_source_t;

typedef struct km_scan_params_s
{
  int			resolution;	// 150, 300 or 600 dpi
  km_scan_color_t	color;
  km_scan_source_t	source;
  int			brightness;	// 1..9, 5 = normal
  int			width_600;	// Scan window in 1/600 inch from the origin
  int			height_600;
} km_scan_params_t;

typedef struct km_scan_geometry_s
{
  int		data_pixels;		// Pixels per line sent by the device (padded)
  int		lines;			// Lines in the image
  int		pixels_per_line;	// Useful pixels per line
  size_t	scan_bytes_per_line;	// Bytes per line sent by the device
  size_t	total_bytes;		// Total image bytes
} km_scan_geometry_t;

// Byte transport for the scanner channel (USB today; network later).
typedef struct km_chan_s
{
  void		*ctx;
  ssize_t	(*write)(void *ctx, const void *buf, size_t len, double timeout, bool *timed_out);
  ssize_t	(*read)(void *ctx, void *buf, size_t len, double timeout, bool *timed_out);
  void		(*close)(void *ctx);
  size_t	cmd_size;		// Fixed command transfer size (64 on USB), 0 = exact
} km_chan_t;

typedef struct km_scanner_s km_scanner_t;

// Open the scanner on USB (serial NULL = first copier found).
extern km_scanner_t	*km_scanner_open_usb(const char *serial, char *err, size_t errlen);
extern void		km_scanner_close(km_scanner_t *sc);

// 11-byte status; returns false on I/O failure.
extern bool		km_scanner_status(km_scanner_t *sc, unsigned char status[11]);
extern bool		km_scanner_adf_loaded(km_scanner_t *sc);

// Begin one page.  Fills in the geometry the device chose.
extern bool		km_scanner_start(km_scanner_t *sc, const km_scan_params_t *params, km_scan_geometry_t *geom);

// Read the whole page into a newly allocated buffer of geom->total_bytes.
// The progress callback (may be NULL) gets the bytes read so far; returning
// false from it stops reading (the page is then drained and discarded).
typedef bool (*km_scan_progress_cb_t)(size_t done, size_t total, void *data);
extern unsigned char	*km_scanner_read_page(km_scanner_t *sc, const km_scan_geometry_t *geom, km_scan_progress_cb_t cb, void *data);

// Wait until the device answers again after a page (head return ~7 s).
extern bool		km_scanner_wait_ready(km_scanner_t *sc, double timeout);

extern const char	*km_scanner_error(km_scanner_t *sc);

#endif // !KM_SCANNER_H
