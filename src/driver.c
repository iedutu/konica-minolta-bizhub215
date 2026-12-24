//
// PAPPL printer driver for the KONICA MINOLTA bizhub 215.
//
// The copier has no PostScript/PCL interpreter; it takes Konica's "GDI"
// format: a PJL envelope with one JBIG-compressed 1-bit image per page.
//
//   ESC%-12345X@PJL
//   @PJL SET DRIVERTYPE=GDI / COMPRESS=JBIG / USERNAME=... / COVER, HOLD, SECTION=OFF
//   per page:
//     @PJL SET MEDIATYPE, MEDIASOURCE, PAGESTATUS=START, ORIENTATION, COPIES,
//              QTY, DUPLEX[, BINDING], RESOLUTION, PAPERWIDTH, PAPERLENGTH, PAPER
//     @PJL SET IMAGELEN=<n>  + n bytes of JBIG (BIH + one stripe), n <= 32 KiB
//     ...
//     @PJL SET PAGESTATUS=END
//   @PJL EOJ
//   ESC%-12345X
//
// In 2-sided jobs the back of each sheet is sent rotated 180 degrees for
// both long- and short-edge binding (checked on paper with this copier).
//
// Macs send pages as PWG/Apple raster; PAPPL dithers them to 1 bit before
// they reach this driver, so the driver only packs and compresses.
//
// Copyright 2026 The bizhub215-app authors.
// Based on bizhub-gdi, Copyright 2026 Mingtian Yang.
// SPDX-License-Identifier: GPL-3.0-or-later
//

#include "driver.h"
#include "usbio.h"
#include "../vendor/jbigkit/jbig.h"
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <CoreFoundation/CoreFoundation.h>

#define IMAGE_CHUNK	0x8000		// Largest IMAGELEN block


//
// Media the copier accepts (portrait sizes).  PAPER names come from the
// Konica GDI driver family; sizes other than A4 have not been printed on
// this unit yet.
//

typedef struct
{
  const char	*pwg;			// PWG self-describing media name
  const char	*paper;			// PJL PAPER value
} km_media_t;

static const km_media_t km_media[] =
{
  { "iso_a3_297x420mm",		"A3" },
  { "iso_a4_210x297mm",		"A4" },
  { "iso_a5_148x210mm",		"A5" },
  { "iso_a6_105x148mm",		"A6" },
  { "jis_b4_257x364mm",		"JISB4" },
  { "jis_b5_182x257mm",		"JISB5" },
  { "na_ledger_11x17in",	"LEDGER" },
  { "na_legal_8.5x14in",	"LEGAL" },
  { "na_letter_8.5x11in",	"LETTER" },
  { "na_executive_7.25x10.5in",	"EXECUTIVE" },
  { "na_invoice_5.5x8.5in",	"INVOICE" },
  { "na_number-10_4.125x9.5in",	"COM10" }
};

typedef struct
{
  const char	*pwg;			// PWG media-source
  const char	*pjl;			// PJL MEDIASOURCE value
} km_source_t;

static const km_source_t km_sources[] =
{
  { "auto",		"AUTO" },
  { "tray-1",		"TRAY1" },
  { "tray-2",		"TRAY2" },		// optional paper feed unit
  { "by-pass-tray",	"MANUALFEED" }
};

typedef struct
{
  const char	*pwg;			// PWG media-type
  const char	*pjl;			// PJL MEDIATYPE value
} km_type_t;

static const km_type_t km_types[] =
{
  { "stationery",		"PLAIN" },
  { "stationery-recycled",	"RECYCLE" },
  { "stationery-heavyweight",	"CARDONE" },	// Thick 1
  { "cardstock",		"CARDTWO" },	// Thick 2
  { "transparency",		"TRANSPARENCY" },
  { "envelope",			"ENVELOPE" }
};


//
// Per-job state.
//

typedef struct km_job_s
{
  unsigned char	*bitmap;		// Current page, whole sheet, 1 = black
  size_t	bpl;			// Bytes per line of the bitmap
  unsigned	width, height;		// Sheet size in pixels
  unsigned	page;			// Pages started so far
  bool		rotate;			// Back side of a duplex sheet
} km_job_t;


//
// Local functions...
//

static bool	km_rendjob(pappl_job_t *job, pappl_pr_options_t *options, pappl_device_t *device);
static bool	km_rendpage(pappl_job_t *job, pappl_pr_options_t *options, pappl_device_t *device, unsigned page);
static bool	km_rstartjob(pappl_job_t *job, pappl_pr_options_t *options, pappl_device_t *device);
static bool	km_rstartpage(pappl_job_t *job, pappl_pr_options_t *options, pappl_device_t *device, unsigned page);
static bool	km_rwriteline(pappl_job_t *job, pappl_pr_options_t *options, pappl_device_t *device, unsigned y, const unsigned char *line);
static bool	km_status(pappl_printer_t *printer);
static bool	km_printfile(pappl_job_t *job, pappl_pr_options_t *options, pappl_device_t *device);

static bool	usb_list(pappl_device_cb_t cb, void *data, pappl_deverror_cb_t err_cb, void *err_data);
static bool	usb_open(pappl_device_t *device, const char *device_uri, const char *name);
static void	usb_close(pappl_device_t *device);
static ssize_t	usb_read(pappl_device_t *device, void *buffer, size_t bytes);
static ssize_t	usb_write(pappl_device_t *device, const void *buffer, size_t bytes);
static pappl_preason_t usb_status(pappl_device_t *device);
static char	*usb_getid(pappl_device_t *device, char *buffer, size_t bufsize);


//
// 'km_driver_cb()' - Fill in the printer capabilities.
//

bool
km_driver_cb(pappl_system_t *system, const char *driver_name, const char *device_uri, const char *device_id, pappl_pr_driver_data_t *d, ipp_t **attrs, void *cbdata)
{
  size_t	i;

  (void)device_uri;
  (void)device_id;
  (void)attrs;
  (void)cbdata;

  if (strcmp(driver_name, KM_DRIVER_NAME))
  {
    papplLog(system, PAPPL_LOGLEVEL_ERROR, "Unknown driver '%s'.", driver_name);
    return (false);
  }

  papplCopyString(d->make_and_model, KM_DRIVER_DESC, sizeof(d->make_and_model));

  d->printfile_cb  = km_printfile;
  d->rendjob_cb    = km_rendjob;
  d->rendpage_cb   = km_rendpage;
  d->rstartjob_cb  = km_rstartjob;
  d->rstartpage_cb = km_rstartpage;
  d->rwriteline_cb = km_rwriteline;
  d->status_cb     = km_status;

  // Printer icons (shown by macOS in the print dialog and Printers settings),
  // from the app bundle's Resources folder.
  {
    static const char	*names[3] = { "printer-48.png", "printer-128.png", "printer-512.png" };
    char		resdir[1024] = "";
    CFURLRef		url = CFBundleCopyResourcesDirectoryURL(CFBundleGetMainBundle());

    if (url)
    {
      if (!CFURLGetFileSystemRepresentation(url, true, (UInt8 *)resdir, sizeof(resdir)))
        resdir[0] = '\0';
      CFRelease(url);
    }

    for (int i = 0; i < 3 && resdir[0]; i ++)
    {
      char path[1280];

      snprintf(path, sizeof(path), "%s/%s", resdir, names[i]);
      if (!access(path, R_OK))
        papplCopyString(d->icons[i].filename, path, sizeof(d->icons[i].filename));
    }
  }

  // Native format: the copier's own GDI stream, for pass-through of jobs
  // that were already rendered for this copier.  Everything else is raster.
  d->format = "application/vnd.konica-minolta-gdi";

  d->kind            = PAPPL_KIND_DOCUMENT | PAPPL_KIND_ENVELOPE;
  d->ppm             = 21;
  d->color_supported = PAPPL_COLOR_MODE_AUTO | PAPPL_COLOR_MODE_MONOCHROME | PAPPL_COLOR_MODE_BI_LEVEL;
  d->color_default   = PAPPL_COLOR_MODE_MONOCHROME;
  d->content_default = PAPPL_CONTENT_AUTO;
  d->quality_default = IPP_QUALITY_NORMAL;
  d->scaling_default = PAPPL_SCALING_AUTO;
  d->orient_default  = IPP_ORIENT_NONE;

  d->raster_types      = PAPPL_PWG_RASTER_TYPE_BLACK_1 | PAPPL_PWG_RASTER_TYPE_BLACK_8 | PAPPL_PWG_RASTER_TYPE_SGRAY_8;
  d->force_raster_type = PAPPL_PWG_RASTER_TYPE_BLACK_1;

  d->num_resolution  = 1;
  d->x_resolution[0] = 600;
  d->y_resolution[0] = 600;
  d->x_default       = 600;
  d->y_default       = 600;

  // The copier cannot print to the edge; 1/6 inch all round.
  d->left_right = 423;
  d->bottom_top = 423;

  d->num_media = (int)(sizeof(km_media) / sizeof(km_media[0]));
  for (i = 0; i < sizeof(km_media) / sizeof(km_media[0]); i ++)
    d->media[i] = km_media[i].pwg;

  d->num_source = (int)(sizeof(km_sources) / sizeof(km_sources[0]));
  for (i = 0; i < sizeof(km_sources) / sizeof(km_sources[0]); i ++)
    d->source[i] = km_sources[i].pwg;

  d->num_type = (int)(sizeof(km_types) / sizeof(km_types[0]));
  for (i = 0; i < sizeof(km_types) / sizeof(km_types[0]); i ++)
    d->type[i] = km_types[i].pwg;

  // Default and loaded media: the locale's default size (A4 or Letter).
  const char *defsize = papplLocGetDefaultMediaSizeName();
  bool known = false;

  for (i = 0; i < sizeof(km_media) / sizeof(km_media[0]); i ++)
    if (!strcmp(defsize, km_media[i].pwg))
      known = true;
  if (!known)
    defsize = "iso_a4_210x297mm";

  for (i = 0; i < (size_t)d->num_source; i ++)
  {
    pwg_media_t *pwg = pwgMediaForPWG(defsize);

    papplCopyString(d->media_ready[i].size_name, defsize, sizeof(d->media_ready[i].size_name));
    papplCopyString(d->media_ready[i].source, d->source[i], sizeof(d->media_ready[i].source));
    papplCopyString(d->media_ready[i].type, "stationery", sizeof(d->media_ready[i].type));
    d->media_ready[i].size_width    = pwg ? pwg->width : 21000;
    d->media_ready[i].size_length   = pwg ? pwg->length : 29700;
    d->media_ready[i].left_margin   = d->media_ready[i].right_margin = d->left_right;
    d->media_ready[i].bottom_margin = d->media_ready[i].top_margin   = d->bottom_top;
  }
  d->media_default = d->media_ready[0];

  // 2-sided printing: the copier wants back sides rotated, which this driver
  // does itself, so clients send normal pages.
  d->duplex          = PAPPL_DUPLEX_NORMAL;
  d->sides_supported = PAPPL_SIDES_ONE_SIDED | PAPPL_SIDES_TWO_SIDED_LONG_EDGE | PAPPL_SIDES_TWO_SIDED_SHORT_EDGE;
  d->sides_default   = PAPPL_SIDES_ONE_SIDED;

  d->num_bin     = 1;
  d->bin[0]      = "face-down";
  d->bin_default = 0;

  d->identify_supported = PAPPL_IDENTIFY_ACTIONS_NONE;
  d->identify_default   = PAPPL_IDENTIFY_ACTIONS_NONE;

  return (true);
}


//
// 'km_autoadd_cb()' - Pick the driver for a discovered device.
//

const char *
km_autoadd_cb(const char *device_info, const char *device_uri, const char *device_id, void *data)
{
  (void)device_info;
  (void)data;

  if ((device_uri && !strncmp(device_uri, KM_USB_SCHEME "://", strlen(KM_USB_SCHEME) + 3)) || (device_id && strstr(device_id, "MFG:KONICA MINOLTA;") && (strstr(device_id, "MDL:215;") || strstr(device_id, "MDL:bizhub 215;"))))
    return (KM_DRIVER_NAME);

  return (NULL);
}


//
// Lookup helpers.
//

static const char *
paper_for(const pappl_pr_options_t *o)
{
  size_t i;

  for (i = 0; i < sizeof(km_media) / sizeof(km_media[0]); i ++)
    if (!strcmp(o->media.size_name, km_media[i].pwg))
      return (km_media[i].paper);

  return ("A4");
}


static const char *
source_for(const pappl_pr_options_t *o)
{
  size_t i;

  for (i = 0; i < sizeof(km_sources) / sizeof(km_sources[0]); i ++)
    if (!strcmp(o->media.source, km_sources[i].pwg))
      return (km_sources[i].pjl);

  return ("AUTO");
}


static const char *
type_for(const pappl_pr_options_t *o)
{
  size_t i;

  for (i = 0; i < sizeof(km_types) / sizeof(km_types[0]); i ++)
    if (!strcmp(o->media.type, km_types[i].pwg))
      return (km_types[i].pjl);

  return ("PLAIN");
}


//
// 'km_rstartjob()' - Start a job.
//

static bool
km_rstartjob(pappl_job_t *job, pappl_pr_options_t *options, pappl_device_t *device)
{
  km_job_t *kj = calloc(1, sizeof(km_job_t));

  (void)options;

  if (!kj)
    return (false);

  papplJobSetData(job, kj);

  // The copier needs a non-empty plain-ASCII user name; the account name is
  // not sent to it.
  papplDevicePrintf(device, "\033%%-12345X@PJL\r\n"
                            "@PJL SET DRIVERTYPE=GDI\r\n"
                            "@PJL SET COMPRESS=JBIG\r\n"
                            "@PJL SET USERNAME=mac\r\n"
                            "@PJL SET COVER=OFF\r\n"
                            "@PJL SET HOLD=OFF\r\n"
                            "@PJL SET SECTION=OFF\r\n");
  return (true);
}


//
// 'km_rstartpage()' - Start a page: allocate the sheet bitmap.
//

static bool
km_rstartpage(pappl_job_t *job, pappl_pr_options_t *options, pappl_device_t *device, unsigned page)
{
  km_job_t	*kj = (km_job_t *)papplJobGetData(job);
  unsigned	w = options->header.cupsWidth, h = options->header.cupsHeight;

  (void)device;
  (void)page;

  // A4 at 600 dpi was confirmed on paper as exactly 4960 x 7016 pixels.
  if (options->header.HWResolution[0] == 600 && options->header.HWResolution[1] == 600 && !strcmp(paper_for(options), "A4"))
  {
    w = 4960;
    h = 7016;
  }

  if (w == 0 || h == 0 || w > 20000 || h > 20000)
  {
    papplLogJob(job, PAPPL_LOGLEVEL_ERROR, "Bad page size %ux%u.", w, h);
    return (false);
  }

  kj->width  = w;
  kj->height = h;
  kj->bpl    = (w + 7) / 8;
  kj->page ++;
  kj->rotate = options->sides != PAPPL_SIDES_ONE_SIDED && (kj->page % 2) == 0;

  free(kj->bitmap);
  if ((kj->bitmap = calloc(kj->bpl, h)) == NULL)
  {
    papplLogJob(job, PAPPL_LOGLEVEL_ERROR, "Out of memory for a %ux%u page.", w, h);
    return (false);
  }

  return (true);
}


//
// 'km_rwriteline()' - Store one 1-bit line (1 = black).
//

static bool
km_rwriteline(pappl_job_t *job, pappl_pr_options_t *options, pappl_device_t *device, unsigned y, const unsigned char *line)
{
  km_job_t	*kj = (km_job_t *)papplJobGetData(job);
  size_t	inbytes = options->header.cupsBytesPerLine;
  unsigned	inwidth = options->header.cupsWidth;

  (void)device;

  if (!kj->bitmap || y >= kj->height)
    return (true);			// Rows past the sheet are dropped

  if (inwidth > kj->width)
    inwidth = kj->width;

  if (!kj->rotate)
  {
    memcpy(kj->bitmap + (size_t)y * kj->bpl, line, inbytes < kj->bpl ? inbytes : kj->bpl);

    // Clear pad bits past the sheet width.
    if (inwidth < kj->bpl * 8 && (inwidth & 7))
      kj->bitmap[(size_t)y * kj->bpl + inwidth / 8] &= (unsigned char)(0xff00 >> (inwidth & 7));
  }
  else
  {
    // Back of a duplex sheet: rotate 180 degrees.
    unsigned char	*row = kj->bitmap + (size_t)(kj->height - 1 - y) * kj->bpl;
    unsigned		x;

    for (x = 0; x < inwidth; x ++)
    {
      if (line[x >> 3] & (0x80 >> (x & 7)))
      {
        unsigned sx = kj->width - 1 - x;
        row[sx >> 3] |= (unsigned char)(0x80 >> (sx & 7));
      }
    }
  }

  return (true);
}


//
// JBIG output collector.
//

typedef struct { unsigned char *data; size_t len, cap; bool failed; } jbig_buf_t;

static void
jbig_out(unsigned char *start, size_t len, void *file)
{
  jbig_buf_t *b = (jbig_buf_t *)file;

  if (b->failed)
    return;

  if (b->len + len > b->cap)
  {
    size_t	cap  = (b->len + len) * 2;
    unsigned char *data = realloc(b->data, cap);

    if (!data)
    {
      b->failed = true;
      return;
    }
    b->data = data;
    b->cap  = cap;
  }

  memcpy(b->data + b->len, start, len);
  b->len += len;
}


//
// 'km_rendpage()' - Compress and send a page.
//

static bool
km_rendpage(pappl_job_t *job, pappl_pr_options_t *options, pappl_device_t *device, unsigned page)
{
  km_job_t		*kj = (km_job_t *)papplJobGetData(job);
  struct jbg_enc_state	se;
  unsigned char		*planes[1];
  jbig_buf_t		bie = { NULL, 0, 0, false };
  size_t		off;

  (void)page;

  if (!kj->bitmap)
    return (false);

  // One stripe covering the whole page (L0 = height), no resolution
  // reduction, LRLTWO + TPBON, as the copier's own driver sends.
  planes[0] = kj->bitmap;
  jbg_enc_init(&se, kj->width, kj->height, 1, planes, jbig_out, &bie);
  jbg_enc_layers(&se, 0);
  jbg_enc_options(&se, JBG_ILEAVE | JBG_SMID, JBG_LRLTWO | JBG_TPBON, kj->height, 0, -1);
  jbg_enc_out(&se);
  jbg_enc_free(&se);

  free(kj->bitmap);
  kj->bitmap = NULL;

  if (bie.failed)
  {
    free(bie.data);
    papplLogJob(job, PAPPL_LOGLEVEL_ERROR, "Out of memory while compressing page.");
    return (false);
  }

  papplDevicePrintf(device, "@PJL SET MEDIATYPE=%s\r\n"
                            "@PJL SET MEDIASOURCE=%s\r\n"
                            "@PJL SET PAGESTATUS=START\r\n"
                            "@PJL SET ORIENTATION=PORTRAIT\r\n"
                            "@PJL SET COPIES=1\r\n"
                            "@PJL SET QTY=1\r\n",
                    type_for(options), source_for(options));

  if (options->sides == PAPPL_SIDES_ONE_SIDED)
    papplDevicePuts(device, "@PJL SET DUPLEX=OFF\r\n");
  else
    papplDevicePrintf(device, "@PJL SET DUPLEX=ON\r\n@PJL SET BINDING=%s\r\n", options->sides == PAPPL_SIDES_TWO_SIDED_SHORT_EDGE ? "SHORTEDGE" : "LONGEDGE");

  papplDevicePrintf(device, "@PJL SET RESOLUTION=%d\r\n"
                            "@PJL SET PAPERWIDTH=%u\r\n"
                            "@PJL SET PAPERLENGTH=%u\r\n"
                            "@PJL SET PAPER=%s\r\n",
                    options->header.HWResolution[0], kj->width, kj->height, paper_for(options));

  for (off = 0; off < bie.len; off += IMAGE_CHUNK)
  {
    size_t n = bie.len - off < IMAGE_CHUNK ? bie.len - off : IMAGE_CHUNK;

    papplDevicePrintf(device, "@PJL SET IMAGELEN=%zu\r\n", n);
    papplDeviceWrite(device, bie.data + off, n);
  }

  papplDevicePuts(device, "@PJL SET PAGESTATUS=END\r\n");
  papplDeviceFlush(device);

  papplLogJob(job, PAPPL_LOGLEVEL_INFO, "Page %u: %ux%u at %d dpi, %s, %lu bytes JBIG%s.", kj->page, kj->width, kj->height, (int)options->header.HWResolution[0], paper_for(options), (unsigned long)bie.len, kj->rotate ? ", back side" : "");

  free(bie.data);
  return (true);
}


//
// 'km_rendjob()' - Finish a job.
//

static bool
km_rendjob(pappl_job_t *job, pappl_pr_options_t *options, pappl_device_t *device)
{
  km_job_t *kj = (km_job_t *)papplJobGetData(job);

  (void)options;

  papplDevicePuts(device, "@PJL EOJ\r\n\033%-12345X\r\n");
  papplDeviceFlush(device);

  if (kj)
  {
    free(kj->bitmap);
    free(kj);
  }
  papplJobSetData(job, NULL);
  return (true);
}


//
// 'km_printfile()' - Send a job already in the copier's GDI format.
//

static bool
km_printfile(pappl_job_t *job, pappl_pr_options_t *options, pappl_device_t *device)
{
  int		fd;
  char		buffer[65536];
  ssize_t	n;
  const char	*filename = papplJobGetFilename(job);

  (void)options;

  if ((fd = open(filename, O_RDONLY)) < 0)
  {
    papplLogJob(job, PAPPL_LOGLEVEL_ERROR, "Unable to open '%s': %s", filename, strerror(errno));
    return (false);
  }

  while ((n = read(fd, buffer, sizeof(buffer))) > 0)
  {
    if (papplDeviceWrite(device, buffer, (size_t)n) < 0)
    {
      close(fd);
      return (false);
    }
  }

  close(fd);
  papplDeviceFlush(device);
  return (true);
}


//
// 'km_status()' - Update printer-state-reasons from the copier.
//

static bool
km_status(pappl_printer_t *printer)
{
  pappl_device_t	*device;
  pappl_preason_t	reasons;

  // Only when idle; during a job the device is busy and PAPPL keeps its own state.
  if (papplPrinterGetState(printer) != IPP_PSTATE_IDLE)
    return (true);

  if ((device = papplPrinterOpenDevice(printer)) == NULL)
  {
    papplPrinterSetReasons(printer, PAPPL_PREASON_OFFLINE, PAPPL_PREASON_DEVICE_STATUS & ~PAPPL_PREASON_OFFLINE);
    return (true);
  }

  reasons = papplDeviceGetStatus(device);
  papplPrinterCloseDevice(printer);

  papplPrinterSetReasons(printer, reasons, PAPPL_PREASON_DEVICE_STATUS & ~reasons);
  return (true);
}


//
// USB device scheme: km215usb://<serial>
//

typedef struct
{
  km_usb_t	*usb;
  char		serial[64];
} km_dev_t;


void
km_register_device_scheme(void)
{
  papplDeviceAddScheme(KM_USB_SCHEME, PAPPL_DEVTYPE_CUSTOM_LOCAL, usb_list, usb_open, usb_close, usb_read, usb_write, usb_status, usb_getid);
}


static bool
usb_list(pappl_device_cb_t cb, void *data, pappl_deverror_cb_t err_cb, void *err_data)
{
  km_usb_info_t	info[8];
  int		i, count = km_usb_list(info, 8);

  (void)err_cb;
  (void)err_data;

  for (i = 0; i < count; i ++)
  {
    char uri[256], name[256];

    snprintf(uri, sizeof(uri), KM_USB_SCHEME "://%s", info[i].serial);
    snprintf(name, sizeof(name), "KONICA MINOLTA bizhub 215 (USB %s)", info[i].serial);

    if ((cb)(name, uri, KM_DEVICE_ID, data))
      return (true);
  }

  return (false);
}


static bool
usb_open(pappl_device_t *device, const char *device_uri, const char *name)
{
  km_dev_t	*dev;
  char		err[256];
  const char	*serial = device_uri + strlen(KM_USB_SCHEME) + 3;

  (void)name;

  if ((dev = calloc(1, sizeof(km_dev_t))) == NULL)
    return (false);

  // km215usb://SERIAL (empty = first copier on the bus)
  papplCopyString(dev->serial, serial, sizeof(dev->serial));
  dev->serial[strcspn(dev->serial, "/?")] = '\0';

  if ((dev->usb = km_usb_open(dev->serial[0] ? dev->serial : NULL, KM_USB_IF_PRINTER, err, sizeof(err))) == NULL)
  {
    papplDeviceError(device, "%s", err);
    free(dev);
    return (false);
  }

  papplDeviceSetData(device, dev);
  return (true);
}


static void
usb_close(pappl_device_t *device)
{
  km_dev_t *dev = (km_dev_t *)papplDeviceGetData(device);

  if (dev)
  {
    km_usb_close(dev->usb);
    free(dev);
  }
}


static ssize_t
usb_read(pappl_device_t *device, void *buffer, size_t bytes)
{
  km_dev_t	*dev = (km_dev_t *)papplDeviceGetData(device);
  bool		timed_out;
  ssize_t	n = km_usb_read(dev->usb, buffer, bytes, 1.0, &timed_out);

  return (n < 0 && timed_out ? 0 : n);
}


static ssize_t
usb_write(pappl_device_t *device, const void *buffer, size_t bytes)
{
  km_dev_t	*dev = (km_dev_t *)papplDeviceGetData(device);
  const unsigned char *ptr = (const unsigned char *)buffer;
  size_t	left = bytes;

  // No timeout: the copier holds the pipe while it warms up or waits for
  // paper; canceling the job closes the device, which ends the transfer.
  while (left > 0)
  {
    size_t	chunk = left > 65536 ? 65536 : left;
    ssize_t	n = km_usb_write(dev->usb, ptr, chunk, 0.0, NULL);

    if (n <= 0)
    {
      papplDeviceError(device, "%s", km_usb_error(dev->usb));
      return (-1);
    }

    ptr  += n;
    left -= (size_t)n;
  }

  return ((ssize_t)bytes);
}


static pappl_preason_t
usb_status(pappl_device_t *device)
{
  km_dev_t	*dev = (km_dev_t *)papplDeviceGetData(device);
  int		st = km_usb_port_status(dev->usb);
  pappl_preason_t reasons = PAPPL_PREASON_NONE;

  if (st < 0)
    return (PAPPL_PREASON_NONE);

  // Bit 5 ("paper empty") is set by the bizhub 215 even with all trays full,
  // so it is ignored; paper-out shows on the copier's own panel.
  if (!(st & 0x08))
    reasons |= PAPPL_PREASON_OTHER;
  if (!(st & 0x10))
    reasons |= PAPPL_PREASON_OFFLINE;

  return (reasons);
}


static char *
usb_getid(pappl_device_t *device, char *buffer, size_t bufsize)
{
  km_dev_t *dev = (km_dev_t *)papplDeviceGetData(device);

  if (!km_usb_device_id(dev->usb, buffer, bufsize))
    papplCopyString(buffer, KM_DEVICE_ID, bufsize);

  return (buffer);
}
