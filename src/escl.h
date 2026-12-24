//
// eSCL ("AirScan", Mopria Scan) server for the bizhub 215 scanner.
//
// macOS finds the scanner through Bonjour (_uscan._tcp, registered for this
// Mac only) and talks to it with its built-in AirScan support: Image Capture,
// Preview, "Printers & Scanners" and any app using ImageCaptureCore.
//
// Copyright 2026 The bizhub215-app authors.
// SPDX-License-Identifier: GPL-3.0-or-later
//

#ifndef KM_ESCL_H
#  define KM_ESCL_H
#  include <stdbool.h>

typedef void (*km_log_cb_t)(void *data, int level, const char *message);

enum { KM_LOG_DEBUG, KM_LOG_INFO, KM_LOG_WARN, KM_LOG_ERROR };

typedef struct km_escl_config_s
{
  const char	*name;			// Bonjour service name
  const char	*serial;		// USB serial of the copier (NULL = first)
  const char	*admin_url;		// Web interface URL (may be NULL)
  const char	*icon_url;		// PNG icon URL (may be NULL)
  int		port;			// Port on 127.0.0.1 / ::1
  bool		has_adf;		// Document feeder installed?
  bool		adf_duplex;		// Feeder can scan both sides?
  km_log_cb_t	log_cb;
  void		*log_data;
} km_escl_config_t;

extern bool	km_escl_start(const km_escl_config_t *config);
extern void	km_escl_stop(void);

#endif // !KM_ESCL_H
