#pragma once
#import <AppKit/AppKit.h>

static inline NSAlert* SXMakePermissionAlert(NSString* question, NSString* detail) {
  NSAlert* alert = [[NSAlert alloc] init];
  alert.alertStyle = NSAlertStyleInformational;
  alert.icon = NSApp.applicationIconImage;
  alert.messageText = question;
  alert.informativeText = detail ?: @"";
  [alert addButtonWithTitle:@"Allow"];
  [alert addButtonWithTitle:@"Don’t Allow"];
  alert.buttons[1].keyEquivalent = @"\033";
  return alert;
}
