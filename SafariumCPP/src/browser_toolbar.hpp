#pragma once
#include "browser_settings.hpp"
#include "context_menu.hpp"
#include "download_popover.hpp"
#include "elastic_scroll.hpp"
#include "glass_button_style.hpp"
#include "reader_menu_button.hpp"
#include "toolbar_customization.hpp"
#include <array>
#include <set>

namespace safarium {

struct ToolbarButton : lg::ToolbarIcon {
    ToolbarButton() { pressedTint = hoverTint; }
    bool placeholder = false;
    float landingOpacity = 1;
    // Keep hit testing at the destination while drawing the remaining travel.
    struct Movement {
        lg::Vec2 delta{};
        float remaining = 0;
        lg::Vec2 offset() const { return delta * (remaining * remaining); }
        void start(lg::Vec2 distance) { delta = distance; remaining = 1; }
        void tick(float dt, bool reduced) {
            remaining = reduced ? 0.f : std::max(0.f, remaining - dt / .18f);
        }
    } movement;
    std::string toolTip;
    std::string badge;
    lg::Vec4 badgeColor = lg::Vec4::hex(0x344D5D);
    std::string leadingSymbol;
    std::optional<lg::Vec4> leadingColor;
    std::string trailingSymbol;
};
// One continuous glass surface, with individual hover and capture targets.
class ToolbarGroup {
  public:
    lg::GlassStyleOverride glassStyle;
    std::vector<ToolbarButton> buttons;
    lg::Rect frame;
    bool separators = false;
    lg::Rect cell(int i) const;
    int hit(lg::Vec2 p) const;
    void tick(float dt, int hovered, int pressed, std::optional<lg::Vec2> pointer = {}, bool reducedMotion = false);
    bool isAnimating() const { return press_.lift.value > .001f || dragMotion_.moving(); }
    void draw(const lg::ElementContext &, lg::DrawList &, float wiggleTime = -1.f) const;

  private:
    friend class BrowserToolbar;
    // A label and icon can share capture while retaining separate artwork cells.
    bool singleAction_ = false;
    lg::Rect hitBounds(int i) const { return singleAction_ ? frame : cell(i); }
    float leadingWidth_ = 0, surfaceOpacity_ = 1;
    lg::Vec2 edgeOffsets_{};
    float fixedButtonOffset_ = 0;
    std::vector<lg::Rect> customCells_;
    lg::ToolbarPress press_;
    lg::GlassInteractionState dragMotion_;
    int hovered_ = -1, pressed_ = -1, shineCell_ = -1;
};

struct BrowserTab {
    std::string title, address;
    lg::ToolbarArtwork favicon{};
    bool pinned = false;
    bool readerActive = false;
    bool isWebPage() const { return address.starts_with("https://") || address.starts_with("http://"); }
    lg::ToolbarArtwork pageIndicator{}; // Optional page status artwork.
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
        ReloadWithoutContentBlockers,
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
    ToolbarCustomizationStore* customization = nullptr;
    bool customizing = false;
    std::optional<ToolbarItem> draggedItem;
    void previewCustomItem(std::optional<ToolbarItem>, std::optional<lg::Vec2>);
    void moveSpacer(lg::Vec2 source, std::optional<lg::Vec2> destination);
    std::function<void(ToolbarItem)> onCustomAction;
    std::optional<ToolbarItem> customizableItemAt(lg::Vec2 point) const;
    ToolbarGroup customizationButton(ToolbarItem) const;
    lg::Rect landCustomizationButton(ToolbarItem, float opacity);
    void placeCustomItem(ToolbarItem, lg::Vec2 point);
    std::function<void(int)> windowAction;
    std::vector<BrowserTab> tabs;
    std::vector<ClosedTab> recentlyClosed;
    std::function<void(const std::vector<int>&)> onReorder;
    int selected = 0;
    lg::TabTransition transition;
    ToolbarGroup extensions;
    std::vector<std::string> extensionZones;
    std::string extensionDropZone(float x, const std::string& previous) const;
    ToolbarGroup &sidebarGroup() { return side_; }
    ToolbarGroup &navigationGroup() { return nav_; }
    ToolbarGroup &actionGroup() { return tools_; }
    std::function<void()> preparePageMenu;
    std::function<bool()> onReaderHold;
    void cancelPagePress() { if (down_.part == Part::Page) pagePressConsumed_ = true; }
    std::vector<lg::ContextMenu::Item> pageItems;
    std::function<void(int)> onPageItem;
    std::function<void()> prepareTranslateMenu;
    std::vector<lg::ContextMenu::Item> translateItems;
    std::function<void(int)> onTranslateItem;
    void setTranslateState(bool available, bool active, bool busy = false) {
        translateAvailable_ = available;
        translateActive_ = active;
        translateBusy_ = busy;
    }
    bool translateAvailable() const { return translateAvailable_; }
    bool translateActive() const { return translateActive_; }
    lg::Rect translateButtonRect() const;
    std::function<void(bool)> onDistractionControlFinished;
    void setDistractionControlMode(bool active, size_t sessionHiddenCount = 0);
    void setHiddenDistractingItemsCount(size_t count) { hiddenDistractingItemsCount_ = count; }
    // Hosts can insert their own actions, groups and submenus at open time.
    using MenuBuilder = std::function<void(int, std::vector<lg::ContextMenu::Item> &)>;
    MenuBuilder prepareTabMenu, prepareExtensionMenu;
    std::function<void(bool, bool, std::vector<lg::ContextMenu::Item>&)> prepareHistoryMenu;
    bool sidebarVisible = false;
    bool privateMode = false;
    // Set to the right edge of the docked sidebar in window coordinates.
    // Keep the window lights and sidebar controls in the leading region.
    float sidebarInset = 0;
    float contentLeft() const { return contentLeft_; }
    // Hosts supply the optional focus panel content. Its coordinate space is
    // the same as the toolbar. Put labels and icons on the overlay tier.
    std::function<void(const lg::ElementContext &, lg::DrawList &, lg::Rect)> drawAddressContent;
    std::function<void(const lg::InputEvent &, lg::Rect)> addressInput;
    std::function<void(const std::string&)> onAddressEdited;
    std::function<bool(const std::string&)> onDragAddressText;
    bool acceptsAddressText(lg::Vec2 point) const;
    bool dropAddressText(lg::Vec2 point, const std::string& text, bool local, bool copy);
    std::function<bool(const std::string&)> onAppLink;
    std::function<bool(const lg::InputEvent&)> addressKey;
    bool showFullWebsiteAddress = false;
    SearchEngineId searchEngine = SearchEngineId::Google;
    bool overviewActive = false;
    bool nativeFullScreen = false;
    float fullScreenTitlebarReveal = 0.f;
    void setOverviewActive(bool active, bool snapNavigation = false);
    bool alwaysShowTabTitles = false;
    bool cmdNumberSwitch = true;
    std::string tabLayout = "compact";
    bool pageLoading = false;
    void showReaderAvailableHint(int tabIndex);
    void clearReaderAvailableHint();
    float readerAvailableHintAlpha(int tabIndex) const;
    void updateLoadingProgress(uint64_t tabID, float rawProgress, bool loading, const std::string& url);
    void beginImmediateReloadFeedback(uint64_t tabID) { immediateProgressTab_ = tabID; }
    float loadingProgressFraction() const { return loadProgressWidth_.value(); }
    float loadingProgressOpacity() const { return loadProgressOpacity_.value(); }
    std::function<lg::Rect(int)> separateTabRect;
    std::string displayAddress(const BrowserTab& tab) const;
    std::string reflectedSearchQuery(const BrowserTab& tab) const;
    std::string editableAddressForTab(const BrowserTab& tab) const;
    lg::Rect addressPanel() const;
    float addressPanelScrollY() const;
    void resetAddressPanelScroll(float scrollY = 0.f);
    struct AddressInlineCompletion {
        std::string suffix;
        bool suffixSelected = false;
        lg::ToolbarArtwork iconOverride{};
        std::string symbolOverride;
    };
    AddressInlineCompletion addressCompletion;
    void setAddressCompletion(std::string fullText, size_t selectFromByte,
                              std::string suffix = {}, bool suffixSelected = false,
                              lg::ToolbarArtwork iconOverride = {}, std::string symbolOverride = {});
    void setAddressVisualHint(std::string suffix = {},
                              lg::ToolbarArtwork iconOverride = {}, std::string symbolOverride = {});
    void clearAddressCompletion() { addressCompletion = {}; }
    const std::string& addressEditorText() const { return edit_.text; }
    size_t addressCaretByte() const { return edit_.caret; }
    size_t addressSelectionStart() const { return edit_.selMin(); }
    size_t addressSelectionEnd() const { return edit_.selMax(); }
    bool addressHasSelection() const { return edit_.hasSelection(); }
    void scrollAddressRowIntoView(float rowTop, float rowBottom);

    // The host can supply its system text selection color.
    std::optional<lg::Vec4> addressSelectionColor;
    float addressPanelHeight = 560;
    bool goldenGateSuggestions = false;
    bool showTabPreviews = true;
    bool nativeToolbarBackdrop = false;
    void setReducedMotion(bool reduced);
    bool reducedMotion() const { return reducedMotion_; }
    // Paint optional host content inside the detached tab card on the overlay tier.
    std::function<void(const lg::ElementContext &, lg::DrawList &, int, lg::Rect)> drawDragPreview;
    void drawSingleTabDragPreview(const lg::ElementContext&, lg::DrawList&, lg::Renderer&, int index, lg::Vec2 pointer);
    using DragFace = std::function<void(lg::DrawList&, lg::Rect)>;
    void drawDetachedTab(const lg::ElementContext&, lg::DrawList&, lg::Renderer&, int index, lg::Vec2 pointer,
                         lg::Rect card, float morph, float lift, const DragFace& drawFace = {});
    void drawExternalTab(const lg::ElementContext&, lg::DrawList&, lg::Renderer&, lg::Rect track, lg::Rect slot);
    // The host can place live glass between a native page and the overlay text.
    std::function<bool(lg::Rect, bool dark)> showPreviewGlass;
    // Paint the top-anchored snapshot, clipped above the footer.
    std::function<void(const lg::ElementContext &, lg::DrawList &, int, lg::Rect)> drawHoverPreview;
    void drawPreviewCard(const lg::ElementContext&, lg::DrawList&, lg::Renderer&, int index,
                         lg::Rect box, bool reserveCloseButton = false) const;
    bool addressPreviewVisible() const { return addressPreview_ >= 0 && addressPreview_ == selected; }
    int previewTab() const { return previewTab_; }
    lg::Rect previewRect() const { return previewFrame_; }
    void dismissTabPreview();
    // The host owns the drop, including moving the existing single-tab window.
    std::function<void(int, lg::Vec2)> onTabDetach;
    std::function<bool()> privacyPopoverOpen;
    std::function<std::optional<lg::Vec4>()> privacyShieldTint;
    std::function<std::string()> privacyShieldToolTip;
    bool favoritesBarVisible = false;
    lg::GlassStyleOverride panelStyle;
    float toolTipDelay = .65f;
    DownloadPopover downloads;
    void triggerDownloadBounce();
    bool canGoBack = true, canGoForward = false, canShare = true;
    bool showDownloads = true;
    struct ProfileBadge {
        bool visible = false;
        std::string name;
        std::string symbol = "sf:person.fill";
        uint32_t colorHex = 0x007AFF;
    } profileBadge;
    std::vector<lg::ContextMenu::Item> profileItems;
    std::function<void()> prepareProfileMenu;
    lg::Rect profileButtonRect() const { return profile_.frame; }
    lg::TrafficLightsConfig lights;

    BrowserToolbar();
    // Call after changing the public model or resizing. Coordinates are in points.
    void layout(float width, float height);
    bool input(const lg::InputEvent &);
    bool capturesPointer() const { return down_.part != Part::Empty || previewPressed_; }
    bool dragging() const { return dragging_; }
    bool dragDetached() const { return dragging_ && drag_.outside; }
    int draggedTab() const { return dragging_ ? down_.i : -1; }
    lg::Rect visualTrackRect() const { return (dragging_ && dragTrack_.w > 0.f) ? dragTrack_ : track_; }
    void setExternalDrop(int insertionIndex, bool pinned = false,
                         const BrowserTab* ghostTab = nullptr, lg::Vec2 pointer = {});
    void clearExternalDrop(bool animateClose = true);
    void setExternalDropHidden(bool hidden);
    int externalDropIndex() const { return externalDropIndex_; }
    lg::Rect externalDropSlotRect() const;
    lg::Rect detachedPreviewRelative() const { return detachedPreviewRelative_; }
    lg::Rect detachedPreviewAt(lg::Vec2 pointer) const;
    std::vector<lg::Rect> captureVisualTabRects() const;
    void beginDropReflow(std::vector<lg::Rect> fromSlots, int insertedIndex = -1, lg::Rect incomingStart = {});
    bool isDropReflowActive() const { return !dropFromSlots_.empty(); }
    void tick(float dt);
    void advanceIdleClock(float extraSeconds) { if (extraSeconds > 0.f) time_ += extraSeconds; }
    bool hasActiveAnimation() const;
    double nextIdleWakeSeconds(float currentTime) const;
    struct ToolbarNativeCaret {
        bool visible = false;
        float x = 0.f, y = 0.f, w = 0.f, h = 0.f;
        float clipX = 0.f, clipY = 0.f, clipW = 0.f, clipH = 0.f;
        float r = 0.f, g = 0.f, b = 0.f, a = 0.f;
        float editStamp = -1.f;
    };
    bool allowNativeCaret = false;
    const ToolbarNativeCaret& nativeCaret() const { return nativeCaret_; }
    void draw(lg::ElementContext, lg::DrawList &, lg::Renderer &, const lg::ElementContext* sidebarContext = nullptr,
              std::optional<bool> darkWindow = {});
    bool isEmptyTitlebar(float x, float y) const;
    bool active() const { return active_; }
    bool editing() const { return editing_; }
    bool menuOpen() const { return menu_.isOpen(); }
    void closeMenu() { menu_.close(); menuTrigger_ = {}; recentMenu_ = false; }
    lg::Rect tabRect(int i) const;
    int tabAt(lg::Vec2 point) const;
    lg::Rect downloadButton() const;
    lg::Rect actionButtonFrame(ToolbarItem item) const;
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
    void openTabContextMenu(int index, lg::Vec2 point);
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
    lg::Animated<float> loadProgressWidth_{0.f}, loadProgressOpacity_{0.f};
    void stepLoadingProgress(float dt);
    void drawLoadingProgress(const lg::ElementContext&, lg::DrawList&, lg::Rect pill) const;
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
    lg::Spring1D distractionMorph_{0.f, 0.28f, 0.90f};
    lg::Rect normalTrack_{}, distractionTrack_{};
    std::vector<lg::Rect> normalSlots_;
    int normalFirst_ = 0, normalVisible_ = 1;
    bool translateAvailable_ = false, translateActive_ = false, translateBusy_ = false;
    std::string previousTabLayout_ = "compact";
    bool snapOverviewNavigation_ = false;
    bool standaloneAddress() const { return tabLayout == "separate" || tabLayout == "vertical"; }
    std::optional<ToolbarCustomizationStore> preview_;
    const ToolbarCustomizationStore* displayedToolbar() const {
        return preview_ ? &*preview_ : customization;
    }
    void applyCustomItem(ToolbarCustomizationStore&, ToolbarItem, lg::Vec2) const;
    const ToolbarCustomizationStore* lastCustomization_ = nullptr;
    uint64_t customizationRevision_ = 0;
    float contentLeft_ = 0;
    enum class Part { Empty, Light, Side, Profile, Nav, Extension, LeftTools, Tools, Privacy, Tab, MiddleClose, Close, Page, Audio, Reload, Editor, DistractionStatus, DistractionCancel, DistractionDone, DistractionBadge, Translate };
    struct Hit {
        Part part = Part::Empty;
        int i = -1;
        bool operator==(const Hit &) const = default;
    };
    ToolbarGroup side_, profile_, nav_, leftTools_, tools_, privacy_;
    int navigationButtonCount() const;
    int navigationTarget_ = -1;
    lg::Animated<float> navigationReveal_{0}, forwardReveal_{0}, navigationOpacity_{0};
    int profileTarget_ = -1;
    lg::Animated<float> profileReveal_{0};
    int translateTarget_ = -1;
    lg::Animated<float> translateReveal_{0};
    std::vector<ToolbarItem> leftActionItems_, rightActionItems_;
    std::vector<std::pair<ToolbarItem, lg::Rect>> spacerFrames_;
    bool addressVisible() const;
    const ToolbarGroup* actionGroupFor(Part) const;
    std::optional<ToolbarItem> actionItem(Hit) const;
    Hit actionHit(ToolbarItem) const;
    Hit popupTrigger() const;
    void drawButtonPress(const lg::ElementContext&, lg::DrawList&, Hit, lg::Vec2 center) const;
    lg::Rect clusterFrame(ToolbarItem) const;
    float buildActions(ToolbarGroup&, const std::vector<ToolbarItem>&);
    void activateToolbarItem(ToolbarItem);
    // Each native or extension capsule has its own moving edges.
    enum class Surface { Side, Nav, Profile, Privacy, LeftTools, Tools, AfterSidebar,
                         BeforeAddress, AfterAddress, Trailing, TabArea, Count };
    struct SurfaceMotion {
        lg::Vec2 edges{};
        ToolbarButton::Movement travel;
        lg::Vec2 update(lg::Vec2 next, bool animate);
    };
    std::array<SurfaceMotion, static_cast<size_t>(Surface::Count)> surfaces_{};
    void layoutCustomizationMotion(float& left, float& right, bool animate);
    struct ExtensionCluster {
        lg::Rect frame;
        Surface surface;
        std::vector<int> slots;
    };
    std::vector<ExtensionCluster> extensionClusters_;
    void layoutExtensionClusters(float& left, float& right, float defaultWidth, float gap);
    void drawExtensionClusters(const lg::ElementContext& c, const lg::ElementContext& side, lg::DrawList& out) const;
    void layoutCustomizedGroups(float w, float slide, float& left, float& right);
    lg::ContextMenu menu_;
    lg::Renderer* lastRenderer_ = nullptr;
    lg::TextEditState edit_;
    float dwell_ = 0;
    float width_ = 0, height_ = 0, time_ = 0, hold_ = 0;
    lg::Rect track_;
    std::vector<lg::Rect> slots_;
    lg::Vec2 mouse_{-100, -100}, origin_;
    Hit down_, hover_, menuTrigger_;
    bool pagePressConsumed_ = false;
    bool active_ = true, editing_ = false, dragging_ = false;
    bool pendingTextDrag_ = false;
    float lightGlyphs_ = 0;
    void drawWindowLights(const lg::ElementContext&, lg::DrawList&) const;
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
    void drawDownloadsProgressRing(const lg::ElementContext &c, lg::DrawList &out) const;
    void openRecent();
    bool openHistory(Hit hit, bool alternate, bool openingPress);
    int target_ = -1, menuTab_ = -1, first_ = 0, visible_ = 0;
    // Input changes immediately. Presentation can reverse while the field is moving.
    float addressProgress() const;
    bool showAddressEditor(const BrowserTab &) const;
    void drawAddressEditor(const lg::ElementContext &, lg::DrawList &, lg::Renderer &, lg::Rect,
                           const std::string &label);
    lg::AddressSlide addressSlide_;
    ElasticScrollEngine addressScroll_;
    std::optional<bool> scrollInAddressPanel_;
    float wheelReleaseTime_ = 0;
    bool scrollAddressPanel(const lg::InputEvent &);
    void resetAddressScroll();
    void syncAddressScroll(lg::Rect panel);
    lg::Rect previousPill_{};
    lg::Rect selectionRect() const;
    int departing_ = -1;
    float switchTime_ = 0;
    std::vector<lg::Rect> previousSlots_;
    void beginSwitch(int i);
    friend class SeparateStrip;
    // The horizontal layouts share one lifted tab and cross-window preview.
    lg::Vec4 restingTabColor_{};
    void rememberTabColor(const lg::GlassCmdGPU& tab) {
        restingTabColor_ = tab.tintColor.w > 0.f ? tab.tintColor : tab.fillColor;
    }
    GlassDragLift reorderLift_;
    lg::TabDrag drag_;
    std::vector<lg::Rect> dragSlots_, reorderSlots_;
    std::vector<float> dragStartWidths_, dragVelocities_;
    std::vector<lg::Rect> detachSlots_;
    lg::Rect dragPreHome_{};
    lg::Rect dragTargetHome_{};
    lg::Rect dragHomeRect_{};
    lg::Rect dragTrack_{};
    float dragMorphElapsed_ = 0.f;
    int dragDepartingTab_ = -1;
    float dragEdgeScrollAccum_ = 0.f;
    std::vector<lg::Rect> dropFromSlots_;
    float dropElapsed_ = 0, dropDuration_ = .27f;
    lg::Rect detachedPreviewRelative_{};
    int externalDropIndex_ = -1;
    bool externalDropPinned_ = false;
    bool externalDropGhostActive_ = false;
    BrowserTab externalDropGhostTab_{};
    lg::Vec2 externalDropPointer_{};
    float externalDropGhostMorph_ = 0.f;
    bool externalDropHidden_ = false;
    float externalDropHideMorph_ = 0.f;
    lg::Rect externalDropSlot_{};
    std::vector<lg::Rect> externalDropSlots_, externalDropTargets_;
    void recomputeExternalDropTargets();
    lg::Rect reflowTabRect(int index) const;
    lg::Rect visualTabRect(int index) const;
    void layoutReorderSlots();
    void updateDrag();
    void updateButtonTracking(float dt);
    void drawDrag(const lg::ElementContext &, lg::DrawList &, lg::Renderer &);
    void drawDragCard(const lg::ElementContext&, lg::DrawList&, lg::Renderer&, int index, lg::Rect card, float morph,
                      float lift, bool detached, const DragFace& drawFace = {});
    int hoveredTab_ = -1;
    int readerHintTab_ = -1;
    float readerHintElapsed_ = 0.f;
    int addressPreview_ = -1;
    int previewTab_ = -1, pendingPreview_ = -1, suppressedPreview_ = -1;
    float previewDelay_ = 0, previewExit_ = 0, previewGlide_ = 0;
    lg::Rect previewFrame_{}, previewOrigin_{};
    bool previewPressed_ = false;
    void updateTabPreview(float dt);
    lg::Rect tabPreviewAnchor(int index) const;
    lg::Rect tabPreviewTarget(int index) const;
    std::string previewHost(const BrowserTab&) const;
    void drawPreviewGlass(const lg::ElementContext&, lg::DrawList&, lg::Rect box) const;
    void drawTabPreview(const lg::ElementContext &, lg::DrawList &, lg::Renderer &) const;
    // Title measurements are available at draw time. Keep the matching hit
    // center even when the favicon is currently visible instead of Close.
    std::vector<float> closeOffsets_;
    lg::TabControls controls(lg::Rect r, bool editor, bool hasIndicator, bool hasDistractionBadge = false) const;
    float distractionBadgeX(const lg::TabControls&, bool hasIndicator) const;
    bool hasTranslateButton(lg::Rect r, bool editor) const;
    float translateButtonX(const lg::TabControls& ui, bool hasIndicator, bool hasDistractionBadge) const;
    bool actionsVisible_ = false;
    ToolbarNativeCaret nativeCaret_{};
    Hit hit(lg::Vec2) const;
    void cancel();
    void activate(Hit);
    void context(Hit, bool alternate = false);
    void command(int);
    void send(Action, int);
    void applyOrder(const std::vector<int>& order);
    void drawToolTip(const lg::ElementContext &, lg::DrawList &, lg::Renderer &) const;
    void drawStandaloneAddress(const lg::ElementContext &, lg::DrawList &, lg::Renderer &);
    void drawDistractionControls(const lg::ElementContext&, lg::DrawList&, lg::Renderer&, lg::Rect pill) const;
    lg::Rect distractionButtonRect(lg::Rect pill, bool done) const;
    void drawTabs(const lg::ElementContext &, lg::DrawList &, lg::Renderer &);
    void drawTab(const lg::ElementContext &, lg::DrawList &, lg::Renderer &, int, lg::Rect, bool moving, bool current);
};

} // namespace safarium
