#include "toolbar_customization.hpp"
#include "browser_settings.hpp"
#include "json_lite.hpp"

#include <algorithm>
#include <array>
#include <filesystem>
#include <fstream>

namespace safarium {
namespace {
using Item = ToolbarItem;
using Items = std::vector<Item>;

struct ItemInfo {
    Item item;
    const char* id;
    const char* label;
    const char* symbol;
    bool action = false;
};
constexpr std::array itemInfo = {
    ItemInfo{Item::sidebar, "sidebar", "Sidebar", "sidebar.left"},
    ItemInfo{Item::backForward, "backForward", "Back/Forward", "chevron.left.chevron.right"},
    ItemInfo{Item::downloads, "downloads", "Downloads", "arrow.down.circle", true},
    ItemInfo{Item::share, "share", "Share", "square.and.arrow.up", true},
    ItemInfo{Item::newTab, "newTab", "New Tab", "plus", true},
    ItemInfo{Item::tabOverview, "tabOverview", "Tab Overview", "square.on.square", true},
    ItemInfo{Item::addressBar, "addressBar", "Address and Search", "magnifyingglass"},
    ItemInfo{Item::startPage, "startPage", "Start Page", "square.grid.2x2", true},
    ItemInfo{Item::home, "home", "Home", "house", true},
    ItemInfo{Item::history, "history", "History", "clock.arrow.circlepath", true},
    ItemInfo{Item::bookmarks, "bookmarks", "Bookmarks", "book", true},
    ItemInfo{Item::zoom, "zoom", "Zoom", "textformat.size", true},
    ItemInfo{Item::reload, "reload", "Reload", "arrow.clockwise", true},
    ItemInfo{Item::settings, "settings", "Settings", "gearshape", true},
    ItemInfo{Item::print, "print", "Print", "printer", true},
    ItemInfo{Item::webInspector, "webInspector", "Web Inspector", "ladybug", true},
    ItemInfo{Item::privacyReport, "privacyReport", "Privacy Report", "shield.lefthalf.filled", true},
    ItemInfo{Item::flexibleSpace, "flexibleSpace", "Flexible Space", ""},
    ItemInfo{Item::fixedSpace, "fixedSpace", "Space", ""},
};
const Items defaultRight = {Item::downloads, Item::share, Item::newTab, Item::tabOverview};
const Items defaultClusters = {Item::sidebar, Item::backForward, Item::privacyReport};

const ItemInfo* info(Item item) {
    auto it = std::find_if(itemInfo.begin(), itemInfo.end(), [item](const auto& x) { return x.item == item; });
    return it == itemInfo.end() ? nullptr : &*it;
}
bool contains(const Items& items, Item item) {
    return std::find(items.begin(), items.end(), item) != items.end();
}
bool isCluster(Item item) { return contains(defaultClusters, item); }
void insertAt(Items& items, Item item, int index) {
    const auto offset = index == -1 ? items.size() : size_t(std::clamp(index, 0, static_cast<int>(items.size())));
    items.insert(items.begin() + offset, item);
}
Json encode(const Items& items) {
    Json array = Json::array();
    for (const auto item : items) if (const auto* data = info(item)) array.push(data->id);
    return array;
}
template<class Predicate>
Items decode(const Json& array, Predicate accepts, bool clusters = false) {
    Items items;
    for (const auto& value : array.aval) {
        const auto id = value.asString();
        // The Swift cluster model calls the standalone Privacy Report shield privacyShield.
        if (clusters && id == "privacyShield") { items.push_back(Item::privacyReport); continue; }
        auto it = std::find_if(itemInfo.begin(), itemInfo.end(), [&](const auto& x) { return id == x.id; });
        if (it != itemInfo.end() && accepts(it->item)) items.push_back(it->item);
    }
    return items;
}
float spacerWidth(const Items& items) {
    float width = 0;
    for (auto item : items) width += item == Item::flexibleSpace ? 56.0f : 24.0f;
    return width;
}
} // namespace

bool isSpacer(ToolbarItem item) { return item == Item::flexibleSpace || item == Item::fixedSpace; }
bool isMovableAction(ToolbarItem item) { const auto* data = info(item); return data && data->action; }
std::string toolbarItemLabel(ToolbarItem item) { const auto* data = info(item); return data ? data->label : ""; }
std::string toolbarItemSymbol(ToolbarItem item) { const auto* data = info(item); return data ? data->symbol : ""; }

ToolbarCustomizationStore::ToolbarCustomizationStore(bool isPrivate, bool persistChanges)
    : rightActionOrder(defaultRight), leftClusters(defaultClusters),
      filePath_(persistChanges ? BrowserSettingsStore::appSupportDir() +
                (isPrivate ? "/toolbar-customization-private.json" : "/toolbar-customization.json") : "") {
    if (persistChanges) load(isPrivate);
    lastState_ = serializedState();
}

float ToolbarCustomizationStore::leftSpacerExtraWidth() const { return spacerWidth(leftSpacers_); }
float ToolbarCustomizationStore::rightSpacerExtraWidth() const { return spacerWidth(rightSpacers_); }

bool ToolbarCustomizationStore::showsStandalonePrivacyShield() const {
    return !standaloneShieldRemoved_ && !contains(leftActionOrder, Item::privacyReport) &&
           !contains(rightActionOrder, Item::privacyReport);
}

bool ToolbarCustomizationStore::isVisibleInToolbar(ToolbarItem item) const {
    if (!info(item)) return false;
    if (item == Item::privacyReport) return showsStandalonePrivacyShield() ||
        contains(leftActionOrder, item) || contains(rightActionOrder, item);
    if (isMovableAction(item)) return contains(leftActionOrder, item) || contains(rightActionOrder, item);
    if (isSpacer(item)) return contains(leftSpacers_, item) || contains(rightSpacers_, item);
    return !contains(hiddenDefaultIDs_, item);
}

void ToolbarCustomizationStore::normalizeClusters() {
    Items seen;
    auto normalize = [&](Items& items) {
        std::erase_if(items, [&](Item item) {
            if (!isCluster(item) || contains(seen, item)) return true;
            seen.push_back(item);
            return false;
        });
    };
    normalize(leftClusters);
    normalize(rightClusters);
    for (auto item : defaultClusters) if (!contains(seen, item)) leftClusters.push_back(item);
    auto sidebar = std::find(leftClusters.begin(), leftClusters.end(), Item::sidebar);
    if (sidebar != leftClusters.end()) std::rotate(leftClusters.begin(), sidebar, sidebar + 1);
}

void ToolbarCustomizationStore::placeCluster(ToolbarItem item, ToolbarSide side, int index) {
    if (!isCluster(item)) return;
    std::erase(leftClusters, item);
    std::erase(rightClusters, item);
    insertAt(side == ToolbarSide::left ? leftClusters : rightClusters, item, index);
    if (item == Item::privacyReport) {
        standaloneShieldRemoved_ = false;
        std::erase(leftActionOrder, item);
        std::erase(rightActionOrder, item);
    }
    normalizeClusters();
    persist();
}
void ToolbarCustomizationStore::placeCluster(ToolbarItem item, ToolbarSide side, std::optional<int> index) {
    placeCluster(item, side, index ? std::max(*index, 0) : -1);
}

void ToolbarCustomizationStore::splitClusters(const std::set<ToolbarItem>& movingToRight) {
    auto all = leftClusters;
    all.insert(all.end(), rightClusters.begin(), rightClusters.end());
    leftClusters.clear();
    rightClusters.clear();
    for (auto item : all) (movingToRight.contains(item) ? rightClusters : leftClusters).push_back(item);
    normalizeClusters();
    persist();
}

void ToolbarCustomizationStore::placeAction(ToolbarItem item, ToolbarSide side, int index) {
    if (!isMovableAction(item)) return;
    std::erase(leftActionOrder, item);
    std::erase(rightActionOrder, item);
    if (item == Item::privacyReport) standaloneShieldRemoved_ = false;
    insertAt(side == ToolbarSide::left ? leftActionOrder : rightActionOrder, item, index);
    persist();
}
void ToolbarCustomizationStore::placeAction(ToolbarItem item, ToolbarSide side, std::optional<int> index) {
    placeAction(item, side, index ? std::max(*index, 0) : -1);
}

void ToolbarCustomizationStore::addSpacer(ToolbarItem item, ToolbarSide side) {
    if (!isSpacer(item)) return;
    auto& spacers = side == ToolbarSide::left ? leftSpacers_ : rightSpacers_;
    if (spacers.size() >= 3) return;
    spacers.push_back(item);
    persist();
}

void ToolbarCustomizationStore::moveSpacer(size_t index, std::optional<ToolbarSide> destination) {
    auto& source = index < leftSpacers_.size() ? leftSpacers_ : rightSpacers_;
    if (&source == &rightSpacers_) index -= leftSpacers_.size();
    if (index >= source.size()) return;
    if (destination) {
        auto& target = *destination == ToolbarSide::left ? leftSpacers_ : rightSpacers_;
        if (&source == &target || target.size() >= 3) return;
        target.push_back(source[index]);
    }
    source.erase(source.begin() + index);
    persist();
}

void ToolbarCustomizationStore::setVisible(bool visible, ToolbarItem item) {
    if (!info(item)) return;
    if (item == Item::privacyReport && visible) {
        if (!contains(leftActionOrder, item) && !contains(rightActionOrder, item)) standaloneShieldRemoved_ = false;
    } else if (isMovableAction(item)) {
        if (visible && !isVisibleInToolbar(item)) {
            auto position = std::find(defaultRight.begin(), defaultRight.end(), item);
            const int index = position == defaultRight.end() ? 0 : int(position - defaultRight.begin());
            placeAction(item, ToolbarSide::right, index);
            return;
        } else if (!visible) {
            if (item == Item::privacyReport) standaloneShieldRemoved_ = true;
            std::erase(leftActionOrder, item);
            std::erase(rightActionOrder, item);
        }
    } else if (isSpacer(item)) {
        if (visible) { addSpacer(item, ToolbarSide::left); return; }
        std::erase(leftSpacers_, item);
        std::erase(rightSpacers_, item);
    } else {
        if (visible) std::erase(hiddenDefaultIDs_, item);
        else if (!contains(hiddenDefaultIDs_, item)) hiddenDefaultIDs_.push_back(item);
    }
    persist();
}

void ToolbarCustomizationStore::toggle(ToolbarItem item) { setVisible(!isVisibleInToolbar(item), item); }

void ToolbarCustomizationStore::resetToDefaults() {
    hiddenDefaultIDs_.clear();
    leftActionOrder.clear();
    rightActionOrder = defaultRight;
    leftClusters = defaultClusters;
    rightClusters.clear();
    leftSpacers_.clear();
    rightSpacers_.clear();
    standaloneShieldRemoved_ = false;
    persist();
}

void ToolbarCustomizationStore::load(bool isPrivate) {
    Json root;
    if (!Json::loadFile(filePath_, root) || !root.isObject()) return;
    const auto hidden = [](Item item) { return !isMovableAction(item) && !isSpacer(item); };
    hiddenDefaultIDs_ = decode(root.get("hiddenDefaultIDs"), hidden);
    if (root.get("rightActionOrder").isArray()) {
        leftActionOrder = decode(root.get("leftActionOrder"), isMovableAction);
        rightActionOrder = decode(root.get("rightActionOrder"), isMovableAction);
    } else if (!isPrivate && (root.get("enabledExtraIDs").isArray() || root.get("hiddenDefaultIDs").isArray())) {
        // Support a version-one JSON layout if imported into the standard profile.
        auto oldHidden = decode(root.get("hiddenDefaultIDs"), [](Item) { return true; });
        rightActionOrder = decode(root.get("enabledExtraIDs"), isMovableAction);
        for (auto item : defaultRight) if (!contains(oldHidden, item) && !contains(rightActionOrder, item)) rightActionOrder.push_back(item);
    }
    Items seen;
    for (auto* order : {&leftActionOrder, &rightActionOrder}) std::erase_if(*order, [&](Item item) {
        if (contains(seen, item)) return true;
        seen.push_back(item);
        return false;
    });
    leftSpacers_ = decode(root.get("leftSpacers"), isSpacer);
    rightSpacers_ = decode(root.get("rightSpacers"), isSpacer);
    if (leftSpacers_.size() > 3) leftSpacers_.resize(3);
    if (rightSpacers_.size() > 3) rightSpacers_.resize(3);
    if (root.get("leftClusters").isArray()) leftClusters = decode(root.get("leftClusters"), isCluster, true);
    if (root.get("rightClusters").isArray()) rightClusters = decode(root.get("rightClusters"), isCluster, true);
    standaloneShieldRemoved_ = root.get("standaloneShieldRemoved").asBool();
    normalizeClusters();
}

std::string ToolbarCustomizationStore::serializedState() const {
    Json root = Json::object();
    root["version"] = 2;
    root["hiddenDefaultIDs"] = encode(hiddenDefaultIDs_);
    root["leftActionOrder"] = encode(leftActionOrder);
    root["rightActionOrder"] = encode(rightActionOrder);
    root["leftClusters"] = encode(leftClusters);
    root["rightClusters"] = encode(rightClusters);
    root["leftSpacers"] = encode(leftSpacers_);
    root["rightSpacers"] = encode(rightSpacers_);
    root["standaloneShieldRemoved"] = standaloneShieldRemoved_;
    return root.dump(2) + "\n";
}

void ToolbarCustomizationStore::persist() {
    auto state = serializedState();
    if (state == lastState_) return;
    lastState_ = state;
    ++revision;
    if (filePath_.empty()) return;
    std::error_code ec;
    std::filesystem::create_directories(std::filesystem::path(filePath_).parent_path(), ec);
    auto temporary = filePath_ + ".tmp";
    {
        std::ofstream out(temporary, std::ios::binary | std::ios::trunc);
        if (!out) return;
        out << state;
        out.close();
        if (!out) { std::filesystem::remove(temporary, ec); return; }
    }
    std::filesystem::rename(temporary, filePath_, ec);
    if (ec) std::filesystem::remove(temporary, ec);
}

} // namespace safarium
