#pragma once
#include "glass_button_style.hpp"

#include "browsing_stores.hpp"
#include "context_menu.hpp"
#include <functional>
#include <optional>

namespace safarium {

class NotifyBanner {
public:
    bool deliveryAvailable = false;
    std::string alertError;
    static constexpr float kHeight = 36.0f;
    std::function<void(const NotifyMeTask&)> onEdit;
    // Hosts can supply the real sampled chrome tint when available.
    std::optional<lg::Vec4> toolbarColor;

    void update(const std::string& url, NotifyMeStore& store);
    float height() const;
    void show();
    bool dismissed() const { return dismissed_; }
    bool menuOpen() const { return menu_.isOpen(); }
    const NotifyMeTask* currentTask() const { return selected(); }
    void select(const std::string& id);
    bool input(const lg::InputEvent&);
    void draw(const lg::ElementContext&, lg::DrawList&, lg::Renderer&, const lg::ThemeColors&, lg::Rect bounds);

private:
    GlassPress glassPress_;
    enum class Button { None, Dismiss, Alerts, Edit, Delete };
    NotifyMeStore* store_ = nullptr;
    std::string url_, selectedId_, pressedId_, error_;
    std::vector<NotifyMeTask> tasks_;
    std::vector<std::string> menuIds_;
    bool dismissed_ = false, captured_ = false;
    Button pressed_ = Button::None;
    lg::ContextMenu menu_;
    lg::Renderer* lastRenderer_ = nullptr;
    lg::Rect bounds_, dismissRect_, alertsRect_, editRect_, deleteRect_;
    float viewportW_ = 0, viewportH_ = 0, lastDrawTime_ = 0;

    const NotifyMeTask* selected() const;
    void clearPress();
    void closeMenu();
    void openMenu();
    Button hit(lg::Vec2 point) const;
};

} // namespace safarium
