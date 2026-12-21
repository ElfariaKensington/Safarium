#pragma once
#include "elements.hpp"
#include <utility>

namespace safarium {
// Portable counterpart to the AppKit site permission sheet.
class SitePermissionDialog {
    std::string question_, detail_;
    lg::Image icon_;
    std::function<void(bool)> reply_;
    lg::Rect buttons_[2]{}, body_{};
    int down_ = -1, focus_ = -1;
    float offset_ = 0, limit_ = 0;

    void finish(bool allow) {
        auto reply = std::move(reply_);
        dismiss();
        if (reply) reply(allow);
    }

public:
    bool isRendered() const { return bool(reply_); }
    void dismiss() { *this = {}; }
    void present(lg::Image icon, std::string question, std::string detail, std::function<void(bool)> reply) {
        dismiss();
        icon_ = std::move(icon);
        question_ = std::move(question);
        detail_ = std::move(detail);
        reply_ = std::move(reply);
    }

    void input(const lg::InputEvent& e) {
        using namespace lg;
        if (!reply_) return;
        using E = InputEvent;
        Vec2 point{e.x, e.y};
        int hit = buttons_[0].w > 0 && buttons_[0].contains(point) ? 0 :
                  buttons_[1].w > 0 && buttons_[1].contains(point) ? 1 : -1;
        if (e.type == E::FocusLost || e.type == E::Cancel) down_ = -1;
        if (e.type == E::MouseDown) down_ = hit;
        if (e.type == E::MouseUp && std::exchange(down_, -1) == hit && hit >= 0) finish(hit == 1);
        if (e.type == E::Scroll && body_.contains(point))
            offset_ = clampf(offset_ - e.dy * (e.precise ? 1.f : 30.f), 0, limit_);
        if (e.type != E::KeyDown) return;
        if (e.keyCode == KeyCode::Escape) return finish(false);
        if (e.cmd || e.ctrl || e.alt) return;
        if (e.keyCode == KeyCode::Tab) focus_ = focus_ < 0 ? int(e.shift) : 1 - focus_;
        if (e.keyCode == KeyCode::Return || e.keyCode == KeyCode::KeypadEnter) return finish(focus_ != 0);
        if (e.ch == ' ' && focus_ >= 0) finish(focus_ == 1);
    }

    void draw(const lg::ElementContext& c, lg::DrawList& out, lg::Renderer& renderer) {
        using namespace lg;
        if (!reply_) return;
        const float width = std::min(260.f, c.vpW - 16), inner = width - 32;
        if (inner <= 0 || c.vpH < 100) { buttons_[0] = buttons_[1] = {}; return; }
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
        auto title = wrap(question_, 13, FontWeight::Semibold);
        auto detail = wrap(detail_, 12, FontWeight::Regular);
        float height = 80 + 16 * title.size() + (detail.empty() ? 0 : 8 + 15 * detail.size());
        bool stack = inner < 190;
        float footer = stack ? 96 : 62;
        float h = std::min(height + footer + 18, c.vpH - 16);
        lg::Rect box{std::round((c.vpW-width)/2), std::round((c.vpH-h)/2), width, h};
        body_ = {box.x+16,box.y+18,inner,std::max(0.f,h-footer-18)};
        limit_ = std::max(0.f,height-body_.h);
        offset_ = std::min(offset_,limit_);
        DrawList::ScopedOverlayGroup overlay(out, DrawList::OverlayLayer::Alert);
        auto theme = themeFor(c);
        out.uiOverlayRects.push_back(makeRectCmd(c,{0,0,c.vpW,c.vpH},0,Vec4::hex(0,.28f)));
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
        float w = stack ? inner : (inner-8)/2;
        for (int i=0;i<2;++i) {
            auto& r = buttons_[i];
            r = {body_.x+(stack ? 0 : i*(w+8)),box.bottom()-44-(stack && !i ? 34 : 0),w,28};
            ControlState state;
            state.focused = focus_ == i && c.windowActive;
            state.hovered = r.contains(c.mouse) && c.windowActive;
            state.pressed = state.hovered && down_ == i;
            auto bg = i ? (state.pressed ? theme.accentBlueClicked : theme.accentBlue)
                        : (state.pressed ? theme.borderedClicked : theme.borderedIdle);
            drawPushButton(c,out,r,i ? "Allow" : "Don’t Allow",bg,i ? Vec4::hex(0xffffff) : theme.textPrimary,
                           {box.x,box.y,width,h},true,14,nullptr,state);
        }
    }
};
}
