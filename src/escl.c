//
// eSCL server for the bizhub 215 scanner.
//
// Endpoints (eSCL 2.63 / Mopria Scan):
//
//   GET    /eSCL/ScannerCapabilities
//   GET    /eSCL/ScannerStatus
//   POST   /eSCL/ScanJobs                      -> 201 Created, Location: job URI
//   GET    /eSCL/ScanJobs/<id>/NextDocument    -> one page, 404 when done
//   GET    /eSCL/ScanJobs/<id>/ScanImageInfo
//   DELETE /eSCL/ScanJobs/<id>                 -> cancel
//
// The listener binds to the loopback addresses only and the Bonjour record
// is registered for this Mac only (kDNSServiceInterfaceIndexLocalOnly), so
// the scanner is never offered to other computers on the network.
//
// Copyright 2026 The bizhub215-app authors.
// SPDX-License-Identifier: GPL-3.0-or-later
//

#include "escl.h"
#include "scanner.h"
#include "imageout.h"

#include <cups/cups.h>
#include <cups/http.h>
#include <dispatch/dispatch.h>
#include <dns_sd.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
#include <uuid/uuid.h>

#pragma clang diagnostic ignored "-Wdeprecated-declarations"


//
// Limits of the hardware (bizhub 215 platen: A3 / Ledger, 297 x 431.8 mm).
//

#define MAX_WIDTH_300	3508		// 297 mm in 1/300 inch
#define MAX_HEIGHT_300	5100		// 17 in
#define MIN_SIZE_300	16
#define MAX_JOBS	8		// Jobs kept for status
#define DOC_WAIT	180		// Seconds NextDocument waits for a page


//
// Types...
//

typedef enum
{
  JOB_PENDING,
  JOB_PROCESSING,
  JOB_COMPLETED,
  JOB_CANCELED,
  JOB_ABORTED
} job_state_t;

typedef struct doc_s			// One encoded page
{
  struct doc_s	*next;
  unsigned char	*data;
  size_t	length;
  int		width, height, bytes_per_line;
} doc_t;

typedef struct job_s
{
  struct job_s	*next;
  char		uuid[40];
  job_state_t	state;
  char		reason[64];		// JobStateReason
  time_t	created;
  int		images_done, images_to_transfer;
  bool		cancel;			// Cancel requested

  // Settings...
  km_scan_source_t	source;
  km_scan_color_t	color;
  int			dpi;
  int			x, y, w, h;	// Region in 1/300 inch
  km_image_format_t	format;
  int			quality;

  doc_t		*docs, *last_doc;	// Pages ready for transfer
  doc_t		info;			// Last page geometry
} job_t;


//
// Globals...
//

static km_escl_config_t	escl;
static char		escl_name[256], escl_serial[64], escl_admin[512], escl_icon[512], escl_uuid[40];
static int		listen_fds[2] = { -1, -1 };
static pthread_t	listen_thread;
static DNSServiceRef	dnssd_ref;
static pthread_mutex_t	jobs_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t	jobs_cond = PTHREAD_COND_INITIALIZER;
static job_t		*jobs;			// Newest first
static job_t		*active_job;		// Job being scanned
static bool		adf_loaded_cache;
static time_t		adf_cache_time;
static volatile bool	stopping;
static bool		started;


//
// Local functions...
//

static void		logf_(int level, const char *format, ...) __attribute__((format(printf, 2, 3)));
static void		*listen_loop(void *data);
static void		*client_thread(void *data);
static void		*scan_thread(void *data);
static bool		query_adf(bool *loaded);


//
// 'logf_()' - Log a message through the host application.
//

static void
logf_(int level, const char *format, ...)
{
  char		msg[1024];
  va_list	ap;

  if (!escl.log_cb)
    return;

  va_start(ap, format);
  vsnprintf(msg, sizeof(msg), format, ap);
  va_end(ap);

  (escl.log_cb)(escl.log_data, level, msg);
}


//
// 'make_uuid()' - Stable name-based UUID (v5-style) from the serial number.
//

static void
make_uuid(const char *seed, char *buf, size_t bufsize)
{
  // FNV-1a over the seed, spread over 128 bits; stable across restarts.
  uint64_t	h1 = 0xcbf29ce484222325ULL, h2 = 0x84222325cbf29ce4ULL;
  unsigned char	u[16];
  const unsigned char *p;

  for (p = (const unsigned char *)seed; *p; p ++)
  {
    h1 = (h1 ^ *p) * 0x100000001b3ULL;
    h2 = (h2 ^ (*p + 0x5a)) * 0x100000001b3ULL;
  }

  memcpy(u, &h1, 8);
  memcpy(u + 8, &h2, 8);
  u[6] = (u[6] & 0x0f) | 0x50;		// Version 5 (name-based)
  u[8] = (u[8] & 0x3f) | 0x80;		// RFC 4122 variant

  snprintf(buf, bufsize, "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x", u[0], u[1], u[2], u[3], u[4], u[5], u[6], u[7], u[8], u[9], u[10], u[11], u[12], u[13], u[14], u[15]);
}


//
// 'xml_value()' - Get the text of the first element with the given local name.
//

static bool
xml_value(const char *xml, const char *name, char *buf, size_t bufsize)
{
  char		pat1[128], pat2[128];
  const char	*start = NULL, *p, *end;
  size_t	len;

  snprintf(pat1, sizeof(pat1), "<%s>", name);
  snprintf(pat2, sizeof(pat2), ":%s>", name);

  for (p = xml; (p = strchr(p, '<')) != NULL; p ++)
  {
    if (p[1] == '/')
      continue;

    if (!strncmp(p, pat1, strlen(pat1)))
    {
      start = p + strlen(pat1);
      break;
    }

    // <prefix:Name> - prefix must be a plain name, and the match must start right after it
    const char *colon = strchr(p, ':'), *gt = strchr(p, '>');

    if (colon && gt && colon < gt && !strncmp(colon, pat2, strlen(pat2)))
    {
      start = colon + strlen(pat2);
      break;
    }
  }

  if (!start || (end = strchr(start, '<')) == NULL)
    return (false);

  while (start < end && (*start == ' ' || *start == '\n' || *start == '\r' || *start == '\t'))
    start ++;
  while (end > start && (end[-1] == ' ' || end[-1] == '\n' || end[-1] == '\r' || end[-1] == '\t'))
    end --;

  len = (size_t)(end - start);
  if (len >= bufsize)
    len = bufsize - 1;
  memcpy(buf, start, len);
  buf[len] = '\0';
  return (true);
}


static int
xml_int(const char *xml, const char *name, int defval)
{
  char buf[64];

  return (xml_value(xml, name, buf, sizeof(buf)) ? atoi(buf) : defval);
}


//
// 'respond()' - Send a complete HTTP response.
//

static bool
respond(http_t *http, http_status_t code, const char *type, const void *body, size_t length, const char *location)
{
  httpClearFields(http);
  httpSetField(http, HTTP_FIELD_SERVER, "bizhub215-app eSCL");
  if (type)
    httpSetField(http, HTTP_FIELD_CONTENT_TYPE, type);
  if (location)
    httpSetField(http, HTTP_FIELD_LOCATION, location);
  if (length)
    httpSetLength(http, length);
  else
    httpSetField(http, HTTP_FIELD_CONTENT_LENGTH, "0");	// httpSetLength(0) means "chunked", which never ends here

  if (httpWriteResponse(http, code) < 0)
    return (false);

  if (length && body && httpWrite2(http, (const char *)body, length) < (ssize_t)length)
    return (false);

  return (httpFlushWrite(http) >= 0);
}


static bool
respond_text(http_t *http, http_status_t code, const char *text)
{
  return (respond(http, code, "text/plain", text, strlen(text), NULL));
}


//
// String buffer for XML documents.
//

typedef struct { char *s; size_t len, cap; } sbuf_t;

static void
sb_printf(sbuf_t *b, const char *format, ...) __attribute__((format(printf, 2, 3)));

static void
sb_printf(sbuf_t *b, const char *format, ...)
{
  va_list	ap;
  int		n;

  for (;;)
  {
    size_t room = b->cap - b->len;

    va_start(ap, format);
    n = vsnprintf(b->s ? b->s + b->len : NULL, b->s ? room : 0, format, ap);
    va_end(ap);

    if (n < 0)
      return;
    if (b->s && (size_t)n < room)
    {
      b->len += (size_t)n;
      return;
    }

    size_t	newcap = (b->cap + (size_t)n + 1) * 2;
    char	*s     = realloc(b->s, newcap);

    if (!s)
      return;
    b->s   = s;
    b->cap = newcap;
  }
}


static void
sb_xml_escaped(sbuf_t *b, const char *s)
{
  for (; *s; s ++)
  {
    switch (*s)
    {
      case '&' : sb_printf(b, "&amp;"); break;
      case '<' : sb_printf(b, "&lt;"); break;
      case '>' : sb_printf(b, "&gt;"); break;
      case '\"' : sb_printf(b, "&quot;"); break;
      default : sb_printf(b, "%c", *s); break;
    }
  }
}


#define ESCL_NS "xmlns:scan=\"http://schemas.hp.com/imaging/escl/2011/05/03\" xmlns:pwg=\"http://www.pwg.org/schemas/2010/12/sm\""


//
// 'input_caps()' - Capabilities of one input source.
//

static void
input_caps(sbuf_t *b, const char *tag, int max_h)
{
  static const int	res[] = { 150, 300, 600 };
  static const char * const formats[] = { "application/pdf", "image/jpeg", "image/png" };
  size_t		i;

  sb_printf(b, "<scan:%s>"
               "<scan:MinWidth>%d</scan:MinWidth><scan:MaxWidth>%d</scan:MaxWidth>"
               "<scan:MinHeight>%d</scan:MinHeight><scan:MaxHeight>%d</scan:MaxHeight>"
               "<scan:MaxScanRegions>1</scan:MaxScanRegions>"
               "<scan:SettingProfiles><scan:SettingProfile>"
               "<scan:ColorModes><scan:ColorMode>RGB24</scan:ColorMode><scan:ColorMode>Grayscale8</scan:ColorMode><scan:ColorMode>BlackAndWhite1</scan:ColorMode></scan:ColorModes>"
               "<scan:DocumentFormats>", tag, MIN_SIZE_300, MAX_WIDTH_300, MIN_SIZE_300, max_h);

  for (i = 0; i < sizeof(formats) / sizeof(formats[0]); i ++)
    sb_printf(b, "<pwg:DocumentFormat>%s</pwg:DocumentFormat><scan:DocumentFormatExt>%s</scan:DocumentFormatExt>", formats[i], formats[i]);

  sb_printf(b, "</scan:DocumentFormats><scan:SupportedResolutions><scan:DiscreteResolutions>");
  for (i = 0; i < sizeof(res) / sizeof(res[0]); i ++)
    sb_printf(b, "<scan:DiscreteResolution><scan:XResolution>%d</scan:XResolution><scan:YResolution>%d</scan:YResolution></scan:DiscreteResolution>", res[i], res[i]);

  sb_printf(b, "</scan:DiscreteResolutions></scan:SupportedResolutions>"
               "<scan:ColorSpaces><scan:ColorSpace>RGB</scan:ColorSpace></scan:ColorSpaces>"
               "</scan:SettingProfile></scan:SettingProfiles>"
               "<scan:SupportedIntents><scan:Intent>Document</scan:Intent><scan:Intent>TextAndGraphic</scan:Intent><scan:Intent>Photo</scan:Intent><scan:Intent>Preview</scan:Intent></scan:SupportedIntents>"
               "<scan:MaxOpticalXResolution>600</scan:MaxOpticalXResolution><scan:MaxOpticalYResolution>600</scan:MaxOpticalYResolution>"
               "<scan:RiskyLeftMargin>0</scan:RiskyLeftMargin><scan:RiskyRightMargin>0</scan:RiskyRightMargin><scan:RiskyTopMargin>0</scan:RiskyTopMargin><scan:RiskyBottomMargin>0</scan:RiskyBottomMargin>"
               "</scan:%s>", tag);
}


//
// 'send_capabilities()' - GET /eSCL/ScannerCapabilities
//

static bool
send_capabilities(http_t *http)
{
  sbuf_t	b = { NULL, 0, 0 };
  bool		ret;

  sb_printf(&b, "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<scan:ScannerCapabilities " ESCL_NS ">"
                "<pwg:Version>2.63</pwg:Version><pwg:MakeAndModel>");
  sb_xml_escaped(&b, "KONICA MINOLTA bizhub 215");
  sb_printf(&b, "</pwg:MakeAndModel><pwg:SerialNumber>");
  sb_xml_escaped(&b, escl_serial);
  sb_printf(&b, "</pwg:SerialNumber><scan:UUID>%s</scan:UUID>", escl_uuid);
  if (escl_admin[0])
  {
    sb_printf(&b, "<scan:AdminURI>");
    sb_xml_escaped(&b, escl_admin);
    sb_printf(&b, "</scan:AdminURI>");
  }
  if (escl_icon[0])
  {
    sb_printf(&b, "<scan:IconURI>");
    sb_xml_escaped(&b, escl_icon);
    sb_printf(&b, "</scan:IconURI>");
  }

  sb_printf(&b, "<scan:Platen>");
  input_caps(&b, "PlatenInputCaps", MAX_HEIGHT_300);
  sb_printf(&b, "</scan:Platen>");

  if (escl.has_adf)
  {
    sb_printf(&b, "<scan:Adf>");
    input_caps(&b, "AdfSimplexInputCaps", MAX_HEIGHT_300);
    if (escl.adf_duplex)
      input_caps(&b, "AdfDuplexInputCaps", MAX_HEIGHT_300);
    // Apple's eSCL client decides "supports duplex" from the Duplex AdfOption,
    // not from AdfDuplexInputCaps alone: without it Image Capture never offers
    // two-sided scanning and never sends <scan:Duplex>true</scan:Duplex>.
    sb_printf(&b, "<scan:FeederCapacity>70</scan:FeederCapacity><scan:AdfOptions><scan:AdfOption>DetectPaperLoaded</scan:AdfOption>%s</scan:AdfOptions></scan:Adf>",
              escl.adf_duplex ? "<scan:AdfOption>Duplex</scan:AdfOption>" : "");
  }

  sb_printf(&b, "</scan:ScannerCapabilities>\n");

  ret = respond(http, HTTP_STATUS_OK, "text/xml", b.s, b.len, NULL);
  free(b.s);
  return (ret);
}


static const char *
job_state_string(job_state_t state)
{
  switch (state)
  {
    case JOB_PENDING :    return ("Pending");
    case JOB_PROCESSING : return ("Processing");
    case JOB_COMPLETED :  return ("Completed");
    case JOB_CANCELED :   return ("Canceled");
    default :             return ("Aborted");
  }
}


//
// 'send_status()' - GET /eSCL/ScannerStatus
//

static bool
send_status(http_t *http)
{
  sbuf_t	b = { NULL, 0, 0 };
  bool		ret, busy, loaded = false, have_adf = false;
  job_t		*job;
  time_t	now = time(NULL);

  pthread_mutex_lock(&jobs_lock);
  busy = active_job != NULL;
  pthread_mutex_unlock(&jobs_lock);

  if (escl.has_adf)
  {
    // Asking the device claims its USB interface; don't do it during a scan
    // or more often than every few seconds (clients poll every 3 s).
    if (!busy && now - adf_cache_time >= 2)
    {
      bool l;

      if (query_adf(&l))
      {
        adf_loaded_cache = l;
        adf_cache_time   = now;
      }
    }
    loaded   = adf_loaded_cache;
    have_adf = true;
  }

  sb_printf(&b, "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<scan:ScannerStatus " ESCL_NS ">"
                "<pwg:Version>2.63</pwg:Version><pwg:State>%s</pwg:State>", busy ? "Processing" : "Idle");
  if (have_adf)
    sb_printf(&b, "<scan:AdfState>%s</scan:AdfState>", loaded ? "ScannerAdfLoaded" : "ScannerAdfEmpty");

  pthread_mutex_lock(&jobs_lock);
  if (jobs)
  {
    sb_printf(&b, "<scan:Jobs>");
    for (job = jobs; job; job = job->next)
      sb_printf(&b, "<scan:JobInfo><pwg:JobUri>/eSCL/ScanJobs/%s</pwg:JobUri><pwg:JobUuid>%s</pwg:JobUuid>"
                    "<scan:Age>%ld</scan:Age><pwg:ImagesCompleted>%d</pwg:ImagesCompleted><pwg:ImagesToTransfer>%d</pwg:ImagesToTransfer>"
                    "<pwg:JobState>%s</pwg:JobState><pwg:JobStateReasons><pwg:JobStateReason>%s</pwg:JobStateReason></pwg:JobStateReasons></scan:JobInfo>",
                job->uuid, job->uuid, (long)(now - job->created), job->images_done, job->images_to_transfer, job_state_string(job->state), job->reason);
    sb_printf(&b, "</scan:Jobs>");
  }
  pthread_mutex_unlock(&jobs_lock);

  sb_printf(&b, "</scan:ScannerStatus>\n");

  ret = respond(http, HTTP_STATUS_OK, "text/xml", b.s, b.len, NULL);
  free(b.s);
  return (ret);
}


//
// 'query_adf()' - Ask the scanner whether the feeder has paper.
//

static bool
query_adf(bool *loaded)
{
  char		err[256];
  km_scanner_t	*sc;

  if ((sc = km_scanner_open_usb(escl_serial[0] ? escl_serial : NULL, err, sizeof(err))) == NULL)
    return (false);

  *loaded = km_scanner_adf_loaded(sc);
  km_scanner_close(sc);
  return (true);
}


//
// 'free_job()' - Free a job and its pending pages.
//

static void
free_job(job_t *job)
{
  doc_t *doc, *next;

  for (doc = job->docs; doc; doc = next)
  {
    next = doc->next;
    free(doc->data);
    free(doc);
  }
  free(job);
}


//
// 'find_job()' - Find a job by UUID (call with jobs_lock held).
//

static job_t *
find_job(const char *uuid)
{
  job_t *job;

  for (job = jobs; job; job = job->next)
    if (!strcmp(job->uuid, uuid))
      return (job);
  return (NULL);
}


//
// 'create_job()' - POST /eSCL/ScanJobs
//

static bool
create_job(http_t *http, const char *body)
{
  char		value[256], location[512], host[256];
  job_t		*job, **jptr;
  pthread_t	tid;
  int		count;

  if ((job = calloc(1, sizeof(job_t))) == NULL)
    return (respond_text(http, HTTP_STATUS_SERVER_ERROR, "Out of memory\n"));

  // Input source...
  job->source = KM_SCAN_PLATEN;
  if (xml_value(body, "InputSource", value, sizeof(value)) && !strcasecmp(value, "Feeder"))
  {
    if (!escl.has_adf)
    {
      free(job);
      return (respond_text(http, HTTP_STATUS_CONFLICT, "No document feeder\n"));
    }
    job->source = KM_SCAN_ADF;
    if (escl.adf_duplex && xml_value(body, "Duplex", value, sizeof(value)) && !strcasecmp(value, "true"))
      job->source = KM_SCAN_ADF_DUPLEX;
  }

  // Color mode...
  job->color = KM_SCAN_COLOR;
  if (xml_value(body, "ColorMode", value, sizeof(value)))
  {
    if (!strcmp(value, "Grayscale8") || !strcmp(value, "Grayscale16"))
      job->color = KM_SCAN_GRAY;
    else if (!strcmp(value, "BlackAndWhite1"))
      job->color = KM_SCAN_LINEART;
  }

  // Resolution: the smallest supported one at or above the request.
  int req = xml_int(body, "XResolution", 300);
  int yreq = xml_int(body, "YResolution", req);
  if (yreq > req)
    req = yreq;
  job->dpi = req <= 150 ? 150 : req <= 300 ? 300 : 600;

  // Region in 1/300 inch (the only unit we advertise; also the default).
  job->w = xml_int(body, "Width", 2480);
  job->h = xml_int(body, "Height", 3508);
  job->x = xml_int(body, "XOffset", 0);
  job->y = xml_int(body, "YOffset", 0);
  if (xml_value(body, "ContentRegionUnits", value, sizeof(value)) && !strstr(value, "ThreeHundredthsOfInches"))
  {
    free(job);
    return (respond_text(http, HTTP_STATUS_CONFLICT, "Unsupported region units\n"));
  }
  if (job->x < 0) job->x = 0;
  if (job->y < 0) job->y = 0;
  if (job->w < MIN_SIZE_300) job->w = MIN_SIZE_300;
  if (job->h < MIN_SIZE_300) job->h = MIN_SIZE_300;
  if (job->x + job->w > MAX_WIDTH_300)
  {
    if (job->x >= MAX_WIDTH_300 - MIN_SIZE_300) job->x = 0;
    job->w = MAX_WIDTH_300 - job->x;
  }
  if (job->y + job->h > MAX_HEIGHT_300)
  {
    if (job->y >= MAX_HEIGHT_300 - MIN_SIZE_300) job->y = 0;
    job->h = MAX_HEIGHT_300 - job->y;
  }

  // Output format...
  job->format = KM_IMAGE_JPEG;
  if (xml_value(body, "DocumentFormatExt", value, sizeof(value)) || xml_value(body, "DocumentFormat", value, sizeof(value)))
  {
    if (!strcmp(value, "application/pdf"))
      job->format = KM_IMAGE_PDF;
    else if (!strcmp(value, "image/png"))
      job->format = KM_IMAGE_PNG;
    else if (!strcmp(value, "image/tiff"))
      job->format = KM_IMAGE_TIFF;
    else if (strcmp(value, "image/jpeg"))
    {
      free(job);
      return (respond_text(http, HTTP_STATUS_CONFLICT, "Unsupported document format\n"));
    }
  }

  // Compression 0 (best) .. 100; Mopria uses CompressionFactor.
  int cf = xml_int(body, "CompressionFactor", -1);
  job->quality = cf >= 0 && cf <= 100 ? 100 - cf * 2 / 3 : 85;

  // Start the job...
  uuid_t u;
  uuid_generate_random(u);
  uuid_unparse_lower(u, job->uuid);
  job->state   = JOB_PROCESSING;
  job->created = time(NULL);
  job->images_to_transfer = 1;
  snprintf(job->reason, sizeof(job->reason), "JobScanning");

  pthread_mutex_lock(&jobs_lock);

  if (active_job)
  {
    pthread_mutex_unlock(&jobs_lock);
    free(job);
    return (respond_text(http, HTTP_STATUS_SERVICE_UNAVAILABLE, "Scanner is busy\n"));
  }

  job->next   = jobs;
  jobs        = job;
  active_job  = job;

  // Forget old jobs...
  for (jptr = &jobs, count = 0; *jptr; count ++)
  {
    if (count >= MAX_JOBS && *jptr != active_job)
    {
      job_t *old = *jptr;
      *jptr = old->next;
      free_job(old);
      count --;
    }
    else
      jptr = &(*jptr)->next;
  }

  pthread_mutex_unlock(&jobs_lock);

  logf_(KM_LOG_INFO, "Scan job %s: %s, %s, %d dpi, %dx%d+%d+%d/300in, %s", job->uuid,
        job->source == KM_SCAN_PLATEN ? "flatbed" : job->source == KM_SCAN_ADF ? "feeder" : "feeder 2-sided",
        job->color == KM_SCAN_COLOR ? "color" : job->color == KM_SCAN_GRAY ? "gray" : "black & white",
        job->dpi, job->w, job->h, job->x, job->y, km_image_mime(job->format));

  if (pthread_create(&tid, NULL, scan_thread, job))
  {
    pthread_mutex_lock(&jobs_lock);
    job->state = JOB_ABORTED;
    active_job = NULL;
    pthread_mutex_unlock(&jobs_lock);
    return (respond_text(http, HTTP_STATUS_SERVER_ERROR, "Unable to start scan\n"));
  }
  pthread_detach(tid);

  // Absolute job URI, as eSCL clients expect.
  const char *hostfield = httpGetField(http, HTTP_FIELD_HOST);
  snprintf(host, sizeof(host), "%s", hostfield && *hostfield ? hostfield : "localhost");
  snprintf(location, sizeof(location), "http://%s/eSCL/ScanJobs/%s", host, job->uuid);

  return (respond(http, HTTP_STATUS_CREATED, NULL, NULL, 0, location));
}


//
// 'scan_progress()' - Stop reading when the job is canceled.
//

static bool
scan_progress(size_t done, size_t total, void *data)
{
  job_t *job = (job_t *)data;

  (void)done;
  (void)total;
  return (!job->cancel && !stopping);
}


//
// 'rotate_page()' - Turn a sideways feeder scan upright, then crop it.
//
// The bizhub 215 document feeder takes A4 and similar sheets long edge
// first, text readable as it lies.  Seen by the scanner, the page's top is
// at the end of each scan line (device x = max) and its left edge comes
// first (device y = 0), so the front side is rotated 90 degrees
// counter-clockwise:  page(px, py) = device(x = dw - 1 - py, y = px).
// The back side of a two-sided scan is mirrored by the paper path and needs
// the opposite turn:  page(px, py) = device(x = py, y = dh - 1 - px).
//

static unsigned char *
rotate_page(const unsigned char *src, int dw, int dh, size_t sbpl, int comps, bool bilevel, bool back,
            int cx, int cy, int cw, int ch, size_t *out_bpl)
{
  size_t	bpl = bilevel ? ((size_t)cw + 7) / 8 : (size_t)cw * (size_t)comps;
  unsigned char	*dst;

  if ((dst = calloc((size_t)ch, bpl)) == NULL)
    return (NULL);

  for (int py = 0; py < ch; py ++)
  {
    unsigned char *row = dst + (size_t)py * bpl;

    for (int px = 0; px < cw; px ++)
    {
      int ppx = px + cx, ppy = py + cy;		// in the upright page
      int sx  = back ? ppy : dw - 1 - ppy;	// in the device image
      int sy  = back ? dh - 1 - ppx : ppx;

      if (sx < 0 || sx >= dw || sy < 0 || sy >= dh)
        continue;

      const unsigned char *s = src + (size_t)sy * sbpl;

      if (bilevel)
      {
        if (s[sx >> 3] & (0x80 >> (sx & 7)))
          row[px >> 3] |= (unsigned char)(0x80 >> (px & 7));
      }
      else if (comps == 1)
        row[px] = s[sx];
      else
        memcpy(row + 3 * px, s + 3 * sx, 3);
    }
  }

  *out_bpl = bpl;
  return (dst);
}


//
// 'scan_page()' - Scan, crop and encode one page.
//

static doc_t *
scan_page(km_scanner_t *sc, job_t *job, bool back, char *err, size_t errlen)
{
  km_scan_params_t	p;
  km_scan_geometry_t	g;
  unsigned char		*raw, *pixels;
  km_image_t		img;
  doc_t			*doc;
  int			x0, y0, w, h, y, comps;
  size_t		bpl;

  memset(&p, 0, sizeof(p));
  p.resolution = job->dpi;
  p.color      = job->color;
  p.source     = job->source;
  p.brightness = 5;
  // Portrait sheets up to 297 mm long go through the feeder sideways:
  // scan the landscape window, then turn it upright (rotate_page).
  bool sideways = job->source != KM_SCAN_PLATEN && job->y + job->h > job->x + job->w && job->y + job->h <= MAX_WIDTH_300;

  // The device window always starts at the origin; crop on the host.
  if (sideways)
  {
    p.width_600  = (job->y + job->h) * 2;
    p.height_600 = (job->x + job->w) * 2;
  }
  else
  {
    p.width_600  = (job->x + job->w) * 2;
    p.height_600 = (job->y + job->h) * 2;
  }

  if (!km_scanner_start(sc, &p, &g) || (raw = km_scanner_read_page(sc, &g, scan_progress, job)) == NULL)
  {
    snprintf(err, errlen, "%s", km_scanner_error(sc));
    return (NULL);
  }

  // Crop to the requested region in device pixels (sideways: keep the whole
  // window, the crop happens after rotating).
  if (sideways)
  {
    x0 = 0;
    y0 = 0;
    w  = (job->y + job->h) * job->dpi / 300;
    h  = (job->x + job->w) * job->dpi / 300;
  }
  else
  {
    x0 = job->x * job->dpi / 300;
    y0 = job->y * job->dpi / 300;
    w  = job->w * job->dpi / 300;
    h  = job->h * job->dpi / 300;
  }
  if (x0 + w > g.pixels_per_line)
    w = g.pixels_per_line - x0;
  if (y0 + h > g.lines)
    h = g.lines - y0;
  if (w <= 0 || h <= 0)
  {
    free(raw);
    snprintf(err, errlen, "Empty scan area");
    return (NULL);
  }

  comps = job->color == KM_SCAN_COLOR ? 3 : 1;

  if (job->color == KM_SCAN_LINEART)
  {
    bpl = ((size_t)w + 7) / 8;
    if ((pixels = calloc((size_t)h, bpl)) == NULL)
      goto nomem;

    for (y = 0; y < h; y ++)
    {
      const unsigned char *src = raw + (size_t)(y + y0) * g.scan_bytes_per_line;
      unsigned char	  *dst = pixels + (size_t)y * bpl;

      if ((x0 & 7) == 0)
        memcpy(dst, src + x0 / 8, bpl);
      else
        for (int x = 0; x < w; x ++)
          if (src[(x + x0) >> 3] & (0x80 >> ((x + x0) & 7)))
            dst[x >> 3] |= (unsigned char)(0x80 >> (x & 7));
    }
  }
  else
  {
    bpl = (size_t)w * (size_t)comps;
    if ((pixels = malloc((size_t)h * bpl)) == NULL)
      goto nomem;

    for (y = 0; y < h; y ++)
    {
      const unsigned char *src = raw + (size_t)(y + y0) * g.scan_bytes_per_line;
      unsigned char	  *dst = pixels + (size_t)y * bpl;

      if (comps == 1)
        memcpy(dst, src + x0, (size_t)w);
      else
      {
        // Device lines are planar: R[data_pixels] G[data_pixels] B[data_pixels]
        const unsigned char *r = src + x0, *gr = src + g.data_pixels + x0, *b = src + 2 * g.data_pixels + x0;

        for (int x = 0; x < w; x ++)
        {
          *dst++ = r[x];
          *dst++ = gr[x];
          *dst++ = b[x];
        }
      }
    }
  }

  free(raw);
  raw = NULL;

  if (sideways)
  {
    int		cx = job->x * job->dpi / 300, cy = job->y * job->dpi / 300;
    int		cw = job->w * job->dpi / 300, ch = job->h * job->dpi / 300;
    unsigned char *upright;

    if (cx + cw > h)			// page width = device lines
      cw = h - cx;
    if (cy + ch > w)			// page height = device line length
      ch = w - cy;

    if (cw <= 0 || ch <= 0 || (upright = rotate_page(pixels, w, h, bpl, comps, job->color == KM_SCAN_LINEART, back, cx, cy, cw, ch, &bpl)) == NULL)
    {
      free(pixels);
      snprintf(err, errlen, cw <= 0 || ch <= 0 ? "Empty scan area" : "Out of memory");
      return (NULL);
    }

    free(pixels);
    pixels = upright;
    w      = cw;
    h      = ch;
  }

  img.width          = w;
  img.height         = h;
  img.components     = comps;
  img.bits           = job->color == KM_SCAN_LINEART ? 1 : 8;
  img.bytes_per_line = bpl;
  img.dpi            = job->dpi;
  img.pixels         = pixels;

  if ((doc = calloc(1, sizeof(doc_t))) == NULL)
    goto nomem;

  doc->width          = w;
  doc->height         = h;
  doc->bytes_per_line = (int)bpl;

  if ((doc->data = km_image_encode(&img, job->format, job->quality, &doc->length)) == NULL)
  {
    free(doc);
    free(pixels);
    snprintf(err, errlen, "Unable to encode the scanned image");
    return (NULL);
  }

  free(pixels);
  return (doc);

  nomem:

  free(raw);
  snprintf(err, errlen, "Out of memory");
  return (NULL);
}


//
// 'scan_thread()' - Run a scan job.
//

static void *
scan_thread(void *data)
{
  job_t		*job = (job_t *)data;
  km_scanner_t	*sc;
  char		err[256] = "";
  int		pages = 0;
  bool		failed = false;

  if ((sc = km_scanner_open_usb(escl_serial[0] ? escl_serial : NULL, err, sizeof(err))) == NULL)
  {
    failed = true;
  }
  else
  {
    if (job->source != KM_SCAN_PLATEN && !km_scanner_adf_loaded(sc))
    {
      snprintf(err, sizeof(err), "The document feeder is empty");
      failed = true;
    }

    while (!failed && !job->cancel && !stopping)
    {
      doc_t *doc = scan_page(sc, job, job->source == KM_SCAN_ADF_DUPLEX && (pages % 2) == 1, err, sizeof(err));

      if (!doc)
      {
        failed = !job->cancel;
        break;
      }

      pages ++;
      logf_(KM_LOG_INFO, "Scan job %s: page %d, %dx%d, %zu bytes", job->uuid, pages, doc->width, doc->height, doc->length);

      pthread_mutex_lock(&jobs_lock);
      if (job->last_doc)
        job->last_doc->next = doc;
      else
        job->docs = doc;
      job->last_doc = doc;
      job->images_done = pages;
      job->info = *doc;
      pthread_cond_broadcast(&jobs_cond);
      pthread_mutex_unlock(&jobs_lock);

      // Let the carriage return / feeder settle before the next command.
      km_scanner_wait_ready(sc, 30.0);

      if (job->source == KM_SCAN_PLATEN || !km_scanner_adf_loaded(sc))
        break;

      pthread_mutex_lock(&jobs_lock);
      job->images_to_transfer ++;
      pthread_mutex_unlock(&jobs_lock);
    }

    km_scanner_close(sc);
  }

  pthread_mutex_lock(&jobs_lock);
  if (job->cancel)
  {
    job->state = JOB_CANCELED;
    snprintf(job->reason, sizeof(job->reason), "JobCanceledByUser");
  }
  else if (failed)
  {
    job->state = JOB_ABORTED;
    snprintf(job->reason, sizeof(job->reason), "%s", strstr(err, "feeder is empty") ? "AdfEmpty" : "ErrorOccurred");
    logf_(KM_LOG_ERROR, "Scan job %s failed: %s", job->uuid, err);
  }
  else
  {
    job->state = JOB_COMPLETED;
    snprintf(job->reason, sizeof(job->reason), "JobCompletedSuccessfully");
  }
  {
    int queued = 0;
    for (doc_t *d = job->docs; d; d = d->next)
      queued ++;
    job->images_to_transfer = queued;
  }
  active_job = NULL;
  pthread_cond_broadcast(&jobs_cond);
  pthread_mutex_unlock(&jobs_lock);

  return (NULL);
}


//
// 'next_document()' - GET /eSCL/ScanJobs/<id>/NextDocument
//

static bool
next_document(http_t *http, const char *uuid)
{
  job_t			*job;
  doc_t			*doc = NULL;
  struct timespec	deadline;
  const char		*type;
  bool			ret;

  clock_gettime(CLOCK_REALTIME, &deadline);
  deadline.tv_sec += DOC_WAIT;

  pthread_mutex_lock(&jobs_lock);

  if ((job = find_job(uuid)) == NULL)
  {
    pthread_mutex_unlock(&jobs_lock);
    return (respond_text(http, HTTP_STATUS_NOT_FOUND, "No such job\n"));
  }

  while (!job->docs && job->state == JOB_PROCESSING)
  {
    if (pthread_cond_timedwait(&jobs_cond, &jobs_lock, &deadline) == ETIMEDOUT)
      break;
  }

  if ((doc = job->docs) != NULL)
  {
    job->docs = doc->next;
    if (!job->docs)
      job->last_doc = NULL;
  }

  type = km_image_mime(job->format);
  job_state_t state = job->state;
  pthread_mutex_unlock(&jobs_lock);

  if (!doc)
  {
    // No more pages (or the job failed): eSCL clients stop on 404.
    if (state == JOB_ABORTED)
      return (respond_text(http, HTTP_STATUS_NOT_FOUND, "Scan failed\n"));
    if (state == JOB_PROCESSING)
      return (respond_text(http, HTTP_STATUS_SERVICE_UNAVAILABLE, "Still scanning\n"));
    return (respond_text(http, HTTP_STATUS_NOT_FOUND, "No more documents\n"));
  }

  pthread_mutex_lock(&jobs_lock);
  if (job->images_to_transfer > 0)
    job->images_to_transfer --;
  pthread_mutex_unlock(&jobs_lock);

  ret = respond(http, HTTP_STATUS_OK, type, doc->data, doc->length, NULL);
  logf_(KM_LOG_INFO, "Scan job %s: sent page (%zu bytes)%s", uuid, doc->length, ret ? "" : " - client went away");
  free(doc->data);
  free(doc);
  return (ret);
}


//
// 'image_info()' - GET /eSCL/ScanJobs/<id>/ScanImageInfo
//

static bool
image_info(http_t *http, const char *uuid)
{
  job_t		*job;
  char		xml[1024];

  pthread_mutex_lock(&jobs_lock);
  if ((job = find_job(uuid)) == NULL)
  {
    pthread_mutex_unlock(&jobs_lock);
    return (respond_text(http, HTTP_STATUS_NOT_FOUND, "No such job\n"));
  }
  snprintf(xml, sizeof(xml), "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<scan:ScanImageInfo " ESCL_NS ">"
                             "<pwg:JobUri>/eSCL/ScanJobs/%s</pwg:JobUri><pwg:JobUuid>%s</pwg:JobUuid>"
                             "<scan:ActualWidth>%d</scan:ActualWidth><scan:ActualHeight>%d</scan:ActualHeight>"
                             "<scan:ActualBytesPerLine>%d</scan:ActualBytesPerLine></scan:ScanImageInfo>\n",
           job->uuid, job->uuid, job->info.width, job->info.height, job->info.bytes_per_line);
  pthread_mutex_unlock(&jobs_lock);

  return (respond(http, HTTP_STATUS_OK, "text/xml", xml, strlen(xml), NULL));
}


//
// 'cancel_job()' - DELETE /eSCL/ScanJobs/<id>
//

static bool
cancel_job(http_t *http, const char *uuid)
{
  job_t *job;

  pthread_mutex_lock(&jobs_lock);
  if ((job = find_job(uuid)) == NULL)
  {
    pthread_mutex_unlock(&jobs_lock);
    return (respond_text(http, HTTP_STATUS_NOT_FOUND, "No such job\n"));
  }

  if (job->state == JOB_PROCESSING || job->state == JOB_PENDING)
  {
    job->cancel = true;
    logf_(KM_LOG_INFO, "Scan job %s: cancel requested", job->uuid);
  }
  else if (job->docs)
  {
    // Client is done with a finished job: drop untransferred pages.
    doc_t *doc, *next;

    for (doc = job->docs; doc; doc = next)
    {
      next = doc->next;
      free(doc->data);
      free(doc);
    }
    job->docs = job->last_doc = NULL;
  }
  pthread_mutex_unlock(&jobs_lock);

  return (respond(http, HTTP_STATUS_OK, NULL, NULL, 0, NULL));
}


//
// 'handle_request()' - Dispatch one HTTP request.
//

static bool
handle_request(http_t *http, http_state_t method, const char *path, const char *body)
{
  const char	*rest;
  char		uuid[64];

  if (method == HTTP_STATE_GET && !strcmp(path, "/eSCL/ScannerCapabilities"))
    return (send_capabilities(http));
  if (method == HTTP_STATE_GET && !strcmp(path, "/eSCL/ScannerStatus"))
    return (send_status(http));
  if (method == HTTP_STATE_POST && (!strcmp(path, "/eSCL/ScanJobs") || !strcmp(path, "/eSCL/ScanJobs/")))
    return (create_job(http, body ? body : ""));

  if (!strncmp(path, "/eSCL/ScanJobs/", 15))
  {
    rest = path + 15;
    size_t n = strcspn(rest, "/");
    if (n == 0 || n >= sizeof(uuid))
      return (respond_text(http, HTTP_STATUS_NOT_FOUND, "Not found\n"));
    memcpy(uuid, rest, n);
    uuid[n] = '\0';
    rest += n;

    if (method == HTTP_STATE_GET && !strcmp(rest, "/NextDocument"))
      return (next_document(http, uuid));
    if (method == HTTP_STATE_GET && !strcmp(rest, "/ScanImageInfo"))
      return (image_info(http, uuid));
    if (method == HTTP_STATE_DELETE && (!*rest || !strcmp(rest, "/")))
      return (cancel_job(http, uuid));
  }

  if (method == HTTP_STATE_GET && !strcmp(path, "/"))
  {
    if (escl_admin[0])
    {
      httpClearFields(http);
      httpSetField(http, HTTP_FIELD_LOCATION, escl_admin);
      httpSetLength(http, 0);
      return (httpWriteResponse(http, HTTP_STATUS_MOVED_TEMPORARILY) >= 0);
    }
  }

  return (respond_text(http, HTTP_STATUS_NOT_FOUND, "Not found\n"));
}


//
// 'client_thread()' - Serve one connection (keep-alive).
//

static void *
client_thread(void *data)
{
  http_t	*http = (http_t *)data;
  char		uri[1024], path[1024], scheme[32], userpass[64], host[256];
  int		port;

  httpSetTimeout(http, 30.0, NULL, NULL);

  while (!stopping)
  {
    http_state_t	state;
    http_status_t	status;
    char		*body = NULL;
    size_t		bodylen = 0;

    while ((state = httpReadRequest(http, uri, sizeof(uri))) == HTTP_STATE_WAITING)
      usleep(1000);

    if (state == HTTP_STATE_ERROR || state == HTTP_STATE_UNKNOWN_METHOD || state == HTTP_STATE_UNKNOWN_VERSION)
      break;

    while ((status = httpUpdate(http)) == HTTP_STATUS_CONTINUE)
      ;
    if (status != HTTP_STATUS_OK)
    {
      respond_text(http, HTTP_STATUS_BAD_REQUEST, "Bad request\n");
      break;
    }

    if (httpSeparateURI(HTTP_URI_CODING_MOST, uri, scheme, sizeof(scheme), userpass, sizeof(userpass), host, sizeof(host), &port, path, sizeof(path)) < HTTP_URI_STATUS_OK)
    {
      respond_text(http, HTTP_STATUS_BAD_REQUEST, "Bad URI\n");
      break;
    }

    char *q = strchr(path, '?');
    if (q)
      *q = '\0';

    if (state == HTTP_STATE_POST || state == HTTP_STATE_PUT)
    {
      if (httpGetExpect(http) == HTTP_STATUS_CONTINUE)
        httpWriteResponse(http, HTTP_STATUS_CONTINUE);

      // Read the (small) XML body; refuse anything unreasonably large.
      size_t	cap = 4096;
      ssize_t	n;
      char	tmp[4096];

      body = malloc(cap);
      while (body && (n = httpRead2(http, tmp, sizeof(tmp))) > 0)
      {
        if (bodylen + (size_t)n + 1 > cap)
        {
          if (cap > 256 * 1024)
          {
            free(body);
            body = NULL;
            break;
          }
          cap *= 2;
          char *nb = realloc(body, cap);
          if (!nb)
          {
            free(body);
            body = NULL;
            break;
          }
          body = nb;
        }
        memcpy(body + bodylen, tmp, (size_t)n);
        bodylen += (size_t)n;
      }
      if (!body)
      {
        respond_text(http, HTTP_STATUS_REQUEST_TOO_LARGE, "Request too large\n");
        break;
      }
      body[bodylen] = '\0';
    }

    logf_(KM_LOG_INFO, "eSCL %s %s (Host: %s)", httpStateString(state), path, httpGetField(http, HTTP_FIELD_HOST));

    bool ok = handle_request(http, state, path, body);
    free(body);

    if (!ok || !httpGetKeepAlive(http))
      break;
  }

  httpClose(http);
  return (NULL);
}


//
// 'listen_loop()' - Accept connections.
//

static void *
listen_loop(void *data)
{
  struct pollfd	pfds[2];
  int		nfds = 0, i;

  (void)data;

  for (i = 0; i < 2; i ++)
  {
    if (listen_fds[i] >= 0)
    {
      pfds[nfds].fd     = listen_fds[i];
      pfds[nfds].events = POLLIN;
      nfds ++;
    }
  }

  while (!stopping)
  {
    if (poll(pfds, (nfds_t)nfds, 1000) <= 0)
      continue;

    for (i = 0; i < nfds; i ++)
    {
      http_t	*http;
      pthread_t	tid;

      if (!(pfds[i].revents & POLLIN))
        continue;

      if ((http = httpAcceptConnection(pfds[i].fd, 1)) == NULL)
        continue;

      if (pthread_create(&tid, NULL, client_thread, http))
        httpClose(http);
      else
        pthread_detach(tid);
    }
  }

  return (NULL);
}


//
// 'open_listener()' - Bind a loopback listener.
//

static int
open_listener(int family, int port)
{
  int	fd, on = 1;

  if ((fd = socket(family, SOCK_STREAM, 0)) < 0)
    return (-1);

  setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));

  if (family == AF_INET)
  {
    struct sockaddr_in	sin;

    memset(&sin, 0, sizeof(sin));
    sin.sin_len         = sizeof(sin);
    sin.sin_family      = AF_INET;
    sin.sin_port        = htons((uint16_t)port);
    sin.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(fd, (struct sockaddr *)&sin, sizeof(sin)))
      goto fail;
  }
  else
  {
    struct sockaddr_in6	sin6;

    setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &on, sizeof(on));
    memset(&sin6, 0, sizeof(sin6));
    sin6.sin6_len    = sizeof(sin6);
    sin6.sin6_family = AF_INET6;
    sin6.sin6_port   = htons((uint16_t)port);
    sin6.sin6_addr   = in6addr_loopback;
    if (bind(fd, (struct sockaddr *)&sin6, sizeof(sin6)))
      goto fail;
  }

  if (listen(fd, 16))
    goto fail;

  return (fd);

  fail:

  close(fd);
  return (-1);
}


//
// 'register_dnssd()' - Advertise the scanner to this Mac (_uscan._tcp).
//

static void
dnssd_callback(DNSServiceRef ref, DNSServiceFlags flags, DNSServiceErrorType error, const char *name, const char *regtype, const char *domain, void *context)
{
  (void)ref; (void)flags; (void)regtype; (void)domain; (void)context;

  if (error)
    logf_(KM_LOG_ERROR, "Bonjour registration of the scanner failed: %d", error);
  else
    logf_(KM_LOG_INFO, "Scanner advertised as \"%s\"", name);
}


static bool
register_dnssd(void)
{
  TXTRecordRef	txt;
  DNSServiceErrorType err;

  TXTRecordCreate(&txt, 0, NULL);
#define TXT(k, v) TXTRecordSetValue(&txt, k, (uint8_t)strlen(v), v)
  TXT("txtvers", "1");
  TXT("vers", "2.63");
  TXT("rs", "eSCL");
  TXT("ty", "KONICA MINOLTA bizhub 215");
  TXT("mfg", "KONICA MINOLTA");
  TXT("mdl", "bizhub 215");
  TXT("pdl", "application/pdf,image/jpeg,image/png");
  TXT("cs", "color,grayscale,binary");
  TXT("is", escl.has_adf ? "platen,adf" : "platen");
  TXT("duplex", escl.adf_duplex ? "T" : "F");
  TXT("uuid", escl_uuid);
  TXT("note", "USB");
  if (escl_admin[0])
    TXT("adminurl", escl_admin);
  if (escl_icon[0])
    TXT("representation", escl_icon);
#undef TXT

  err = DNSServiceRegister(&dnssd_ref, 0, kDNSServiceInterfaceIndexLocalOnly, escl_name, "_uscan._tcp", NULL, NULL, htons((uint16_t)escl.port), TXTRecordGetLength(&txt), TXTRecordGetBytesPtr(&txt), dnssd_callback, NULL);
  TXTRecordDeallocate(&txt);

  if (err != kDNSServiceErr_NoError)
  {
    logf_(KM_LOG_ERROR, "Unable to advertise the scanner: %d", err);
    return (false);
  }

  DNSServiceSetDispatchQueue(dnssd_ref, dispatch_get_global_queue(DISPATCH_QUEUE_PRIORITY_DEFAULT, 0));
  return (true);
}


//
// 'km_escl_start()' - Start the eSCL server.
//

bool
km_escl_start(const km_escl_config_t *config)
{
  escl = *config;
  snprintf(escl_name, sizeof(escl_name), "%s", config->name ? config->name : "KONICA MINOLTA bizhub 215");
  snprintf(escl_serial, sizeof(escl_serial), "%s", config->serial ? config->serial : "");
  snprintf(escl_admin, sizeof(escl_admin), "%s", config->admin_url ? config->admin_url : "");
  snprintf(escl_icon, sizeof(escl_icon), "%s", config->icon_url ? config->icon_url : "");
  make_uuid(escl_serial[0] ? escl_serial : "bizhub215", escl_uuid, sizeof(escl_uuid));
  escl.name = escl_name;
  stopping  = false;

  listen_fds[0] = open_listener(AF_INET, config->port);
  listen_fds[1] = open_listener(AF_INET6, config->port);

  if (listen_fds[0] < 0 && listen_fds[1] < 0)
  {
    logf_(KM_LOG_ERROR, "Unable to listen for scan requests on port %d: %s", config->port, strerror(errno));
    return (false);
  }

  if (pthread_create(&listen_thread, NULL, listen_loop, NULL))
  {
    logf_(KM_LOG_ERROR, "Unable to start the scan server thread.");
    return (false);
  }

  started = true;
  register_dnssd();
  logf_(KM_LOG_INFO, "eSCL scan server on http://localhost:%d/eSCL (uuid %s)", config->port, escl_uuid);
  return (true);
}


//
// 'km_escl_stop()' - Stop the eSCL server.
//

void
km_escl_stop(void)
{
  int i;

  if (!started)
    return;

  stopping = true;
  started  = false;

  if (dnssd_ref)
  {
    DNSServiceRefDeallocate(dnssd_ref);
    dnssd_ref = NULL;
  }

  pthread_join(listen_thread, NULL);

  for (i = 0; i < 2; i ++)
  {
    if (listen_fds[i] >= 0)
    {
      close(listen_fds[i]);
      listen_fds[i] = -1;
    }
  }
}
