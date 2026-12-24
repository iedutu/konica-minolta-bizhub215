//
// bizhub 215 scanner protocol.  See scanner.h for the command summary.
//
// Hardware-verified on a bizhub 215 over USB (firmware as shipped in this
// unit): flatbed A4 at 150 and 300 dpi, gray and color.  The command family
// is the one implemented by SANE's magicolor backend; the parameter block
// layout is the 13-byte variant used by this model.
//
// Copyright 2026 The bizhub215-app authors.
// SPDX-License-Identifier: GPL-3.0-or-later
//

#include "scanner.h"
#include "usbio.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define CMD		0x03
#define CMD_START	0x08
#define CMD_ERROR	0x09
#define CMD_GEOMETRY	0x0b
#define CMD_PARAMS	0x0c
#define CMD_STATUS	0x0d
#define CMD_READ	0x0e

#define MAX_BLOCK	0xff00		// Largest data block the device sends
#define IO_TIMEOUT	5.0
#define FIRST_TIMEOUT	60.0		// First block: lamp warm-up and carriage start
#define DATA_TIMEOUT	30.0

struct km_scanner_s
{
  km_chan_t	chan;
  char		error[256];
};


static void
set_error(km_scanner_t *sc, const char *msg)
{
  snprintf(sc->error, sizeof(sc->error), "%s", msg);
}


//
// USB channel glue.
//

static ssize_t usb_write(void *ctx, const void *buf, size_t len, double timeout, bool *to) { return (km_usb_write((km_usb_t *)ctx, buf, len, timeout, to)); }
static ssize_t usb_read(void *ctx, void *buf, size_t len, double timeout, bool *to) { return (km_usb_read((km_usb_t *)ctx, buf, len, timeout, to)); }
static void    usb_close(void *ctx) { km_usb_close((km_usb_t *)ctx); }


//
// 'send_cmd()' - Send one command: 03 <cmd> <len LE32> <args>.
//

static bool
send_cmd(km_scanner_t *sc, unsigned char cmd, const unsigned char *args, size_t arglen, const unsigned char *args2, size_t arglen2)
{
  unsigned char	buf[64];
  size_t	len = 6 + arglen + (args2 ? 4 + arglen2 : 0);
  bool		timed_out;

  if (len > sizeof(buf))
  {
    set_error(sc, "Scanner command too long");
    return (false);
  }

  memset(buf, 0, sizeof(buf));
  buf[0] = CMD;
  buf[1] = cmd;
  buf[2] = (unsigned char)(arglen & 255);
  buf[3] = (unsigned char)((arglen >> 8) & 255);
  if (arglen && args)
    memcpy(buf + 6, args, arglen);
  if (args2)
  {
    buf[6 + arglen] = (unsigned char)(arglen2 & 255);
    memcpy(buf + 10 + arglen, args2, arglen2);
  }

  if (sc->chan.cmd_size)
    len = sc->chan.cmd_size;

  if ((sc->chan.write)(sc->chan.ctx, buf, len, IO_TIMEOUT, &timed_out) != (ssize_t)len)
  {
    set_error(sc, timed_out ? "Scanner did not accept the command (busy)" : "Unable to send command to the scanner");
    return (false);
  }

  return (true);
}


//
// 'read_reply()' - Read a reply of up to len bytes (one transfer).
//

static ssize_t
read_reply(km_scanner_t *sc, unsigned char *buf, size_t len, double timeout)
{
  unsigned char	tmp[512];
  bool		timed_out;
  ssize_t	n;

  // Always offer a full packet so a longer-than-expected reply can't overflow.
  if ((n = (sc->chan.read)(sc->chan.ctx, tmp, sizeof(tmp), timeout, &timed_out)) < 0)
  {
    set_error(sc, timed_out ? "Scanner did not answer" : "Unable to read from the scanner");
    return (-1);
  }

  if ((size_t)n > len)
    n = (ssize_t)len;
  memcpy(buf, tmp, (size_t)n);
  return (n);
}


//
// 'km_scanner_open_usb()' - Claim the scanner interface and sync with it.
//

km_scanner_t *
km_scanner_open_usb(const char *serial, char *err, size_t errlen)
{
  km_usb_t	*usb;
  km_scanner_t	*sc;

  if ((usb = km_usb_open(serial, KM_USB_IF_SCANNER, err, errlen)) == NULL)
    return (NULL);

  if ((sc = calloc(1, sizeof(km_scanner_t))) == NULL)
  {
    km_usb_close(usb);
    snprintf(err, errlen, "Out of memory");
    return (NULL);
  }

  sc->chan.ctx      = usb;
  sc->chan.write    = usb_write;
  sc->chan.read     = usb_read;
  sc->chan.close    = usb_close;
  sc->chan.cmd_size = 64;

  // A previous session may have left a reply queued, or the carriage may
  // still be returning from the last page: resynchronise first.
  if (!km_scanner_wait_ready(sc, 30.0))
  {
    snprintf(err, errlen, "%s", sc->error);
    km_scanner_close(sc);
    return (NULL);
  }

  return (sc);
}


void
km_scanner_close(km_scanner_t *sc)
{
  if (!sc)
    return;
  if (sc->chan.close)
    (sc->chan.close)(sc->chan.ctx);
  free(sc);
}


const char *
km_scanner_error(km_scanner_t *sc)
{
  return (sc ? sc->error : "");
}


//
// 'km_scanner_status()' - Request status.
//

bool
km_scanner_status(km_scanner_t *sc, unsigned char status[11])
{
  memset(status, 0, 11);
  if (!send_cmd(sc, CMD_STATUS, NULL, 11, NULL, 0))	// arg length = reply size
    return (false);
  return (read_reply(sc, status, 11, IO_TIMEOUT) == 11);
}


bool
km_scanner_adf_loaded(km_scanner_t *sc)
{
  unsigned char status[11];

  return (km_scanner_status(sc, status) && (status[1] & 1));
}


//
// 'km_scanner_wait_ready()' - Wait until the device takes commands again.
//
// After a page the device takes a status command but answers only once the
// carriage is home (about 7 s), and refuses further commands until that
// reply is read.  Alternate between draining and asking.
//

bool
km_scanner_wait_ready(km_scanner_t *sc, double timeout)
{
  unsigned char	status[11];
  double	waited = 0.0;
  bool		timed_out;
  unsigned char	tmp[512];

  // Drain anything already queued...
  while ((sc->chan.read)(sc->chan.ctx, tmp, sizeof(tmp), 0.2, &timed_out) > 0)
    ;

  while (waited < timeout)
  {
    unsigned char	buf[64];
    ssize_t		n;

    memset(buf, 0, sizeof(buf));
    buf[0] = CMD;
    buf[1] = CMD_STATUS;
    buf[2] = 11;

    n = (sc->chan.write)(sc->chan.ctx, buf, sc->chan.cmd_size ? sc->chan.cmd_size : 6, 2.0, &timed_out);
    if (n > 0)
    {
      if ((n = read_reply(sc, status, sizeof(status), timeout - waited > 2.0 ? timeout - waited : 2.0)) == 11)
        return (true);
    }
    else
    {
      // Busy: a queued reply should arrive once the carriage is home.
      while ((sc->chan.read)(sc->chan.ctx, tmp, sizeof(tmp), 2.0, &timed_out) > 0)
        ;
    }

    waited += 2.0;
  }

  set_error(sc, "Scanner is busy or not responding");
  return (false);
}


//
// 'km_scanner_start()' - Set parameters, read back geometry, start the scan.
//

bool
km_scanner_start(km_scanner_t *sc, const km_scan_params_t *p, km_scan_geometry_t *g)
{
  unsigned char	param[13], reply[8], arg[4], zero = 0;
  int		res_index;
  size_t	bpl;

  memset(g, 0, sizeof(*g));

  switch (p->resolution)
  {
    case 150 : res_index = 0; break;
    case 300 : res_index = 1; break;
    case 600 : res_index = 2; break;
    default :
        set_error(sc, "Unsupported scan resolution");
        return (false);
  }

  if (p->width_600 <= 0 || p->height_600 <= 0 || p->width_600 > 0xffff || p->height_600 > 0xffff)
  {
    set_error(sc, "Bad scan area");
    return (false);
  }

  memset(param, 0, sizeof(param));
  param[0]  = (unsigned char)res_index;
  param[1]  = (unsigned char)p->color;
  param[2]  = (unsigned char)(p->brightness >= 1 && p->brightness <= 9 ? p->brightness : 5);
  param[3]  = 0xff;			// Contrast: device default
  // bytes 4..7: window origin (always 0,0; cropping is done on the host)
  param[8]  = (unsigned char)(p->width_600 & 255);
  param[9]  = (unsigned char)(p->width_600 >> 8);
  param[10] = (unsigned char)(p->height_600 & 255);
  param[11] = (unsigned char)(p->height_600 >> 8);
  param[12] = (unsigned char)p->source;

  if (!send_cmd(sc, CMD_PARAMS, param, sizeof(param), NULL, 0))
    return (false);
  usleep(50000);

  if (!send_cmd(sc, CMD_GEOMETRY, NULL, 8, NULL, 0) || read_reply(sc, reply, 8, IO_TIMEOUT) != 8)
    return (false);

  g->data_pixels     = reply[0] | (reply[1] << 8);
  g->lines           = reply[2] | (reply[3] << 8);
  g->pixels_per_line = reply[4] | (reply[5] << 8);

  if (g->data_pixels <= 0 || g->lines <= 0 || g->pixels_per_line <= 0 || g->pixels_per_line > g->data_pixels || g->data_pixels > 16384 || g->lines > 16384)
  {
    set_error(sc, "Scanner rejected the scan settings");
    return (false);
  }

  if (p->color == KM_SCAN_LINEART)
    bpl = ((size_t)g->data_pixels + 7) / 8;
  else if (p->color == KM_SCAN_COLOR)
    bpl = (size_t)g->data_pixels * 3;
  else
    bpl = (size_t)g->data_pixels;

  g->scan_bytes_per_line = bpl;
  g->total_bytes         = bpl * (size_t)g->lines;

  if (g->total_bytes > 600u * 1024 * 1024)
  {
    set_error(sc, "Scan too large");
    return (false);
  }

  if (!send_cmd(sc, CMD_ERROR, NULL, 1, NULL, 0) || read_reply(sc, reply, 1, IO_TIMEOUT) != 1)
    return (false);
  if (reply[0] != 0)
  {
    set_error(sc, reply[0] == 0x01 ? "Paper jam in the document feeder" : reply[0] == 0x02 ? "Scanner cover is open" : reply[0] == 0x03 ? "Scanner is in use" : "Scanner reported an error");
    return (false);
  }

  arg[0] = (unsigned char)(g->total_bytes & 255);
  arg[1] = (unsigned char)((g->total_bytes >> 8) & 255);
  arg[2] = (unsigned char)((g->total_bytes >> 16) & 255);
  arg[3] = (unsigned char)((g->total_bytes >> 24) & 255);

  return (send_cmd(sc, CMD_START, arg, 4, &zero, 1));
}


//
// 'km_scanner_read_page()' - Read all image data of the current page.
//

unsigned char *
km_scanner_read_page(km_scanner_t *sc, const km_scan_geometry_t *g, km_scan_progress_cb_t cb, void *data)
{
  unsigned char	*img;
  size_t	got = 0, block;
  bool		first = true, keep = true;

  if ((img = malloc(g->total_bytes)) == NULL)
  {
    set_error(sc, "Out of memory");
    return (NULL);
  }

  // Whole lines per block, as large as the device allows.
  block = (MAX_BLOCK / g->scan_bytes_per_line) * g->scan_bytes_per_line;
  if (block == 0)
    block = g->scan_bytes_per_line;

  while (got < g->total_bytes)
  {
    size_t	want = g->total_bytes - got < block ? g->total_bytes - got : block;
    unsigned char arg[4], ack[512];
    size_t	avail, have;
    ssize_t	n;
    bool	timed_out;

    arg[0] = (unsigned char)(want & 255);
    arg[1] = (unsigned char)((want >> 8) & 255);
    arg[2] = (unsigned char)((want >> 16) & 255);
    arg[3] = (unsigned char)((want >> 24) & 255);

    if (!send_cmd(sc, CMD_READ, arg, 4, NULL, 0))
      goto fail;

    // 5-byte acknowledgement: status, available length (LE16), 2 unknown.
    if ((n = (sc->chan.read)(sc->chan.ctx, ack, sizeof(ack), first ? FIRST_TIMEOUT : DATA_TIMEOUT, &timed_out)) < 5)
    {
      set_error(sc, timed_out ? "Scanner stopped sending data" : "Short acknowledgement from the scanner");
      goto fail;
    }
    first = false;

    if (ack[0] != 0)
    {
      set_error(sc, "Scanner reported an error while scanning");
      goto fail;
    }

    avail = (size_t)ack[1] | ((size_t)ack[2] << 8);
    if (avail == 0 || avail > want)
    {
      set_error(sc, "Unexpected block size from the scanner");
      goto fail;
    }

    // Any bytes beyond the ack in the same transfer are image data.
    have = (size_t)n - 5;
    if (have > avail)
      have = avail;
    memcpy(img + got, ack + 5, have);

    while (have < avail)
    {
      size_t chunk = avail - have;

      if ((n = (sc->chan.read)(sc->chan.ctx, img + got + have, chunk, DATA_TIMEOUT, &timed_out)) <= 0)
      {
        set_error(sc, timed_out ? "Scanner stopped sending data" : "Unable to read image data");
        goto fail;
      }
      have += (size_t)n;
    }

    got += avail;

    if (keep && cb && !(cb)(got, g->total_bytes, data))
      keep = false;			// Keep draining so the device stays in sync
  }

  if (!keep)
  {
    free(img);
    set_error(sc, "Scan canceled");
    return (NULL);
  }

  return (img);

  fail:

  free(img);
  return (NULL);
}
