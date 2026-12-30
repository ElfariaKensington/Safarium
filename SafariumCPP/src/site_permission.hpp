#pragma once
#include "glass_dialog.hpp"
#include "glass_button_style.hpp"
#include "scroll_units.hpp"
#include <utility>

namespace safarium {
// Portable counterpart to the AppKit site permission sheet.
class SitePermissionDialog {
    GlassDialog surface_;
    std::string question_, detail_, help_;
    bool showingHelp_ = false;
    lg::Rect helpButton_{}, closeButton_{};
    static constexpr int helpIndex = 4, closeIndex = 5;

    void toggleHelp() {
        showingHelp_ = !showingHelp_;
        offset_ = 0;
    }
    bool enabled(int button) const {
        if (button == helpIndex || button == closeIndex) return !help_.empty();
        const int index = actions_.size() <= 2 ? 1 - button : button;
        return index >= 0 && index < int(actions_.size()) && actions_[index].enabled;
    }
    std::vector<lg::AlertAction> actions_;
    std::unique_ptr<lg::TextField> field_;
    std::optional<lg::AlertSuppression> suppression_;
    lg::Rect check_{};
    bool pendingFocus_ = false, selectAll_ = false;
    lg::Image icon_;
    lg::AlertCompletion reply_;
    lg::Rect buttons_[4]{}, body_{};
    int down_ = -1, focus_ = -1;
    GlassPress glassPress_;
    float offset_ = 0, limit_ = 0;
    float suppressionAnim_ = 0.f, prevDrawTime_ = -1.f;
    bool closing_ = false;
    float openedAt_ = -1.f, closedAt_ = -1.f, closeStartP_ = 1.f, lastP_ = 0.f, lastTime_ = 0.f;

    void finishActionIndex(size_t index) {
        if (index < actions_.size() && !actions_[index].enabled) return;
        auto reply = std::move(reply_);
        lg::AlertResult result;
        if (index < actions_.size()) {
            result.actionID = actions_[index].id;
            if (actions_[index].role != lg::AlertActionRole::Cancel) {
                result.kind = lg::AlertResultKind::Action;
                if (field_) result.promptText = field_->value();
                result.suppressionChecked = suppression_ && suppression_->checked;
            }
        }
        dismiss();
        if (reply) reply(std::move(result));
    }

    void finish(bool confirmed) {
        if (confirmed) {
            finishActionIndex(0);
            return;
        }
        for (size_t i = 0; i < actions_.size(); ++i) {
            if (actions_[i].role == lg::AlertActionRole::Cancel) {
                finishActionIndex(i);
                return;
            }
        }
        finishActionIndex(actions_.size());
    }

public:
    bool isOpen() const { return bool(reply_); }
    bool isRendered() const { return bool(reply_) || closing_; }
    bool isAnimating() const {
        if (!isRendered()) return false;
        if (closing_ || openedAt_ < 0.f || lastP_ < 0.999f) return true;
        if (surface_.animating() || glassPress_.animating()) return true;
        if (!suppression_) return false;
        const float target = suppression_->checked ? 1.f : 0.f;
        return std::abs(suppressionAnim_ - target) > 0.001f;
    }
    std::string promptText() const { return field_ ? field_->value() : std::string{}; }
    void dismiss() {
        reply_ = {};
        down_ = focus_ = -1;
        glassPress_ = {};
        if (!closing_ && openedAt_ >= 0.f && lastP_ > 0.001f) {
            closing_ = true;
            closedAt_ = lastTime_;
            closeStartP_ = lastP_;
            surface_.cancel();
            return;
        }
        *this = {};
    }
    void present(lg::Image icon, std::string question, std::string detail, std::function<void(bool)> reply) {
        lg::AlertOptions options;
        options.headline = std::move(question);
        options.informativeText = std::move(detail);
        options.actions = {{1, "Allow", lg::AlertActionRole::Default}, {2, "Don’t Allow", lg::AlertActionRole::Cancel}};
        presentAlert(std::move(icon), options, [reply = std::move(reply)](lg::AlertResult result) {
            reply(result.kind == lg::AlertResultKind::Action);
        });
    }
    void presentAlert(lg::Image icon, const lg::AlertOptions& options, lg::AlertCompletion reply,
                      std::string help = {}) {
        *this = {};
        actions_ = options.actions;
        help_ = std::move(help);
        icon_ = std::move(icon);
        question_ = options.headline;
        detail_ = options.informativeText;
        suppression_ = options.suppression;
        suppressionAnim_ = (suppression_ && suppression_->checked) ? 1.f : 0.f;
        prevDrawTime_ = -1.f;
        if (options.prompt) {
            field_ = std::make_unique<lg::TextField>();
            field_->overlay = true;
            field_->config.showClearButton = false;
            if (options.prompt->secure) field_->enableSecureEntry();
            field_->setValue(options.prompt->initialText);
            field_->placeholder = options.prompt->placeholder;
            pendingFocus_ = true;
            selectAll_ = options.prompt->selectOnOpen;
        }
        reply_ = std::move(reply);
    }

    void input(const lg::InputEvent& e, float seconds = 0) {
        using namespace lg;
        if (!reply_) return;
        using E = InputEvent;
        glassPress_.input(e);
        Vec2 point{e.x, e.y};
        int hit = -1;
        const int maxBtns = std::min(4, std::max(2, int(actions_.size())));
        for (int i = 0; i < maxBtns; ++i) {
            if (enabled(i) && buttons_[i].w > 0 && buttons_[i].contains(point)) { hit = i; break; }
        }
        if (!help_.empty()) {
            if (helpButton_.contains(point)) hit = helpIndex;
            if (closeButton_.contains(point)) hit = closeIndex;
            if (e.type == E::KeyDown && e.ch == '?') return toggleHelp();
            if (e.type == E::KeyDown && e.keyCode == KeyCode::Escape && showingHelp_) return toggleHelp();
        }
        if (suppression_ && check_.contains(point) && e.type == E::MouseDown) {
            suppression_->checked = !suppression_->checked;
            return;
        }
        if (e.type == E::FocusLost || e.type == E::Cancel) down_ = -1;
        if (e.type == E::MouseDown) down_ = hit;
        if (e.type != E::MouseDown || (hit < 0 && (!field_ || !field_->frame.contains(point))))
            surface_.input(e);
        if (e.type == E::MouseUp && std::exchange(down_, -1) == hit && hit >= 0) {
            if (hit == helpIndex) return toggleHelp();
            if (hit == closeIndex) return finish(false);
            return finishActionIndex(actions_.size() >= 3 ? size_t(hit) : size_t(1 - hit));
        }
        if (e.type == E::Scroll && body_.contains(point))
            offset_ = clampf(offset_ - e.dy * (scrollUsesPoints(e) ? 1.f : 30.f), 0, limit_);
        if (field_ && (e.type != E::KeyDown ||
            (e.keyCode != KeyCode::Escape && e.keyCode != KeyCode::Return && e.keyCode != KeyCode::KeypadEnter &&
             e.keyCode != KeyCode::Tab))) {
            if (e.type == E::MouseDown && field_->frame.contains(point)) focus_ = -1;
            if (focus_ < 0) field_->input(e,seconds);
        }
        if (e.type != E::KeyDown) return;
        if (e.keyCode == KeyCode::Escape) return finish(false);
        if (e.cmd || e.ctrl || e.alt) return;
        if (e.keyCode == KeyCode::Tab) {
            const int count = int(actions_.size()) + int(bool(field_ || suppression_));
            const int start = actions_.size() == 1 ? 1 : 0;
            for (int n = 0; n < count; ++n) {
                if (focus_ < start) focus_ = e.shift ? start + count - 1 : start;
                else focus_ = start + (focus_ - start + (e.shift ? count - 1 : 1)) % count;
                if (enabled(focus_) || focus_ >= start + int(actions_.size())) break;
            }
            if (!enabled(focus_) && !field_ && !suppression_) focus_ = -1;
            if (field_) {
                if (focus_ == 2) { focus_ = -1; field_->focus(); }
                else field_->blur();
            }
            return;
        }
        if (actions_.size() == 2 && focus_ >= 0 && focus_ <= 1 &&
            (e.keyCode == KeyCode::Return || e.keyCode == KeyCode::KeypadEnter || e.ch == ' '))
            return finishActionIndex(size_t(1 - focus_));
        if (focus_ == 2 && suppression_ && e.ch == ' ') {
            suppression_->checked = !suppression_->checked;
            return;
        }
        if (e.keyCode == KeyCode::Return || e.keyCode == KeyCode::KeypadEnter) {
            if (actions_.size() >= 3 && focus_ >= 0 && focus_ < int(actions_.size())) return finishActionIndex(size_t(focus_));
            return finish(focus_ == 1 || (focus_ < 0 && !actions_.empty() && actions_.front().role != AlertActionRole::Destructive));
        }
        if (e.ch == ' ' && focus_ >= 0) {
            if (actions_.size() >= 3 && focus_ < int(actions_.size())) return finishActionIndex(size_t(focus_));
            finish(focus_ == 1);
        }
    }

    void draw(const lg::ElementContext& c, lg::DrawList& out, lg::Renderer& renderer) {
        using namespace lg;
        if (!isRendered()) return;
        const float dt = (prevDrawTime_ >= 0.f && c.time >= prevDrawTime_)
            ? std::min(0.1f, c.time - prevDrawTime_) : 0.f;
        prevDrawTime_ = c.time;
        lastTime_ = c.time;
        float p = 1.f;
        if (isOpen()) {
            if (c.reducedMotion) {
                openedAt_ = c.time;
                p = 1.f;
            } else {
                if (openedAt_ < 0.f) openedAt_ = c.time;
                constexpr float openDuration = 0.22f;
                const float u = clampf((c.time - openedAt_) / openDuration, 0.f, 1.f);
                const float inv = 1.f - u;
                p = 1.f - inv * inv * inv;
            }
            lastP_ = p;
        } else {
            if (c.reducedMotion) { *this = {}; return; }
            constexpr float closeDuration = 0.20f;
            const float u = clampf((c.time - closedAt_) / closeDuration, 0.f, 1.f);
            if (u >= 1.f) { *this = {}; return; }
            const float inv = 1.f - u;
            p = closeStartP_ * (1.f - (1.f - inv * inv * inv));
            lastP_ = p;
        }
        const float width = std::min(260.f, c.vpW - 16), inner = width - 32;
        if (inner <= 0 || c.vpH < 100) { for (auto& b : buttons_) b = {}; return; }
        auto wrap = [&](const std::string& text, float size, FontWeight weight) {
            std::vector<std::string> lines;
            TextEditState chars(text);
            for (size_t start = 0; start < text.size();) {
                size_t end = start, space = start;
                while (end < text.size()) {
                    size_t next = chars.nextChar(end);
                    if (end > start && renderer.measureTextWidth(text.substr(start, next-start), size, weight) > inner-12) {
                        if (space > start) end = space;
                        break;
                    }
                    if (text[end] == ' ') space = end;
                    end = next;
                }
                lines.push_back(text.substr(start, end-start));
                start = text.find_first_not_of(' ', end);
            }
            return lines;
        };
        auto title = wrap(showingHelp_ ? "How it works" : question_, 13, FontWeight::Semibold);
        auto detail = wrap(showingHelp_ ? help_ : detail_, 12, FontWeight::Regular);
        float height = 80 + 16 * title.size() + (detail.empty() ? 0 : 8 + 15 * detail.size());
        const bool single = actions_.size() == 1;
        const bool multi3 = actions_.size() >= 3;
        const int multiCount = std::min(4, int(actions_.size()));
        bool stack = multi3 || (!single && inner < 190);
        float accessory = field_ || suppression_ ? 36.f : 0.f;
        float footer = (multi3 ? (28.f + 34.f * multiCount) : (stack ? 96.f : 62.f)) + accessory;
        float h = std::min(height + footer + 18, c.vpH - 16);
        lg::Rect box{std::round((c.vpW-width)/2), std::round((c.vpH-h)/2 - 18.f * (1.f - p)), width, h};
        body_ = {box.x+16,box.y+18,inner,std::max(0.f,h-footer-18)};
        limit_ = std::max(0.f,height-body_.h);
        offset_ = std::min(offset_,limit_);
        DrawList::ScopedOverlayGroup overlay(out, DrawList::OverlayLayer::Alert);
        auto theme = themeFor(c);
        out.uiOverlayRects.push_back(makeRectCmd(c,{0,0,c.vpW,c.vpH},0,Vec4::hex(0,.28f * p)));
        surface_.draw(c, out, box, [&] {
            const auto surfaceStart = detail::beginOverlaySurface(out);
            drawFloatingPanel(c,out,box);
            Vec4 clip{body_.x,body_.y,inner,body_.h};
            float x = body_.x+6, y = body_.y-offset_;
            if (icon_) {
                ImageStyle style; style.layer = ImageLayer::Overlay; style.clipRect = clip;
                out.drawImage(icon_,{x,y,64,64},style);
            } else putTextCmd(c,out,"sf:globe",x+32,y+32,48,FontWeight::Regular,theme.accentBlue,1,2,clip);
            y += 80;
            for (const auto& line : title) {
                putTextCmd(c,out,line,x,y+8,13,FontWeight::Semibold,theme.textPrimary,0,2,clip);
                y += 16;
            }
            y += 8;
            for (const auto& line : detail) {
                putTextCmd(c,out,line,x,y+7,12,FontWeight::Regular,theme.textSecondary,0,2,clip);
                y += 15;
            }
            if (field_) {
                field_->frame = {body_.x,body_.bottom()+4,inner,28};
                if (pendingFocus_) {
                    field_->focus();
                    if (selectAll_) field_->editor.selectAll(c.time);
                    pendingFocus_ = false;
                }
                field_->draw(c,out,renderer);
            }
            if (suppression_) {
                check_ = {body_.x,body_.bottom()+8,inner,20};
                ControlState state;
                state.focused = focus_ == 2;
                const float checkProgress = stepCheckboxAnim(suppressionAnim_, suppression_->checked, dt, 0.14f, true);
                lg::CheckboxRadioConfig cbCfg;
                cbCfg.borderColor = lg::Vec4::rgba(0.f, 0.f, 0.f, 0.f);
                drawCheckbox(c,out,theme,check_.x,check_.y,suppression_->checked,suppression_->title,
                             {check_.x,check_.y,check_.w,check_.h},&cbCfg,state,false,true,checkProgress);
            }
            out.beginOverlayGroup(DrawList::OverlayLayer::Alert);
            const Vec4 buttonClip{box.x, box.y, width, h};
            if (!help_.empty()) {
                helpButton_ = {box.right() - 44, box.y + 16, 26, 26};
                closeButton_ = {helpButton_.x - 34, helpButton_.y, 26, 26};
                drawGlassCapsuleButton(c, out, helpButton_, "?", glassPress_.button(c, helpButton_, down_ == helpIndex), false, true, buttonClip);
                drawGlassCapsuleButton(c, out, closeButton_, "sf:xmark", glassPress_.button(c, closeButton_, down_ == closeIndex), false, true, buttonClip);
            }
            for (auto& b : buttons_) b = {};
            if (multi3) {
                for (int i = 0; i < multiCount; ++i) {
                    auto& r = buttons_[i];
                    r = {body_.x, box.bottom() - 44.f - (multiCount - 1 - i) * 34.f, inner, 28.f};
                    auto state = glassPress_.button(c, r, down_ == i, enabled(i));
                    state.focused = focus_ == i && c.windowActive;
                    const bool primary = i == 0 && actions_[i].role == AlertActionRole::Default;
                    drawGlassCapsuleButton(c, out, r, actions_[i].title, state, primary, true, buttonClip);
                }
            } else {
                float w = stack || single ? inner : (inner-8)/2;
                for (int i=single ? 1 : 0;i<2;++i) {
                    auto& r = buttons_[i];
                    r = {body_.x+(stack || single ? 0 : i*(w+8)),box.bottom()-44-(stack && !i ? 34 : 0),w,28};
                    auto state = glassPress_.button(c, r, down_ == i, enabled(i));
                    state.focused = focus_ == i && c.windowActive;
                    drawGlassCapsuleButton(c, out, r, actions_[1-i].title, state, i == 1 && state.enabled, true, buttonClip);
                }
            }
            detail::finishOverlaySurface(out, surfaceStart, box.center(), {0.f, 0.f}, {1.f, 1.f}, p);
        });
    }
};
}
