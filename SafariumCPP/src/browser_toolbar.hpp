#pragma once
#include "context_menu.hpp"
#include "download_popover.hpp"

namespace lg {

struct ToolbarButton : ToolbarIcon {
    std::string toolTip;
    std::string badge;
    Vec4 badgeColor = Vec4::hex(0x344D5D);
};
// One continuous glass surface, with individual hover and capture targets.
class ToolbarGroup {
  public:
    GlassStyleOverride glassStyle;
    std::vector<ToolbarButton> buttons;
    Rect frame;
    bool separators = false;
    Rect cell(int i) const;
    int hit(Vec2 p) const;
    void tick(float dt, int hovered, int pressed);
    void draw(const ElementContext &, DrawList &) const;

  private:
    ToolbarPress press_;
    int hovered_ = -1, pressed_ = -1;
};

struct BrowserTab {
    std::string title, address;
    ToolbarArtwork favicon{};
    bool pinned = false;
    ToolbarArtwork pageIndicator{}; // Optional replacement for the disclosure chevron.
};

struct ClosedTab : BrowserTab { int index; };

class BrowserToolbar {
  public:
    enum class Action {
        Sidebar,
        Back,
        Forward,
        Extension,
        Share,
        Overview,
        Navigate,
        Reload,
        Duplicate,
        Select,
        Close,
        NewTab,
        Reopen,
        Pin,
        ManageExtension,
        CustomizeToolbar,
        CopyAddress
    };
    std::function<void(Action, int)> onAction;
    std::function<void(int)> windowAction;
    std::vector<BrowserTab> tabs;
    std::vector<ClosedTab> recentlyClosed;
    std::function<void(const std::vector<int>&)> onReorder;
    int selected = 0;
    TabTransition transition;
    ToolbarGroup extensions;
    ToolbarGroup &sidebarGroup() { return side_; }
    ToolbarGroup &navigationGroup() { return nav_; }
    ToolbarGroup &actionGroup() { return tools_; }
    std::function<void()> preparePageMenu;
    std::vector<ContextMenu::Item> pageItems;
    std::function<void(int)> onPageItem;
    // Hosts can insert their own actions, groups and submenus at open time.
    using MenuBuilder = std::function<void(int, std::vector<ContextMenu::Item> &)>;
    MenuBuilder prepareTabMenu, prepareExtensionMenu;
    bool sidebarVisible = false;
    // Set to the right edge of the docked sidebar in window coordinates.
    // Keep the window lights and sidebar controls in the leading region.
    float sidebarInset = 0;
    float contentLeft() const { return contentLeft_; }
    // Hosts supply the optional focus panel content. Its coordinate space is
    // the same as the toolbar. Put labels and icons on the overlay tier.
    std::function<void(const ElementContext &, DrawList &, Rect)> drawAddressContent;
    std::function<void(const InputEvent &, Rect)> addressInput;
    Rect addressPanel() const;
    // The host can supply its system text selection color.
    std::optional<Vec4> addressSelectionColor;
    float addressPanelHeight = 560;
    bool showTabPreviews = true;
    // Paint optional host content inside the detached tab card on the overlay tier.
    std::function<void(const ElementContext &, DrawList &, int, Rect)> drawDragPreview;
    // Release outside the strip. The host owns any transfer between windows.
    std::function<void(int, Vec2)> onTabDetach;
    bool showPageDisclosure = false;
    GlassStyleOverride panelStyle;
    float toolTipDelay = .65f;
    DownloadPopover downloads;
    bool canGoBack = true, canGoForward = false, canShare = true;
    bool showDownloads = true;
    TrafficLightsConfig lights;

    BrowserToolbar();
    // Call after changing the public model or resizing. Coordinates are in points.
    void layout(float width, float height);
    bool input(const InputEvent &);
    void tick(float dt);
    void draw(ElementContext, DrawList &, Renderer &);
    bool isEmptyTitlebar(float x, float y) const;
    bool active() const { return active_; }
    bool editing() const { return editing_; }
    bool menuOpen() const { return menu_.isOpen(); }
    Rect tabRect(int i) const;
    Rect downloadButton() const;
    void select(int i);
    void newTab();
    void moveTab(int from, int to);
    void closeTab(int i);
    void focusAddress();

  private:
    bool sidebarHeader_ = false;
    float contentLeft_ = 0;
    enum class Part { Empty, Light, Side, Nav, Extension, Tools, Tab, MiddleClose, Close, Page, Reload, Editor };
    struct Hit {
        Part part = Part::Empty;
        int i = -1;
        bool operator==(const Hit &) const = default;
    };
    ToolbarGroup side_, nav_, tools_;
    ContextMenu menu_;
    TextEditState edit_;
    float dwell_ = 0;
    float width_ = 0, height_ = 0, time_ = 0, hold_ = 0;
    Rect track_;
    std::vector<Rect> slots_;
    Vec2 mouse_{-100, -100}, origin_;
    Hit down_, hover_;
    bool active_ = true, editing_ = false, dragging_ = false, picked_ = false;
    int original_ = -1;
    bool recentMenu_ = false;
    float popupRoom_ = 0;
    void openRecent();
    int target_ = -1, menuTab_ = -1, first_ = 0, visible_ = 0;
    // Only placement interpolates. Input and text switch immediately.
    AddressSlide addressSlide_;
    Spring1D focus_{0, .18f, .93f};
    Rect previousPill_{};
    Rect selectionRect() const;
    int departing_ = -1;
    float switchTime_ = 0;
    std::vector<Rect> previousSlots_;
    void beginSwitch(int i);
    TabDrag drag_;
    std::vector<Rect> dragSlots_;
    void updateDrag();
    void drawDrag(const ElementContext &, DrawList &, Renderer &);
    int hoveredTab_ = -1;
    // Title measurements are available at draw time. Keep the matching hit
    // center even when the favicon is currently visible instead of Close.
    std::vector<float> closeOffsets_;
    TabControls controls(Rect r, bool editor, bool hasIndicator) const;
    bool actionsVisible_ = false;
    Hit hit(Vec2) const;
    void cancel();
    void activate(Hit);
    void context(Hit);
    void command(int);
    void send(Action, int);
    void applyOrder(const std::vector<int>& order);
    void drawToolTip(const ElementContext &, DrawList &, Renderer &) const;
    void drawTabs(const ElementContext &, DrawList &, Renderer &);
    void drawTab(const ElementContext &, DrawList &, Renderer &, int, Rect, bool moving, bool current);
};

} // namespace lg
