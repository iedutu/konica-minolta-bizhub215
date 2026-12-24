//
// bizhub215-app: printer application for the KONICA MINOLTA bizhub 215.
//
// One user-space service that owns the copier's USB connection and offers it
// to macOS the driverless way:
//
//   - an IPP Everywhere / AirPrint printer (PAPPL), so macOS prints to it with
//     its built-in AirPrint support: no PPD, no CUPS filter, no kernel code;
//   - an eSCL (AirScan) scanner, so Image Capture, Preview and every app
//     using ImageCaptureCore can scan from the flatbed and document feeder.
//
// Both are bound to this Mac only (loopback + local-only Bonjour).
//
//   bizhub215-app server          run the service (launchd does this)
//   bizhub215-app status|jobs|... PAPPL's standard sub-commands
//
// Copyright 2026 The bizhub215-app authors.
// SPDX-License-Identifier: GPL-3.0-or-later
//

#include "driver.h"
#include "escl.h"
#include "login.h"
#include "usbio.h"
#include <pappl/pappl.h>
#include <errno.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#ifndef KM_VERSION
#  define KM_VERSION "1.0.0"
#endif

// libcups 3 uses size_t counts; libcups 2 (shipped with macOS) uses int.
#if CUPS_VERSION_MAJOR < 3
typedef int cups_len_t;
#endif

#define KM_IPP_PORT	8215		// IPP + web interface on localhost
#define KM_ESCL_PORT	8216		// eSCL on localhost
#define KM_PRINTER_NAME	"KONICA MINOLTA bizhub 215"


static pappl_pr_driver_t km_drivers[] =
{
  { KM_DRIVER_NAME, KM_DRIVER_DESC, KM_DEVICE_ID, NULL }
};

static char	km_state_file[PATH_MAX];


//
// 'escl_log()' - Route scanner messages into the PAPPL log.
//

static void
escl_log(void *data, int level, const char *message)
{
  static const pappl_loglevel_t levels[] = { PAPPL_LOGLEVEL_DEBUG, PAPPL_LOGLEVEL_INFO, PAPPL_LOGLEVEL_WARN, PAPPL_LOGLEVEL_ERROR };

  papplLog((pappl_system_t *)data, levels[level >= 0 && level <= 3 ? level : 1], "[Scanner] %s", message);
}


//
// 'make_dir()' - Create a directory and its parents.
//

static bool
make_dir(const char *path)
{
  char	tmp[PATH_MAX], *p;

  papplCopyString(tmp, path, sizeof(tmp));
  for (p = tmp + 1; *p; p ++)
  {
    if (*p == '/')
    {
      *p = '\0';
      if (mkdir(tmp, 0700) && errno != EEXIST)
        return (false);
      *p = '/';
    }
  }
  return (!mkdir(tmp, 0700) || errno == EEXIST);
}


//
// 'system_cb()' - Create the printer system.
//

static pappl_system_t *
system_cb(int num_options, cups_option_t *options, void *data)
{
  pappl_system_t	*system;
  const char		*home = getenv("HOME"), *val;
  char			base[PATH_MAX], spool[PATH_MAX], logfile[PATH_MAX];
  pappl_loglevel_t	loglevel = PAPPL_LOGLEVEL_INFO;
  int			port = KM_IPP_PORT, escl_port = KM_ESCL_PORT;
  bool			has_adf = true, adf_duplex = true;
  static pappl_version_t versions[1];

  (void)data;

  if (getenv("BIZHUB215_DEBUG_OPTIONS"))
    for (int i = 0; i < num_options; i ++)
      fprintf(stderr, "option %s=%s\n", options[i].name, options[i].value);

  // Per-user data: ~/Library/Application Support/bizhub215
  snprintf(base, sizeof(base), "%s/Library/Application Support/bizhub215", home ? home : "/tmp");
  snprintf(spool, sizeof(spool), "%s/spool", base);
  snprintf(logfile, sizeof(logfile), "%s/Library/Logs/bizhub215.log", home ? home : "/tmp");
  snprintf(km_state_file, sizeof(km_state_file), "%s/state", base);

  if ((val = cupsGetOption("log-level", (cups_len_t)num_options, options)) != NULL)
  {
    if (!strcmp(val, "debug"))
      loglevel = PAPPL_LOGLEVEL_DEBUG;
    else if (!strcmp(val, "warn"))
      loglevel = PAPPL_LOGLEVEL_WARN;
    else if (!strcmp(val, "error"))
      loglevel = PAPPL_LOGLEVEL_ERROR;
  }
  // PAPPL passes "log-file=syslog" whenever it runs from the app bundle; the
  // unified log drops most of those messages, so keep our own file instead.
  if ((val = cupsGetOption("log-file", (cups_len_t)num_options, options)) != NULL && strcmp(val, "syslog"))
    papplCopyString(logfile, val, sizeof(logfile));
  if ((val = cupsGetOption("server-port", (cups_len_t)num_options, options)) != NULL && atoi(val) > 0)
    port = atoi(val);
  if ((val = cupsGetOption("scan-port", (cups_len_t)num_options, options)) != NULL && atoi(val) > 0)
    escl_port = atoi(val);
  if ((val = cupsGetOption("adf", (cups_len_t)num_options, options)) != NULL)
  {
    has_adf    = strcmp(val, "none") != 0;
    adf_duplex = !strcmp(val, "duplex");
  }

  if (!make_dir(spool))
  {
    fprintf(stderr, "bizhub215-app: Unable to create '%s': %s\n", spool, strerror(errno));
    return (NULL);
  }

  km_register_device_scheme();

  system = papplSystemCreate(PAPPL_SOPTIONS_WEB_INTERFACE | PAPPL_SOPTIONS_WEB_LOG | PAPPL_SOPTIONS_NO_TLS,
                             KM_PRINTER_NAME, port, "_print,_universal", spool, logfile, loglevel, NULL, false);
  if (!system)
  {
    fprintf(stderr, "bizhub215-app: Unable to create the printer system (spool '%s', log '%s').\n", spool, logfile);
    return (NULL);
  }

  // This Mac only: loopback listeners, local-only Bonjour registrations.
  papplSystemSetHostName(system, "localhost");
  if (!papplSystemAddListeners(system, "localhost"))
  {
    papplLog(system, PAPPL_LOGLEVEL_FATAL, "Unable to listen on localhost:%d.", port);
    fprintf(stderr, "bizhub215-app: Unable to listen on localhost:%d (already running?).\n", port);
    papplSystemDelete(system);
    return (NULL);
  }

  memset(versions, 0, sizeof(versions));
  papplCopyString(versions[0].name, "bizhub215-app", sizeof(versions[0].name));
  papplCopyString(versions[0].sversion, KM_VERSION, sizeof(versions[0].sversion));
  sscanf(KM_VERSION, "%hu.%hu.%hu", versions[0].version + 0, versions[0].version + 1, versions[0].version + 2);
  papplSystemSetVersions(system, 1, versions);

  papplSystemSetFooterHTML(system, "bizhub215-app " KM_VERSION " &middot; unofficial driver, not affiliated with KONICA MINOLTA");
  papplSystemSetPrinterDrivers(system, (int)(sizeof(km_drivers) / sizeof(km_drivers[0])), km_drivers, km_autoadd_cb, NULL, km_driver_cb, NULL);
  papplSystemSetSaveCallback(system, (pappl_save_cb_t)papplSystemSaveState, km_state_file);

  if (!papplSystemLoadState(system, km_state_file) || !papplSystemFindPrinter(system, NULL, 0, NULL))
  {
    // First start: create the queue.  Bind it to the copier's serial number
    // if it is connected, else to "the first bizhub 215 on USB".
    km_usb_info_t	info;
    char		uri[256];
    pappl_printer_t	*printer;

    if ((val = cupsGetOption("device-uri", (cups_len_t)num_options, options)) != NULL && *val)
      papplCopyString(uri, val, sizeof(uri));	// e.g. socket://copier-ip:9100 (Ethernet)
    else if (km_usb_list(&info, 1) == 1)
      snprintf(uri, sizeof(uri), KM_USB_SCHEME "://%s", info.serial);
    else
      snprintf(uri, sizeof(uri), KM_USB_SCHEME "://");

    if ((printer = papplPrinterCreate(system, 0, KM_PRINTER_NAME, KM_DRIVER_NAME, KM_DEVICE_ID, uri)) != NULL)
    {
      papplPrinterSetLocation(printer, "USB");
      papplSystemSetDefaultPrinterID(system, papplPrinterGetID(printer));
      papplLog(system, PAPPL_LOGLEVEL_INFO, "Created printer for %s.", uri);
    }
  }

  // Scanner: same copier, same serial as the print queue.
  {
    pappl_printer_t	*printer = papplSystemFindPrinter(system, NULL, papplSystemGetDefaultPrinterID(system), NULL);
    static char		serial[64], admin[256], icon[256];
    km_escl_config_t	cfg;

    serial[0] = '\0';
    if (printer)
    {
      char uri[256];

      if (papplPrinterGetDeviceURI(printer) && !strncmp(papplPrinterGetDeviceURI(printer), KM_USB_SCHEME "://", strlen(KM_USB_SCHEME) + 3))
      {
        papplCopyString(uri, papplPrinterGetDeviceURI(printer) + strlen(KM_USB_SCHEME) + 3, sizeof(uri));
        uri[strcspn(uri, "/?")] = '\0';
        papplCopyString(serial, uri, sizeof(serial));
      }

      char resource[256];
      papplPrinterGetPath(printer, NULL, resource, sizeof(resource));
      snprintf(admin, sizeof(admin), "http://localhost:%d%s", port, resource);
      snprintf(icon, sizeof(icon), "http://localhost:%d/icon-md.png", port);
    }
    else
      snprintf(admin, sizeof(admin), "http://localhost:%d/", port);

    memset(&cfg, 0, sizeof(cfg));
    cfg.name       = KM_PRINTER_NAME;
    cfg.serial     = serial[0] ? serial : NULL;
    cfg.admin_url  = admin;
    cfg.icon_url   = printer ? icon : NULL;
    cfg.port       = escl_port;
    cfg.has_adf    = has_adf;
    cfg.adf_duplex = adf_duplex;
    cfg.log_cb     = escl_log;
    cfg.log_data   = system;

    if (!km_escl_start(&cfg))
      papplLog(system, PAPPL_LOGLEVEL_ERROR, "Scanning is unavailable (could not start the eSCL server).");
  }

  return (system);
}


//
// 'main()' - Main entry.
//

int
main(int argc, char *argv[])
{
  int ret;

  // Login item management is handled here: PAPPL treats any launch from
  // inside the .app bundle as "server" and would ignore these sub-commands.
  if ((ret = km_login_command(argc, argv)) >= 0)
    return (ret);

  ret = papplMainloop(argc, argv, KM_VERSION, NULL, (int)(sizeof(km_drivers) / sizeof(km_drivers[0])), km_drivers, km_autoadd_cb, km_driver_cb, NULL, NULL, system_cb, NULL, NULL);

  km_escl_stop();
  return (ret);
}
