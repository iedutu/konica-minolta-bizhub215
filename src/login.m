//
// Start-at-login registration (ServiceManagement SMAppService) for bizhub215-app.
//
// The launch agent's definition lives inside the app bundle
// (Contents/Library/LaunchAgents/local.bizhub215.app.plist); registering it
// makes launchd run "bizhub215-app server" in the user's session at every
// login, and lists the app under System Settings > General > Login Items.
//
// Copyright 2026 The bizhub215-app authors.
// SPDX-License-Identifier: GPL-3.0-or-later
//

#import <Foundation/Foundation.h>
#import <ServiceManagement/ServiceManagement.h>
#include "login.h"
#include <string.h>

#define KM_AGENT_PLIST	@"local.bizhub215.app.plist"


static const char *
status_string(SMAppServiceStatus status)
{
  switch (status)
  {
    case SMAppServiceStatusNotRegistered :
        return ("not registered");
    case SMAppServiceStatusEnabled :
        return ("enabled");
    case SMAppServiceStatusRequiresApproval :
        return ("requires approval in System Settings > General > Login Items");
    case SMAppServiceStatusNotFound :
        return ("not found (is the app bundle complete?)");
  }
  return ("unknown");
}


int
km_login_command(int argc, char *argv[])
{
  if (argc < 2 || (strcmp(argv[1], "register") && strcmp(argv[1], "unregister") && strcmp(argv[1], "login-status")))
    return (-1);

  @autoreleasepool
  {
    SMAppService	*service = [SMAppService agentServiceWithPlistName:KM_AGENT_PLIST];
    NSError		*error = nil;

    if (!strcmp(argv[1], "login-status"))
    {
      printf("%s\n", status_string(service.status));
      return (service.status == SMAppServiceStatusEnabled ? 0 : 1);
    }

    if (!strcmp(argv[1], "register"))
    {
      if (service.status == SMAppServiceStatusEnabled)
      {
        printf("Login item already enabled.\n");
        return (0);
      }

      if (![service registerAndReturnError:&error])
      {
        if (service.status == SMAppServiceStatusRequiresApproval)
        {
          fprintf(stderr, "bizhub215-app: Allow \"bizhub 215\" in System Settings > General > Login Items.\n");
          [SMAppService openSystemSettingsLoginItems];
          return (2);
        }

        fprintf(stderr, "bizhub215-app: Unable to register the login item: %s\n", error.localizedDescription.UTF8String);
        return (1);
      }

      printf("Login item %s.\n", status_string(service.status));
      return (service.status == SMAppServiceStatusEnabled ? 0 : 2);
    }

    // unregister
    if (service.status != SMAppServiceStatusNotRegistered && ![service unregisterAndReturnError:&error])
    {
      fprintf(stderr, "bizhub215-app: Unable to unregister the login item: %s\n", error.localizedDescription.UTF8String);
      return (1);
    }

    printf("Login item removed.\n");
    return (0);
  }
}
