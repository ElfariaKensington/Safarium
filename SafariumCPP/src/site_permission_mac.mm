#import "SXPermissionAlert.h"
#include "site_permission_mac.hpp"
#include "browser_alert.hpp"
#include <memory>
#include <utility>

namespace safarium {
std::function<void()> showBrowserAlert(intptr_t number, const lg::AlertOptions& options, lg::AlertCompletion reply) {
    NSWindow* parent = [NSApp windowWithWindowNumber:number];
    if (!parent.isVisible || !parent.isKeyWindow || parent.attachedSheet) return {};
    NSAlert* alert = [NSAlert new];
    alert.alertStyle = NSAlertStyleInformational;
    alert.icon = NSApp.applicationIconImage;
    alert.messageText = @(options.headline.c_str());
    alert.informativeText = @(options.informativeText.c_str());
    const auto actions = options.actions;
    for (const auto& action : actions) {
        NSButton* button = [alert addButtonWithTitle:@(action.title.c_str())];
        button.enabled = action.enabled;
        if (action.role == lg::AlertActionRole::Cancel) button.keyEquivalent = @"\033";
        if (action.role == lg::AlertActionRole::Destructive) {
            button.hasDestructiveAction = YES;
            button.keyEquivalent = @"";
        }
    }
    if (options.suppression) {
        alert.showsSuppressionButton = YES;
        alert.suppressionButton.title = @(options.suppression->title.c_str());
        alert.suppressionButton.state = options.suppression->checked ? NSControlStateValueOn : NSControlStateValueOff;
    }
    NSTextField* field = nil;
    if (options.prompt) {
        const auto& prompt = *options.prompt;
        field = prompt.secure ? [NSSecureTextField new] : [NSTextField new];
        field.frame = NSMakeRect(0, 0, 228, 24);
        field.stringValue = @(prompt.initialText.c_str());
        field.placeholderString = @(prompt.placeholder.c_str());
        alert.accessoryView = field;
        alert.window.initialFirstResponder = field;
    }
    auto pending = std::make_shared<lg::AlertCompletion>(std::move(reply));
    [alert beginSheetModalForWindow:parent completionHandler:^(NSModalResponse response) {
        auto done = std::exchange(*pending, {});
        if (!done) return;
        lg::AlertResult result;
        NSInteger index = response - NSAlertFirstButtonReturn;
        if (index >= 0 && size_t(index) < actions.size() && actions[index].enabled) {
            result.actionID = actions[index].id;
            if (actions[index].role != lg::AlertActionRole::Cancel) {
                result.kind = lg::AlertResultKind::Action;
                if (field) result.promptText = field.stringValue.UTF8String ?: "";
                result.suppressionChecked = alert.suppressionButton.state == NSControlStateValueOn;
            }
        }
        if (field) field.stringValue = @"";
        done(std::move(result));
    }];
    if (field) {
        [alert.window makeFirstResponder:field];
        if (options.prompt->selectOnOpen) [field selectText:nil];
        else field.currentEditor.selectedRange = NSMakeRange(field.stringValue.length, 0);
    }
    return [alert, pending] {
        *pending = {};
        NSWindow* sheet = alert.window;
        if (sheet.sheetParent) [sheet.sheetParent endSheet:sheet returnCode:NSModalResponseAbort];
    };
}

std::function<void()> showSitePermissionSheet(intptr_t number, const std::string& question,
                                              const std::string& detail, std::function<void(bool)> reply) {
    lg::AlertOptions options;
    options.headline = question;
    options.informativeText = detail;
    options.actions = {{1, "Allow", lg::AlertActionRole::Default}, {2, "Don’t Allow", lg::AlertActionRole::Cancel}};
    return showBrowserAlert(number, options, [reply = std::move(reply)](lg::AlertResult result) {
        reply(result.kind == lg::AlertResultKind::Action && result.actionID == 1);
    });
}
}
