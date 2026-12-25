#pragma once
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
    std::function<void(const std::string&, lg::Vec2)> endExtensionPreview;
    bool animatingDrag() const { return press_.dragging || removal_.running(); }
    bool commandActive() const { return !open_ && press_.fromToolbar; }
    bool beginCommandDrag(const lg::InputEvent&, BrowserToolbar&, float width);
    void drawDrag(const lg::ElementContext&, lg::DrawList&, lg::Renderer&) const;
    std::function<void(const std::string&, std::optional<lg::Vec2>)> previewExtensionDrop;

    void open(bool reduced = false);
    void dismiss(bool immediate = false);
    void tick(float dt, bool reduced);
    bool isOpen() const { return open_ || reveal_.running(); }
    bool presented() const { return open_; }
    bool input(const lg::InputEvent&, BrowserToolbar&);
    void draw(const lg::ElementContext&, lg::DrawList&, lg::Renderer&, BrowserToolbar&, lg::Rect pane);

private:
    GlassPress glassPress_;
    struct Tile {
        std::optional<ToolbarItem> native;
        std::optional<Extension> extension;
        lg::Rect frame;
    };
    enum class Target { none, tile, defaultSet, done, backdrop };
    struct Press {
        Target target = Target::none;
        Tile tile;
        lg::Vec2 origin;
        bool fromToolbar = false;
        bool dragging = false;
        lg::Vec2 offset{};
        std::optional<double> outsideSince;
    };

    bool open_ = false, reduced_ = false;
    lg::Animated<float> reveal_{0.f};
    lg::Rect card_, palette_, defaultStrip_, done_, toolbar_;
    lg::Vec2 pointer_;
    std::vector<Tile> tiles_;
    std::vector<Extension> extensions_;
    Press press_;
    lg::TabDrag resistance_;
    lg::Animated<float> lift_{0.f}, cue_{0.f}, removal_{1.f};
    Tile removed_;
    bool marked_ = false;
    lg::Vec2 dragCenter() const;
    float paletteOffset_ = 0, paletteContentHeight_ = 0;

    void layout(const lg::ElementContext&, lg::Rect);
    bool overToolbar(lg::Vec2) const;
    bool pressExtension(BrowserToolbar&);
    void clearPress();
    void applyReset(BrowserToolbar&);
    void drawTile(const lg::ElementContext&, lg::DrawList&, lg::Renderer&, const Tile&,
                  bool visible, lg::Vec4 clip, bool label = true, bool compact = false) const;
    void drawDefault(const lg::ElementContext&, lg::DrawList&, lg::Renderer&, lg::Rect) const;
};

} // namespace safarium
