#pragma once

#include "browsing_stores.hpp"
#include "elements.hpp"
#include <functional>

namespace safarium {

class GlassPress;

class NotifyBanner {
public:
    bool deliveryAvailable = false;
    std::string alertError;
    static constexpr float kHeight = 54.0f;
    std::function<void()> onEdit;
    void update(const std::string& url, const NotifyMeStore& store);
    float height() const { return task_ ? kHeight : 0; }
    const NotifyMeTask* currentTask() const { return task_ ? &*task_ : nullptr; }
    bool input(const lg::InputEvent&);
    void draw(const lg::ElementContext&, lg::DrawList&, lg::Renderer&, const lg::ThemeColors&, lg::Rect bounds, GlassPress&);

private:
    uint64_t storeRevision_ = 0;
    const NotifyMeStore* store_ = nullptr;
    std::string url_;
    std::optional<NotifyMeTask> task_;
    bool captured_ = false, editPressed_ = false;
    lg::Rect bounds_, editRect_;

    void clearPress() { captured_ = editPressed_ = false; }
};

} // namespace safarium
