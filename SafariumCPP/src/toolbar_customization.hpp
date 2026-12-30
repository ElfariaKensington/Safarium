#pragma once

#include <cstdint>
#include <string>
#include <optional>
#include <set>
#include <vector>

namespace safarium {

enum class ToolbarItem {
    sidebar, backForward, downloads, share, newTab, tabOverview, addressBar,
    startPage, home, history, bookmarks, zoom, reload, settings, print,
    webInspector, privacyReport, flexibleSpace, fixedSpace
};
enum class ToolbarSide { left, right };

bool isSpacer(ToolbarItem item);
bool isMovableAction(ToolbarItem item);
std::string toolbarItemLabel(ToolbarItem item);
std::string toolbarItemSymbol(ToolbarItem item);

class ToolbarCustomizationStore {
public:
    explicit ToolbarCustomizationStore(bool isPrivate = false, bool persistChanges = true);
    std::vector<ToolbarItem> leftActionOrder, rightActionOrder;
    std::vector<ToolbarItem> leftClusters, rightClusters;
    uint64_t revision = 0;

    const std::vector<ToolbarItem>& leftSpacers() const { return leftSpacers_; }
    const std::vector<ToolbarItem>& rightSpacers() const { return rightSpacers_; }
    float leftSpacerExtraWidth() const;
    float rightSpacerExtraWidth() const;
    bool isVisibleInToolbar(ToolbarItem item) const;
    bool showsStandalonePrivacyShield() const;
    ToolbarCustomizationStore previewCopy() const {
        auto copy = *this;
        copy.filePath_.clear();
        return copy;
    }
    void toggle(ToolbarItem item);
    void setVisible(bool visible, ToolbarItem item);
    void placeAction(ToolbarItem item, ToolbarSide side, int index = -1);
    void placeCluster(ToolbarItem item, ToolbarSide side, int index = -1);
    void placeCluster(ToolbarItem item, ToolbarSide side, std::optional<int> index);
    void placeAction(ToolbarItem item, ToolbarSide side, std::optional<int> index);
    void splitClusters(const std::set<ToolbarItem>& movingToRight);
    void addSpacer(ToolbarItem item, ToolbarSide side);
    void moveSpacer(size_t index, std::optional<ToolbarSide> destination);
    void resetToDefaults();

private:
    std::string filePath_, lastState_;
    std::vector<ToolbarItem> hiddenDefaultIDs_, leftSpacers_, rightSpacers_;
    bool standaloneShieldRemoved_ = false;
    void normalizeClusters();
    void load(bool isPrivate);
    void persist();
    std::string serializedState() const;
};

} // namespace safarium
