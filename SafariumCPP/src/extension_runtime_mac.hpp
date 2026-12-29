#pragma once
#include "image.hpp"
#include <functional>
#include <string>
#include <vector>
#include <cstdint>

class CefFrame;
namespace safarium { class WebTab; }
namespace safarium::extensions {
std::string unpackLocalArchive(const std::vector<uint8_t>& bytes, const std::string& destination,
                               std::vector<uint8_t>& key, void (*validate)(const uint8_t*, size_t));
bool showPanel(const void* owner, intptr_t window, double x, double y, double w, double h,
               const std::string& identifier, bool dark, bool incognito, WebTab* page, std::function<void()> remove);
bool ownsActivePanel(const void* owner);
void closePanel(const void* owner);
void deliverDescribedPage(WebTab* tab, int popupID, const std::string& id);
using Completion = std::function<void(bool, std::string)>;
enum class Operation { Load, Enable, PrivateAccess, Uninstall, RemoveDescribed, Details };
void configure(const std::string& profile);
std::string startupDirectories();
void ready();
bool closingBrowsers();
bool takeRegistryChange();
void storeRequest(CefFrame*, const std::string& name, const std::string& id);
void popout(const std::string& address, bool incognito, double width, double height, double left, double top);
void shutdown();
void perform(Operation op, const std::string& argument, bool value, Completion done);
void reloadRegistry();
struct Shortcut {
    std::string id, command, key;
};
const std::vector<Shortcut>& shortcuts();
bool sendCommand(const std::string& id, const std::string& command, bool incognito);
bool sidebarKeyEquivalent();
bool repeatingShortcut();
std::string rendererNames();
void registerBrowser(int id, bool add);
void setTab(int id, const std::string& url, const std::string& title, bool incognito, bool loading, const lg::Image& frame);
int resolvedTabID();
uint64_t revision();
struct Action {
    std::string id, badge;
    std::vector<uint8_t> icon;
    uint32_t badgeColor = 0x344D5D;
};
std::vector<Action> actions(bool icons);
struct MenuItem {
    std::string id, title;
    bool enabled, checked, separator;
    std::vector<MenuItem> children;
    std::vector<std::string> contexts;
};
struct ClickContext {
    std::string pageUrl, frameUrl, linkUrl, srcUrl, mediaType, selectionText;
    bool editable = false;
};
std::vector<MenuItem> menu(const std::string& id);
void click(const std::string& id, const std::string& item, const ClickContext& ctx = {});
bool takeURL(std::string& url, bool& incognito);
}
