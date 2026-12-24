#pragma once
#include "context_menu.hpp"
#include "download_popover.hpp"
#include "elastic_scroll.hpp"
#include "toolbar_customization.hpp"
#include <set>

namespace lg {

struct ToolbarButton : ToolbarIcon {
    ToolbarButton() { pressedTint = hoverTint; }
    bool placeholder = false;
    // Keep hit testing at the destination while drawing the remaining travel.
    struct Movement {
        Vec2 delta{};
        float remaining = 0;
        Vec2 offset() const { return delta * (remaining * remaining); }
        void start(Vec2 distance) { delta = distance; remaining = 1; }
    } movement;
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
    void tick(float dt, int hovered, int pressed, std::optional<Vec2> pointer = {}, bool reducedMotion = false);
    void draw(const ElementContext &, DrawList &, float wiggleTime = -1.f,
              int extensionStart = -1, float extensionTime = -1.f) const;

  private:
    friend class BrowserToolbar;
    float leadingWidth_ = 0, surfaceOpacity_ = 1;
    std::vector<Rect> customCells_;
    ToolbarPress press_;
    GlassInteractionState dragMotion_;
    int hovered_ = -1, pressed_ = -1, shineCell_ = -1;
};

struct BrowserTab {
    std::string title, address;
    ToolbarArtwork favicon{};
    bool pinned = false;
    bool isWebPage() const { return address.starts_with("https://") || address.starts_with("http://"); }
    ToolbarArtwork pageIndicator{}; // Optional page status artwork.
};

struct ClosedTab : BrowserTab {
    int index = 0;
    std::vector<std::string> backUrls;
    std::vector<std::string> forwardUrls;
};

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
        DuplicateSelection,
        Select,
        Close,
        NewTab,
        Reopen,
        Pin,
        ManageExtension,
        CustomizeToolbar,
        CopyAddress,
        Stop,
        Audio
    };
    std::function<void(Action, int)> onAction;
    safarium::ToolbarCustomizationStore* customization = nullptr;
    bool customizing = false;
    std::optional<safarium::ToolbarItem> draggedItem;
    std::optional<Vec2> dragDestination;
    void moveSpacer(Vec2 source, std::optional<Vec2> destination);
    std::function<void(safarium::ToolbarItem)> onCustomAction;
    std::optional<safarium::ToolbarItem> customizableItemAt(Vec2 point) const;
    void placeCustomItem(safarium::ToolbarItem, Vec2 point);
    std::function<void(int)> windowAction;
    std::vector<BrowserTab> tabs;
    std::vector<ClosedTab> recentlyClosed;
    std::function<void(const std::vector<int>&)> onReorder;
    int selected = 0;
    TabTransition transition;
    ToolbarGroup extensions;
    std::vector<std::string> extensionZones;
    std::string extensionDropZone(float x, const std::string& previous) const;
    ToolbarGroup &sidebarGroup() { return side_; }
    ToolbarGroup &navigationGroup() { return nav_; }
    ToolbarGroup &actionGroup() { return tools_; }
    std::function<void()> preparePageMenu;
    std::vector<ContextMenu::Item> pageItems;
    std::function<void(int)> onPageItem;
    std::function<void(bool)> onDistractionControlFinished;
    void setDistractionControlMode(bool active, size_t sessionHiddenCount = 0);
    void setHiddenDistractingItemsCount(size_t count) { hiddenDistractingItemsCount_ = count; }
    // Hosts can insert their own actions, groups and submenus at open time.
    using MenuBuilder = std::function<void(int, std::vector<ContextMenu::Item> &)>;
    MenuBuilder prepareTabMenu, prepareExtensionMenu;
    std::function<void(bool, bool, std::vector<ContextMenu::Item>&)> prepareHistoryMenu;
    bool sidebarVisible = false;
    bool privateMode = false;
    // Set to the right edge of the docked sidebar in window coordinates.
    // Keep the window lights and sidebar controls in the leading region.
    float sidebarInset = 0;
    float contentLeft() const { return contentLeft_; }
    // Hosts supply the optional focus panel content. Its coordinate space is
    // the same as the toolbar. Put labels and icons on the overlay tier.
    std::function<void(const ElementContext &, DrawList &, Rect)> drawAddressContent;
    std::function<void(const InputEvent &, Rect)> addressInput;
    std::function<void(const std::string&)> onAddressEdited;
    std::function<bool(const InputEvent&)> addressKey;
    bool showFullWebsiteAddress = false;
    bool overviewActive = false;
    void setOverviewActive(bool active, bool snapNavigation = false);
    bool alwaysShowTabTitles = false;
    bool cmdNumberSwitch = true;
    std::string tabLayout = "compact";
    bool pageLoading = false;
    void updateLoadingProgress(uint64_t tabID, float rawProgress, bool loading, const std::string& url);
    void beginImmediateReloadFeedback(uint64_t tabID) { immediateProgressTab_ = tabID; }
    float loadingProgressFraction() const { return loadProgressWidth_.value(); }
    float loadingProgressOpacity() const { return loadProgressOpacity_.value(); }
    std::function<Rect(int)> separateTabRect;
    std::string displayAddress(const BrowserTab& tab) const;
    Rect addressPanel() const;
    float addressPanelScrollY() const;
    struct AddressInlineCompletion {
        std::string suffix;
        bool suffixSelected = false;
        ToolbarArtwork iconOverride{};
        std::string symbolOverride;
    };
    AddressInlineCompletion addressCompletion;
    void setAddressCompletion(std::string fullText, size_t selectFromByte,
                              std::string suffix = {}, bool suffixSelected = false,
                              ToolbarArtwork iconOverride = {}, std::string symbolOverride = {});
    void setAddressVisualHint(std::string suffix = {},
                              ToolbarArtwork iconOverride = {}, std::string symbolOverride = {});
    void clearAddressCompletion() { addressCompletion = {}; }
    const std::string& addressEditorText() const { return edit_.text; }
    size_t addressCaretByte() const { return edit_.caret; }
    size_t addressSelectionStart() const { return edit_.selMin(); }
    size_t addressSelectionEnd() const { return edit_.selMax(); }
    bool addressHasSelection() const { return edit_.hasSelection(); }
    void scrollAddressRowIntoView(float rowTop, float rowBottom);

    // The host can supply its system text selection color.
    std::optional<Vec4> addressSelectionColor;
    float addressPanelHeight = 560;
    bool showTabPreviews = true;
    void setReducedMotion(bool reduced);
    // Paint optional host content inside the detached tab card on the overlay tier.
    std::function<void(const ElementContext &, DrawList &, int, Rect)> drawDragPreview;
    void drawSingleTabDragPreview(const ElementContext&, DrawList&, Renderer&, int index, Vec2 pointer);
    // Paint the full top-anchored snapshot behind the preview footer.
    std::function<void(const ElementContext &, DrawList &, int, Rect)> drawHoverPreview;
    int previewTab() const { return previewTab_; }
    Rect previewRect() const { return previewFrame_; }
    void dismissTabPreview();
    // The host owns the drop, including moving the existing single-tab window.
    std::function<void(int, Vec2)> onTabDetach;
    std::function<bool()> privacyPopoverOpen;
    std::function<std::optional<Vec4>()> privacyShieldTint;
    std::function<std::string()> privacyShieldToolTip;
    bool favoritesBarVisible = false;
    GlassStyleOverride panelStyle;
    float toolTipDelay = .65f;
    DownloadPopover downloads;
    void triggerDownloadBounce();
    bool canGoBack = true, canGoForward = false, canShare = true;
    bool showDownloads = true;
    TrafficLightsConfig lights;

    BrowserToolbar();
    // Call after changing the public model or resizing. Coordinates are in points.
    void layout(float width, float height);
    bool input(const InputEvent &);
    bool capturesPointer() const { return down_.part != Part::Empty || previewPressed_; }
    bool dragging() const { return dragging_; }
    bool dragDetached() const { return dragging_ && drag_.outside; }
    int draggedTab() const { return dragging_ ? down_.i : -1; }
    Rect visualTrackRect() const { return (dragging_ && dragTrack_.w > 0.f) ? dragTrack_ : track_; }
    void setExternalDragHover(bool hovered, float targetPillWidth = 0.f, float targetPillHeight = 30.f);
    float externalDragMorph() const { return externalMorph_; }
    void setExternalDrop(int insertionIndex, bool pinned = false);
    void clearExternalDrop(bool animateClose = true);
    int externalDropIndex() const { return externalDropIndex_; }
    Rect externalDropSlotRect() const;
    Rect detachedPreviewAt(Vec2 pointer) const;
    std::vector<Rect> captureVisualTabRects() const;
    void beginDropReflow(std::vector<Rect> fromSlots, int insertedIndex = -1, Rect incomingStart = {});
    bool isDropReflowActive() const { return !dropFromSlots_.empty(); }
    void tick(float dt);
    void advanceIdleClock(float extraSeconds) { if (extraSeconds > 0.f) time_ += extraSeconds; }
    bool hasActiveAnimation() const;
    double nextIdleWakeSeconds(float currentTime) const;
    void draw(ElementContext, DrawList &, Renderer &, const ElementContext* sidebarContext = nullptr,
              std::optional<bool> darkWindow = {});
    bool isEmptyTitlebar(float x, float y) const;
    bool active() const { return active_; }
    bool editing() const { return editing_; }
    bool menuOpen() const { return menu_.isOpen(); }
    Rect tabRect(int i) const;
    Rect downloadButton() const;
    Rect actionButtonFrame(safarium::ToolbarItem item) const;
    void select(int i);
    void newTab();
    void moveTab(int from, int to);
    void togglePin(int index);
    void arrangeTabs(bool byWebsite);
    enum class CloseRange { Left, Right, Others };
    void closeTabsAround(int index, CloseRange range);
    void closeSelection();
    void clearSelection();
    void modifyTabSelection(int index, bool range);
    void openTabContextMenu(int index, Vec2 point);
    const std::set<int>& multiSelection() const { return selection_; }
    // The host calls this when removing a tab and its corresponding engine state.
    void eraseTab(int index);
    void closeTab(int i);
    void focusAddress();

  private:
    uint64_t loadProgressTab_ = 0, immediateProgressTab_ = 0;
    std::string loadProgressURL_;
    bool loadProgressActive_ = false, loadProgressVisible_ = false;
    float loadProgressTarget_ = 0, loadProgressRaw_ = 0;
    float loadProgressGrace_ = 0, loadProgressTrickle_ = 0;
    Animated<float> loadProgressWidth_{0.f}, loadProgressOpacity_{0.f};
    void stepLoadingProgress(float dt);
    void drawLoadingProgress(const ElementContext&, DrawList&, Rect pill) const;
    enum class SelectionGesture { None, Toggle, Range };
    SelectionGesture gesture_ = SelectionGesture::None;
    std::set<int> selection_;
    int anchor_ = -1;
    void modifySelection(int index, bool range);
    void togglePinnedSelection();
    void closeIndices(std::vector<int> indices);
    bool sidebarHeader_ = false;
    bool sidebarPrivateLabel_ = false;
    bool distractionControlActive_ = false;
    size_t distractionHiddenSessionCount_ = 0, hiddenDistractingItemsCount_ = 0;
    std::string previousTabLayout_ = "compact";
    bool snapOverviewNavigation_ = false;
    bool standaloneAddress() const { return tabLayout == "separate" || tabLayout == "vertical"; }
    const safarium::ToolbarCustomizationStore* lastCustomization_ = nullptr;
    uint64_t customizationRevision_ = 0;
    float contentLeft_ = 0;
    enum class Part { Empty, Light, Side, Nav, Extension, LeftTools, Tools, Privacy, Tab, MiddleClose, Close, Page, Audio, Reload, Editor, DistractionStatus, DistractionCancel, DistractionDone, DistractionBadge };
    struct Hit {
        Part part = Part::Empty;
        int i = -1;
        bool operator==(const Hit &) const = default;
    };
    ToolbarGroup side_, nav_, leftTools_, tools_, privacy_;
    int navigationButtonCount() const;
    int navigationTarget_ = -1;
    Animated<float> navigationReveal_{0}, forwardReveal_{0}, navigationOpacity_{0};
    std::vector<safarium::ToolbarItem> leftActionItems_, rightActionItems_;
    std::vector<std::pair<safarium::ToolbarItem, Rect>> spacerFrames_;
    bool addressVisible() const;
    const ToolbarGroup* actionGroupFor(Part) const;
    std::optional<safarium::ToolbarItem> actionItem(Hit) const;
    Hit actionHit(safarium::ToolbarItem) const;
    Hit popupTrigger() const;
    void drawButtonPress(const ElementContext&, DrawList&, Hit, Vec2 center) const;
    Rect clusterFrame(safarium::ToolbarItem) const;
    float buildActions(ToolbarGroup&, const std::vector<safarium::ToolbarItem>&);
    void activateToolbarItem(safarium::ToolbarItem);
    struct ExtensionCluster {
        Rect frame;
        Part merged;
        std::vector<int> slots;
    };
    std::vector<ExtensionCluster> extensionClusters_;
    void layoutExtensionClusters(float& left, float& right, float defaultWidth, float gap);
    void drawExtensionClusters(const ElementContext& c, const ElementContext& side, DrawList& out) const;
    void layoutCustomizedGroups(float w, float slide, float& left, float& right);
    ContextMenu menu_;
    TextEditState edit_;
    float dwell_ = 0;
    float width_ = 0, height_ = 0, time_ = 0, hold_ = 0;
    Rect track_;
    std::vector<Rect> slots_;
    Vec2 mouse_{-100, -100}, origin_;
    Hit down_, hover_, menuTrigger_;
    bool active_ = true, editing_ = false, dragging_ = false;
    float lightGlyphs_ = 0;
    void drawWindowLights(const ElementContext&, DrawList&) const;
    bool recentMenu_ = false;
    bool reducedMotion_ = false;
    float customizeTime_ = 0;
    float wiggleTime(float phase) const { return customizing && !reducedMotion_ ? customizeTime_ + phase : -1.f; }
    bool standaloneDragCancelled_ = false;
    float popupRoom_ = 0;
    float downloadBounceElapsed_ = 1.f;
    float downloadSpinAngle_ = 0.f;
    float downloadRingOpacity_ = 0.f;
    float downloadRingProgress_ = 0.f;
    bool downloadUnknownSize_ = false;
    bool downloadWasActive_ = false;
    void drawDownloadsProgressRing(const ElementContext &c, DrawList &out) const;
    void openRecent();
    bool openHistory(Hit hit, bool alternate, bool openingPress);
    int target_ = -1, menuTab_ = -1, first_ = 0, visible_ = 0;
    // Only placement interpolates. Input and text switch immediately.
    AddressSlide addressSlide_;
    safarium::ElasticScrollEngine addressScroll_;
    std::optional<bool> scrollInAddressPanel_;
    float wheelReleaseTime_ = 0;
    bool scrollAddressPanel(const InputEvent &);
    void resetAddressScroll();
    void syncAddressScroll(Rect panel);
    Spring1D focus_{0, .18f, .93f};
    Rect previousPill_{};
    Rect selectionRect() const;
    int departing_ = -1;
    float switchTime_ = 0;
    std::vector<Rect> previousSlots_;
    void beginSwitch(int i);
    TabDrag drag_;
    std::vector<Rect> dragSlots_;
    std::vector<float> dragStartWidths_;
    std::vector<Rect> detachSlots_;
    Rect dragPreHome_{};
    Rect dragTargetHome_{};
    Rect dragHomeRect_{};
    Rect dragTrack_{};
    float dragMorphElapsed_ = 0.f;
    int dragDepartingTab_ = -1;
    float dragEdgeScrollAccum_ = 0.f;
    std::vector<Rect> dropFromSlots_;
    float dropElapsed_ = 0, dropDuration_ = .27f;
    Rect detachedPreviewRelative_{};
    bool externalTargetHovered_ = false;
    float externalTargetPillW_ = 0.f, externalTargetPillH_ = 30.f;
    float externalPillW_ = 0.f, externalMorph_ = 1.f;
    int externalDropIndex_ = -1;
    bool externalDropPinned_ = false;
    Rect externalDropSlot_{};
    std::vector<Rect> externalDropSlots_, externalDropTargets_;
    void recomputeExternalDropTargets();
    Rect visualTabRect(int index) const;
    void updateDrag();
    void updateButtonTracking(float dt);
    void drawDrag(const ElementContext &, DrawList &, Renderer &);
    void drawDragCard(const ElementContext&, DrawList&, Renderer&, int index, Rect card, float morph);
    int hoveredTab_ = -1;
    int previewTab_ = -1, pendingPreview_ = -1, suppressedPreview_ = -1;
    float previewDelay_ = 0, previewExit_ = 0, previewGlide_ = 0;
    Rect previewFrame_{}, previewOrigin_{};
    bool previewPressed_ = false;
    void updateTabPreview(float dt);
    Rect tabPreviewAnchor(int index) const;
    Rect tabPreviewTarget(int index) const;
    void drawTabPreview(const ElementContext &, DrawList &, Renderer &) const;
    // Title measurements are available at draw time. Keep the matching hit
    // center even when the favicon is currently visible instead of Close.
    std::vector<float> closeOffsets_;
    TabControls controls(Rect r, bool editor, bool hasIndicator, bool hasDistractionBadge = false) const;
    float distractionBadgeX(const TabControls&, bool hasIndicator) const;
    bool actionsVisible_ = false;
    Hit hit(Vec2) const;
    void cancel();
    void activate(Hit);
    void context(Hit, bool alternate = false);
    void command(int);
    void send(Action, int);
    void applyOrder(const std::vector<int>& order);
    void drawToolTip(const ElementContext &, DrawList &, Renderer &) const;
    void drawStandaloneAddress(const ElementContext &, DrawList &, Renderer &);
    void drawDistractionControls(const ElementContext&, DrawList&, Renderer&, Rect pill) const;
    Rect distractionButtonRect(Rect pill, bool done) const;
    void drawTabs(const ElementContext &, DrawList &, Renderer &);
    void drawTab(const ElementContext &, DrawList &, Renderer &, int, Rect, bool moving, bool current);
};

} // namespace lg
