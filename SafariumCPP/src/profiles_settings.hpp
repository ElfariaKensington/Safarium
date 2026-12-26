#pragma once
#include "profile_store.hpp"
#include "browsing_stores.hpp"
#include "glass_button_style.hpp"
#include "settings_ui_state.hpp"
#include <functional>
#include <string>
#include <unordered_map>
#include <vector>

namespace safarium {

// Native macOS 27 Safari Profiles Settings pane (cross-platform: macOS, Windows, Linux).
// Matches Safari 27's onboarding screen, New Profile modal sheet (with 5 quick symbols +
// 6x7 "..." symbol popover, single color pill + 4x4 color popover, Favorites radio group),
// and active split-pane Profiles manager with centered General/Extensions switcher.
class ProfilesSettingsPane {
public:
    std::function<void()> onProfilesChanged;
    std::function<void(const std::string& profileId)> onOpenProfileWindow;
    std::function<void(const std::string& profileId)> onDeleteProfileData;
    std::function<void()> onLayoutChanged;

    void reset(ProfileStore& store, const BookmarksStore& bookmarks);
    void showExtensions() {
        detailTab_ = 1;
        detailTabSpring_.snap(1.f);
    }
    void close();
    void tick(float dt, bool reducedMotion);
    bool isAnimating() const;
    float preferredContentHeight(const ProfileStore& store) const;

    bool input(const lg::InputEvent& ev, const lg::ElementContext& ctx, lg::Rect pane,
               ProfileStore& store, BookmarksStore& bookmarks, const ExtensionRegistryStore& extensions);
    void draw(const lg::ElementContext& ctx, lg::DrawList& out, lg::Renderer& renderer,
              const lg::ThemeColors& tc, lg::Rect pane,
              ProfileStore& store, BookmarksStore& bookmarks, const ExtensionRegistryStore& extensions);
    void drawModals(const lg::ElementContext& ctx, lg::DrawList& out, lg::Renderer& renderer,
                    const lg::ThemeColors& tc, lg::Rect pane);

    bool hasModalOpen() const { return deleteModalOpen_ || createModalOpen_; }
    bool hasModalRendered() const { return deleteSheet_.isRendered() || createSheet_.isRendered(); }
    const lg::ModalSheet& deleteSheetForTest() const { return deleteSheet_; }
    const std::string& selectedProfileId() const { return selectedId_; }

private:
    bool loaded_ = false;
    std::string selectedId_;
    int detailTab_ = 0; // 0 = General, 1 = Extensions
    lg::TextEditState nameEdit_;
    bool nameFocused_ = false;
    lg::PopUpButton favoritesPopup_, newWinPopup_, newTabPopup_;
    lg::GlassButton startBtn_;
    lg::ScrollView extScroll_;
    std::unordered_map<std::string, lg::Checkbox> extChecks_;
    std::vector<std::string> folderOptions_;

    // Popovers (shared between active detail pane and Create Profile modal)
    bool colorPopoverOpen_ = false;
    bool symbolPopoverOpen_ = false;
    lg::Rect colorPopoverRect_{}, symbolPopoverRect_{};
    lg::Rect colorButtonRect_{}, symbolMoreRect_{};
    std::vector<std::pair<std::string, lg::Rect>> quickSymbolRects_;
    std::vector<std::pair<std::string, lg::Rect>> popoverSymbolRects_;
    std::vector<std::pair<uint32_t, lg::Rect>> popoverColorRects_;

    // Create Profile modal sheet state (uses lg::ModalSheet matching Describe an Extension)
    lg::ModalSheet createSheet_{};
    bool createModalOpen_ = false;
    lg::TextEditState createNameEdit_;
    bool createNameFocused_ = false;
    std::string createSymbol_ = "sf:person.crop.artframe";
    uint32_t createColorHex_ = 0x95B0B6;
    bool createNewFolder_ = true;
    lg::PopUpButton createExistingFolderPopup_;
    std::vector<std::string> createFolderOptions_;
    lg::GlassButton createCancelBtn_, createConfirmBtn_;
    lg::Rect createModalRect_{}, createNameRect_{}, createRadioNewRect_{}, createRadioExistingRect_{};

    // Delete Profile confirmation modal sheet (uses lg::ModalSheet, no app icon)
    lg::ModalSheet deleteSheet_{};
    bool deleteModalOpen_ = false;
    std::string deleteTargetId_;
    std::string deleteTargetName_;
    bool deleteTargetLastCustom_ = false;
    lg::Rect deleteConfirmRect_{}, deleteCancelRect_{};
    int deletePressedBtn_ = 0; // 1=delete, 2=cancel

    // Hit rects computed during draw (active split pane)
    lg::Rect listBox_{}, addBtnRect_{}, removeBtnRect_{};
    std::vector<std::pair<std::string, lg::Rect>> profileRowRects_;
    lg::Rect tabGeneralRect_{}, tabExtensionsRect_{};
    lg::Rect nameFieldRect_{};
    int pressedControl_ = 0; // 1=add, 2=remove, 3=tabGen, 4=tabExt

    // Transition animations
    lg::Spring1D detailTabSpring_{0.f, 0.26f, 0.84f};
    lg::Spring1D segLiftSpring_{0.f, 0.22f, 0.82f};
    bool segDragging_ = false;
    float segDragPos_ = 0.f; // normalized 0..1 while dragging
    lg::Rect segBarRect_{};
    float detailContentAnim_ = 1.f;
    int detailContentDir_ = 1;
    lg::Spring1D selectedRowYSpring_{0.f, 0.24f, 0.86f};
    bool selectedRowYSnapped_ = false;
    lg::Spring1D colorPopoverAnim_{0.f, 0.22f, 0.86f};
    lg::Spring1D symbolPopoverAnim_{0.f, 0.22f, 0.86f};
    float nameFocusAnim_ = 0.f;
    float createNameFocusAnim_ = 0.f;
    lg::Rect lastColorAnchor_{}, lastSymbolAnchor_{};
    uint32_t lastColorHex_ = 0;
    std::string lastSymbol_;
    GlassPress pmPress_{};

    void openCreateModal(const BookmarksStore& bookmarks);
    void closeCreateModal();
    void commitCreateModal(ProfileStore& store, const BookmarksStore& bookmarks);
    void openDeleteModal(const std::string& id, const std::string& name, bool lastCustom);
    void closeDeleteModal();
    void completeDeleteProfile(const std::string& delId, ProfileStore& store, BookmarksStore& bookmarks);
    void syncSelectedFields(ProfileStore& store, const BookmarksStore& bookmarks);
    void commitName(ProfileStore& store);
    void drawQuickSymbolRow(const lg::ElementContext& c, lg::DrawList& out, const lg::ThemeColors& tc,
                            float sx, float sy, const std::string& activeSym);
    void drawColorPill(const lg::ElementContext& c, lg::DrawList& out, lg::Rect r, uint32_t hex, bool selected) const;
    void drawColorPopover(const lg::ElementContext& c, lg::DrawList& out, lg::Rect anchor, lg::Rect bounds, uint32_t selectedHex, float anim);
    void drawSymbolPopover(const lg::ElementContext& c, lg::DrawList& out, lg::Rect anchor, lg::Rect bounds, const std::string& selectedSym, float anim);
};

} // namespace safarium
