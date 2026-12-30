#pragma once
#include "glass_dialog.hpp"
#include "glass_button_style.hpp"

#include "browser_toolbar.hpp"
#include "toolbar_customization.hpp"
#include <functional>
#include <optional>

namespace safarium {

class CustomizeSheet {
public:
    struct Extension {
        std::string id, name;
        lg::Image icon;
        bool visible = true;
    };

    std::function<std::vector<Extension>()> extensions;
    std::function<void(const std::string&, bool)> setExtensionVisible;
    std::function<void(const std::string&, lg::Vec2)> placeExtension;
    std::function<std::optional<std::string>(lg::Vec2)> extensionAt;
    std::function<void()> resetExtensions;
    std::function<void()> onChanged;
    std::function<void(std::optional<ToolbarItem>, std::optional<lg::Vec2>)> dragNative;
    std::function<void()> endExtensionPreview;
    void prepareToolbar(BrowserToolbar&, const std::vector<std::string>& extensionIDs);
    bool animatingDrag() const { return press_.dragging || !releases_.empty(); }
    bool commandActive() const { return !open_ && press_.fromToolbar; }
    bool beginCommandDrag(const lg::InputEvent&, BrowserToolbar&, float width);
    void drawDrag(const lg::ElementContext&, lg::DrawList&, lg::Renderer&) const;
    std::function<void(const std::string&, std::optional<lg::Vec2>, bool)> previewExtensionDrop;

    void open(bool reduced = false);
    void dismiss(bool immediate = false);
    void tick(float dt, bool reduced);
    bool isOpen() const { return open_ || reveal_.running(); }
    bool presented() const { return open_; }
    bool input(const lg::InputEvent&, BrowserToolbar&);
    void draw(const lg::ElementContext&, lg::DrawList&, lg::Renderer&, BrowserToolbar&, lg::Rect pane);

private:
    GlassDialog surface_;
    GlassPress glassPress_;
    struct Tile {
        std::optional<ToolbarItem> native;
        std::optional<Extension> extension;
        lg::Rect frame;
        bool matches(const Tile&) const;
        bool inToolbar(const BrowserToolbar& toolbar) const;
    };
    struct TileSlot {
        Tile tile;
        lg::Vec2 localCenter{};
        ToolbarButton::Movement motion;
    };
    enum class Target { none, tile, defaultSet, done, backdrop };
    struct Visual {
        lg::Vec2 center{};
        float scale = 1, lift = 0, cue = 0, alpha = 1, caption = 1;
    };
    struct Press {
        Target target = Target::none;
        Tile tile;
        lg::Vec2 origin;
        bool fromToolbar = false;
        bool dragging = false;
        ToolbarGroup button;
        lg::Vec2 offset{};
        std::optional<double> outsideSince;
        Visual pickup;
        bool matches(const Tile&) const;
    };

    bool open_ = false, reduced_ = false;
    lg::Animated<float> reveal_{0.f};
    lg::Rect card_, palette_, defaultStrip_, done_, toolbar_;
    lg::Vec2 pointer_;
    std::vector<Tile> tiles_;
    std::vector<TileSlot> tileSlots_;
    std::vector<Extension> extensions_;
    float lastLayoutWidth_ = 0, targetPaletteHeight_ = 0;
    lg::Animated<float> paletteHeight_{0.f};
    bool hasPaletteHeight_ = false;
    Press press_;
    lg::TabDrag resistance_;
    GlassDragLift lift_;
    lg::Animated<float> cue_{0.f}, caption_{1.f};
    bool captionHidden_ = false;
    enum class Landing { palette, toolbar, remove };
    struct Release {
        Press drag;
        Visual start;
        Landing landing;
        lg::Vec2 target;
        lg::Animated<float> progress{0.f};
        Visual visual() const;
    };
    std::vector<Release> releases_;
    Visual draggingVisual() const;
    void finishDrag(Landing);
    void cancelDrag();
    bool marked_ = false;
    lg::Vec2 dragCenter() const;
    float paletteOffset_ = 0, paletteContentHeight_ = 0;

    void layout(const lg::ElementContext&, const BrowserToolbar&, lg::Rect);
    bool inPalette(const Tile&, const BrowserToolbar&) const;
    bool overToolbar(lg::Vec2) const;
    bool removing() const;
    bool removalCue() const;
    lg::Vec2 tileOffset(const Tile&) const;
    void drawLifted(const lg::ElementContext&, lg::DrawList&, lg::Renderer&, const Press&, Visual) const;
    bool pressExtension(BrowserToolbar&);
    void clearPress();
    void applyReset(BrowserToolbar&);
    enum class TileStyle { palette, defaultSet, liftedSet };
    void drawTile(const lg::ElementContext&, lg::DrawList&, lg::Renderer&, const Tile&,
                  bool visible, lg::Vec4 clip, TileStyle = TileStyle::palette,
                  const Press* drag = nullptr, float lift = 0, float caption = 1) const;
    void drawDefault(const lg::ElementContext&, lg::DrawList&, lg::Renderer&, lg::Rect, TileStyle, float lift = 0) const;
};

} // namespace safarium
