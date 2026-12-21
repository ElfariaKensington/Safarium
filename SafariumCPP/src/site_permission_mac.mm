#import "SXPermissionAlert.h"
#include "site_permission_mac.hpp"
#include <memory>
#include <utility>

namespace safarium {
std::function<void()> showSitePermissionSheet(intptr_t number, const std::string& question,
                                              const std::string& detail, std::function<void(bool)> reply) {
    NSWindow* parent = [NSApp windowWithWindowNumber:number];
    if (!parent.isVisible || !parent.isKeyWindow || parent.attachedSheet) return {};
    NSAlert* alert = SXMakePermissionAlert(@(question.c_str()), @(detail.c_str()));
    auto pending = std::make_shared<std::function<void(bool)>>(std::move(reply));
    [alert beginSheetModalForWindow:parent completionHandler:^(NSModalResponse result) {
        if (auto done = std::exchange(*pending, {})) done(result == NSAlertFirstButtonReturn);
    }];
    return [alert, pending] {
        *pending = {};
        NSWindow* sheet = alert.window;
        if (sheet.sheetParent) [sheet.sheetParent endSheet:sheet returnCode:NSModalResponseAbort];
    };
}
}
