//
// Start-at-login registration (ServiceManagement SMAppService) for bizhub215-app.
//
// Copyright 2026 The bizhub215-app authors.
// SPDX-License-Identifier: GPL-3.0-or-later
//

#ifndef KM_LOGIN_H
#  define KM_LOGIN_H

// Handle "register", "unregister" and "login-status"; returns -1 if argv[1] is none of them,
// else the process exit status.
extern int	km_login_command(int argc, char *argv[]);

#endif // !KM_LOGIN_H
