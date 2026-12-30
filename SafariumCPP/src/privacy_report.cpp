#include "safarium_app.hpp"
#include "scroll_units.hpp"
#include <algorithm>
#include <cctype>
#include <tuple>

namespace safarium {
using namespace lg;

namespace {
struct ReportLayout {
    Rect query, settings, clear, modes[2];
    float cardsY, bannerY, bodyY;
    explicit ReportLayout(Rect r, bool banner) {
        const float headerHeight = clampf(r.h - (34 + 12 + 80 + 12 + (banner ? 72 : 0) + 28 + 12 + 210 + 18), 42, 102);
        const float headerCenter = r.y + 34 + headerHeight * .5f;
        clear = {r.right()-118,headerCenter-12,98,24};
        settings = {clear.x-146,headerCenter-12,138,24};
        query = {std::max(r.x+203,settings.x-220),headerCenter-12,0,24};
        query.w = std::max(0.f, settings.x-10-query.x);
        cardsY = r.y + 34 + headerHeight + 12;
        bannerY = cardsY + 92;
        const float modeY = bannerY + (banner ? 72 : 0);
        modes[0] = {r.x+20,modeY+2,105,24};
        modes[1] = {r.x+125,modeY+2,105,24};
        bodyY = modeY + 40;
    }
};
Vec4 categoryColor(std::string category) {
    std::transform(category.begin(),category.end(),category.begin(),[](unsigned char c){return char(std::tolower(c));});
    if (category.find("fingerprint") != std::string::npos) return Vec4::hex(0xbf35dc);
    if (category.find("cookie") != std::string::npos) return Vec4::hex(0xffc92a);
    if (category.find("analytics") != std::string::npos) return Vec4::hex(0x307ff9);
    if (category.find("data broker") != std::string::npos) return Vec4::hex(0xa2845e);
    if (category.find("advertis") != std::string::npos) return Vec4::hex(0xff9500);
    if (category.find("social") != std::string::npos) return Vec4::hex(0xff375f);
    if (category.find("link") != std::string::npos) return Vec4::hex(0x32ade6);
    if (category.find("https") != std::string::npos) return Vec4::hex(0x34c759);
    return Vec4::hex(0x8e8e93);
}

Vec4 clip(Rect r) { return {r.x, r.y, r.w, r.h}; }
std::string number(int n, const std::string& noun) {
    return std::to_string(n) + " " + noun + (n == 1 ? "" : "s");
}
}

bool SafariumApp::privacyReportInput(const InputEvent& ev) {
    const auto r = privacyReportSurfaceRect();
    auto snapshot = privateMode_ ? nullptr : privacyEngine_.snapshot();
    ReportLayout layout(r, snapshot && !snapshot->topTrackers.empty());
    auto reset = [&] { reportListScroll_ = reportDetailScroll_ = 0; };
    if (ev.type == InputEvent::KeyDown) {
        if ((ev.cmd || ev.ctrl) && (ev.ch == 'f' || ev.ch == 'F')) {
            reportFocused_ = true;
            reportFilter_.selectAll(time_);
            return true;
        }
        if (ev.keyCode == KeyCode::Escape) {
            if (!reportFocused_ || reportFilter_.text.empty()) return false;
            reportFilter_.setText("");
            reset();
        } else if (reportFocused_) {
            auto previous = reportFilter_.text;
            if (reportFilter_.handleKey(ev, time_) == TextEditAction::Submitted) reportFocused_ = false;
            if (reportFilter_.text != previous) reset();
        }
        return true;
    }
    if (ev.type == InputEvent::Scroll) {
        float delta = ev.dy * (scrollUsesPoints(ev) ? 1.f : 44.f);
        if (reportList_.contains({ev.x,ev.y})) reportListScroll_ = clampf(reportListScroll_ - delta, 0, reportListMax_);
        if (reportDetail_.contains({ev.x,ev.y})) reportDetailScroll_ = clampf(reportDetailScroll_ - delta, 0, reportDetailMax_);
        return true;
    }
    if (ev.type == InputEvent::MouseUp || ev.type == InputEvent::Cancel || ev.type == InputEvent::FocusLost)
        reportFilter_.handleMouseUp();
    if (ev.type == InputEvent::Cancel || ev.type == InputEvent::FocusLost) {
        settingsUI_.reportClearFilterPressed = false;
        settingsUI_.reportSegmentPressed = -1;
    }

    configureGlassCapsuleButton(settingsUI_.reportSettingsBtn, "Privacy Settings…");
    settingsUI_.reportSettingsBtn.frame = layout.settings;
    settingsUI_.reportSettingsBtn.config.onClick = [this] {
        setSettingsTab(2);
        setSettingsSheetOpen(true);
    };
    if (settingsUI_.reportSettingsBtn.input(ev)) return true;

    configureGlassCapsuleButton(settingsUI_.reportClearBtn, "Clear Report");
    settingsUI_.reportClearBtn.frame = privateMode_ ? Rect{} : layout.clear;
    settingsUI_.reportClearBtn.setEnabled(!privateMode_);
    settingsUI_.reportClearBtn.config.onClick = [this] {
        if (!privateMode_) {
            privacyEngine_.clearReport();
            reportListScroll_ = reportDetailScroll_ = 0;
        }
    };
    if (!privateMode_ && settingsUI_.reportClearBtn.input(ev)) return true;

    const Vec2 pt{ev.x, ev.y};
    if (settingsUI_.reportClearFilterPressed) {
        if (ev.type == InputEvent::MouseMove) return true;
        if (ev.type == InputEvent::MouseUp) {
            settingsUI_.reportClearFilterPressed = false;
            if (reportClear_.w > 0 && reportClear_.inset(-3.f).contains(pt)) {
                reportFilter_.setText("");
                reset();
            }
            return true;
        }
    }
    if (settingsUI_.reportSegDragging) {
        const float segSpan = std::max(1.f, layout.modes[1].center().x - layout.modes[0].center().x);
        const float norm = clampf((pt.x - layout.modes[0].center().x) / segSpan, 0.f, 1.f);
        if (ev.type == InputEvent::MouseMove) {
            settingsUI_.reportSegDragPos = norm;
            settingsUI_.reportSegSpring.target = norm;
            return true;
        }
        if (ev.type == InputEvent::MouseUp || ev.type == InputEvent::Cancel || ev.type == InputEvent::FocusLost) {
            settingsUI_.reportSegDragging = false;
            settingsUI_.reportSegmentPressed = -1;
            const int nextMode = norm >= 0.5f ? 1 : 0;
            if (privacyTabMode_ != nextMode) {
                privacyTabMode_ = nextMode;
                reset();
            }
            settingsUI_.reportSegSpring.target = float(privacyTabMode_);
            settingsUI_.reportSegLift.target = 0.f;
            return true;
        }
        return true;
    }

    if (ev.type == InputEvent::MouseMove && reportFilter_.mouseSelecting) reportFilter_.handleMouseDrag(ev.x, time_);
    if (ev.type != InputEvent::MouseDown || !r.contains(pt)) return false;
    reportFocused_ = layout.query.contains(pt);
    if (reportFocused_) {
        if (reportClear_.w > 0 && reportClear_.inset(-3.f).contains(pt)) {
            settingsUI_.reportClearFilterPressed = true;
        } else reportFilter_.handleMouseDown(pt.x, ev.clickCount, ev.shift, time_);
    } else if (layout.modes[0].contains(pt) || layout.modes[1].contains(pt)) {
        const float segSpan = std::max(1.f, layout.modes[1].center().x - layout.modes[0].center().x);
        const float norm = clampf((pt.x - layout.modes[0].center().x) / segSpan, 0.f, 1.f);
        settingsUI_.reportSegDragging = true;
        settingsUI_.reportSegDragPos = norm;
        settingsUI_.reportSegmentPressed = norm >= 0.5f ? 1 : 0;
        settingsUI_.reportSegSpring.target = norm;
        settingsUI_.reportSegLift.target = 1.f;
    } else if (reportList_.contains(pt)) {
        for (const auto& [row,host] : reportRows_) if (row.contains(pt)) {
            selectedReportHost_[privacyTabMode_] = host;
            reportDetailScroll_ = 0;
            break;
        }
    }
    return true;
}

void SafariumApp::drawPrivacyReportSheet(const ElementContext& ctx, DrawList& out, const ThemeColors& tc) {
    if (!privacySheet_.isRendered()) return;
    privacySheet_.margin = std::min(68.f, std::max(16.f,(vpH_-460.f)/2));
    privacySheet_.content = [this, tc](const ElementContext& c, DrawList& dl, Rect r, ControlState) {
        static const PrivacySummary empty{};
        auto snapshot = privateMode_ ? nullptr : privacyEngine_.snapshot();
        const auto& s = snapshot ? *snapshot : empty;
        const bool trackers = privacyTabMode_ == 1;
        const auto& rows = trackers ? s.topTrackers : s.topWebsites;
        auto indices = s.filtered(trackers, reportFilter_.text);
        ReportLayout layout(r, !s.topTrackers.empty());
        auto text = [&](const std::string& str, float x, float y, float size, bool bold, Vec4 color, int align = 0, Vec4 bounds = {}) {
            putTextCmd(c, dl, str, x, y, size, bold ? FontWeight::Semibold : FontWeight::Regular, color, align, 2, bounds);
        };
        auto fill = [&](Rect box, float radius, Vec4 color, Vec4 bounds = {}) {
            dl.uiOverlayRects.push_back(makeRectCmd(c,box,radius,color,{},0,{},0,0,bounds));
        };
        auto cardSurface = [&](Rect box, float radius = 14) {
            dl.uiOverlayRects.push_back(makeRectCmd(c, box, radius,
                c.darkMode ? Vec4::rgba(1,1,1,.035f) : Vec4::rgba(1,1,1,.76f),
                tc.separator,.5f));
        };
        const auto green = Vec4::hex(0x34c759);
        const float headerCenter = layout.clear.center().y;
        text("sf:shield.lefthalf.filled",r.x+36,headerCenter,28,true,green,1);
        text("Privacy Report",r.x+62,headerCenter-8,20,true,tc.textPrimary);
        text("Last 30 Days",r.x+62,headerCenter+13,12,false,tc.textSecondary);
        TextFieldConfig filterCfg;
        filterCfg.useGlassSurface = true;
        filterCfg.cornerRadius = 12.f;
        filterCfg.showFocusRing = false;
        filterCfg.fontSize = 12.5f;
        filterCfg.fontWeight = FontWeight::Regular;
        filterCfg.padX = 10.f;
        reportClear_ = drawTextField(glassPress_.field(c, layout.query),dl,*rendererRef_,tc,layout.query,reportFilter_,"Filter websites or trackers",
                                     reportFocused_,{},-1,12,-1,-1,1,true,"sf:magnifyingglass",&filterCfg);
        configureGlassCapsuleButton(settingsUI_.reportSettingsBtn, "Privacy Settings…");
        settingsUI_.reportSettingsBtn.frame = layout.settings;
        settingsUI_.reportSettingsBtn.draw(c, dl);
        if (!privateMode_) {
            configureGlassCapsuleButton(settingsUI_.reportClearBtn, "Clear Report");
            settingsUI_.reportClearBtn.frame = layout.clear;
            settingsUI_.reportClearBtn.setEnabled(true);
            settingsUI_.reportClearBtn.draw(c, dl);
        }
        using std::to_string;
        const float width = (r.w-70)/4;
        auto card = [&](int i, std::string title, std::string symbol, std::string value, std::string detail, Vec4 accent) {
            Rect box{r.x+20+i*(width+10),layout.cardsY,width,80};
            cardSurface(box);
            text(symbol,box.x+16,box.y+17,12,true,accent,1);
            text(title,box.x+27,box.y+17,10.2f,false,tc.textSecondary,0,{box.x+27,box.y,box.w-33,34});
            text(value,box.x+12,box.y+41,22,true,tc.textPrimary);
            text(detail,box.x+12,box.y+64,11,false,tc.textSecondary,0,clip(box));
        };
        card(0,"Trackers Prevented","sf:shield.lefthalf.filled",to_string(s.trackersPrevented),to_string(s.totalBlockedRequests)+" requests blocked",green);
        card(1,"Websites Contacting Trackers","sf:globe",to_string(s.websitesPercent)+"%",to_string(s.websitesWithTrackers)+" of "+to_string(s.websitesVisited)+" sites",tc.accentBlue);
        card(2,"HTTPS & Link Cleaning","sf:lock.shield.fill",to_string(s.httpsUpgrades+s.linksCleaned),to_string(s.httpsUpgrades)+" upgrades · "+to_string(s.linksCleaned)+" links",Vec4::hex(0x30b0c7));
        card(3,"Anti-Fingerprinting & Cookies","sf:hand.raised.fill",to_string(s.fingerprintsBlocked+s.cookiesBlocked),to_string(s.fingerprintsBlocked)+" probes · "+to_string(s.cookiesBlocked)+" cookies",Vec4::hex(0x5856d6));
        if (!s.topTrackers.empty()) {
            Rect banner{r.x+20,layout.bannerY,r.w-40,60};
            cardSurface(banner,12);
            auto& t = s.topTrackers.front();
            text("sf:eye.slash.circle.fill",banner.x+22,banner.y+20,15,true,green,1);
            text("Most contacted tracker: "+t.host+" ("+t.tracker.owner+") was prevented from profiling you across "+number(t.count,"website")+".",
                 banner.x+40,banner.y+18,12.5f,true,tc.textPrimary,0,{banner.x+40,banner.y+3,banner.w-52,30});
            float x = banner.x+40;
            for (size_t i=0; i<std::min<size_t>(4,s.categories.size()); ++i) {
                auto name = s.categories[i].first+" · "+to_string(s.categories[i].second);
                float w = rendererRef_->measureTextWidth(name,11,FontWeight::Semibold)+16;
                if (x+w > banner.right()-10) break;
                auto color = categoryColor(name);
                fill({x,banner.y+32,w,18},9,Vec4::rgba(color.x,color.y,color.z,.14f));
                text(name,x+8,banner.y+41,11,true,color);
                x += w+6;
            }
        }
        Rect segTrack{layout.modes[0].x, layout.modes[0].y, 210.f, 24.f};
        dl.uiOverlayRects.push_back(makeRectCmd(c, segTrack, 12.f,
            c.darkMode ? Vec4::rgba(1, 1, 1, .10f) : Vec4::rgba(0, 0, 0, .06f),
            c.darkMode ? Vec4::rgba(1, 1, 1, .10f) : Vec4::rgba(0, 0, 0, .06f), .5f));
        if (!settingsUI_.reportSegSnapped) {
            settingsUI_.reportSegSpring.snap(float(privacyTabMode_));
            settingsUI_.reportSegSnapped = true;
        }
        const float segT = clampf(settingsUI_.reportSegSpring.value, 0.f, 1.f);
        const float lift = clampf(settingsUI_.reportSegLift.value, 0.f, 1.f);
        const Rect pill0 = layout.modes[0].inset(1.5f, 1.5f);
        const Rect pill1 = layout.modes[1].inset(1.5f, 1.5f);
        const Rect basePill{lerpf(pill0.x, pill1.x, segT), pill0.y,
                            lerpf(pill0.w, pill1.w, segT), pill0.h};
        const float restAlpha = 1.f - lift;
        {
            DrawList::ScopedOverlayGroup segGroup(dl, DrawList::OverlayLayer::Panel);
            if (restAlpha > 0.02f) {
                auto thumbGlass = makeGlassCmd(c, basePill, 10.5f, GlassVariant::ControlPill, {}, {},
                                               c.windowActive && segTrack.contains(c.mouse), false);
                applyGlassButtonMaterial(c, thumbGlass, nullptr, false);
                thumbGlass.fillColor = c.darkMode ? Vec4::rgba(1.f, 1.f, 1.f, .24f)
                                                  : Vec4::rgba(1.f, 1.f, 1.f, .86f);
                thumbGlass.faceWhite = 1.f;
                thumbGlass.faceBlack = c.darkMode ? .06f : .02f;
                thumbGlass.rimHighlightAmount = (c.darkMode ? .26f : .50f) * c.optRim;
                thumbGlass.transparency = 1.f - restAlpha;
                dl.glassOverlay.push_back(thumbGlass);
            }
            for (int i = 0; i < 2; ++i) {
                bool active = (i == privacyTabMode_);
                text(i ? "Trackers" : "Websites", layout.modes[i].center().x, layout.modes[i].center().y,
                     13.f, active, tc.textPrimary, 1);
            }
        }
        if (lift > 0.02f) {
            const float padX = 7.f * lift;
            const float padY = 5.f * lift;
            const Rect lensRect{basePill.x - padX, basePill.y - padY,
                                basePill.w + padX * 2.f, basePill.h + padY * 2.f};
            const float lensRadius = lerpf(10.5f, lensRect.h * 0.5f, lift);
            auto lens = makeGlassCmd(c, lensRect, lensRadius, GlassVariant::LensKnob,
                                     {}, {}, true, true, false, 1.f, 1.f, 1.f);
            lens.refractionAmount *= lift;
            lens.dispersion *= lift;
            lens.rimHighlightAmount *= lift;
            lens.shadowAlpha *= lift;
            // glassTopLens runs before panels. Sample the labels in the next panel pass.
            DrawList::ScopedOverlayGroup lensGroup(dl, DrawList::OverlayLayer::Panel);
            dl.glassOverlay.push_back(lens);
        }
        text(number(int(indices.size()),trackers?"tracker":"website"),r.right()-24,layout.modes[0].center().y,12,false,tc.textSecondary,2);
        const float top = layout.bodyY;
        reportRows_.clear();
        float height = std::max(1.f,r.bottom()-18-top);
        const float masterW = std::min(320.f,r.w*.39f);
        reportList_ = {r.x+20,top,masterW,height};
        reportDetail_ = {reportList_.right()+12,top,r.right()-20-(reportList_.right()+12),height};
        if (indices.empty()) {
            bool query = reportFilter_.text.find_first_not_of(" \t\n\r") != std::string::npos;
            cardSurface({r.x+20,top,r.w-40,height});
            float centerY = top+height/2;
            text("sf:shield.lefthalf.filled",r.center().x,centerY-34,40,false,green,1);
            text(query ? "No Matches for \""+reportFilter_.text+"\"" : "No Trackers Prevented Yet",r.center().x,centerY+4,16,true,tc.textPrimary,1,{r.x+22,top,r.w-44,height});
            text(query ? "Try a different website domain, tracker name, or clear the search filter." :
                 trackers ? "Prevented tracker entities and the websites contacting them over the last 30 days will appear here." :
                 "As you browse in non-private windows, Safarium will list websites and the trackers prevented from profiling you.",
                 r.center().x,centerY+27,12.5f,false,tc.textSecondary,1,{r.x+22,top,r.w-44,height});
            return;
        }
        cardSurface(reportList_);
        cardSurface(reportDetail_);
        auto& selected = selectedReportHost_[privacyTabMode_];
        size_t current = indices.front();
        int maxValue = 1;
        for (auto i : indices) {
            if (rows[i].host == selected) current = i;
            maxValue = std::max(maxValue,trackers ? rows[i].count : rows[i].secondaryCount);
        }
        if (selected != rows[current].host) { selected = rows[current].host; reportDetailScroll_ = 0; }
        constexpr float stride = 57;
        reportListMax_ = std::max(0.f,indices.size()*stride+16-height);
        reportListScroll_ = clampf(reportListScroll_,0,reportListMax_);
        auto bounds = clip(reportList_);
        for (size_t k = size_t(reportListScroll_/stride); k < indices.size(); ++k) {
            const auto& row = rows[indices[k]];
            Rect b{reportList_.x+8,top+8+k*stride-reportListScroll_,reportList_.w-16,stride-4};
            if (b.y >= reportList_.bottom()) break;
            reportRows_.emplace_back(b,row.host);
            bool active = row.host == selected;
            if (active || b.contains(mouse_)) {
                const auto hover = c.darkMode ? Vec4::rgba(1,1,1,.08f) : Vec4::rgba(0,0,0,.05f);
                fill(b,9,active ? tc.accentBlue : hover,bounds);
            }
            float ratio = float(trackers ? row.count : row.secondaryCount)/maxValue;
            Rect track{b.x+10,b.bottom()-9,b.w-20,5};
            fill(track,2.5f,Vec4::rgba(tc.separator.x,tc.separator.y,tc.separator.z,.22f),bounds);
            if (ratio>0) fill({track.x,track.y,track.w*ratio,track.h},2.5f,
                active ? Vec4::rgba(1,1,1,.9f) : trackers ? tc.accentBlue : green,bounds);
            auto sub = trackers ? row.tracker.owner+" · Across "+number(row.count,"website") :
                       row.count ? number(row.count,"tracker") : row.upgrades ? "Upgraded to HTTPS" : "Protections active";
            Vec4 labelClip{b.x,top,b.w-44,height};
            putTextCmd(c,dl,row.host,b.x+10,b.y+15,12.5f,active?FontWeight::Semibold:FontWeight::Medium,
                active?Vec4::hex(0xffffff):tc.textPrimary,0,2,labelClip);
            text(sub,b.x+10,b.y+33,11,false,active?Vec4::rgba(1,1,1,.88f):tc.textSecondary,0,labelClip);
            text(to_string(row.secondaryCount),b.right()-10,b.y+15,11.5f,true,active?Vec4::hex(0xffffff):tc.textSecondary,2,bounds);
        }
        auto& row = rows[current];
        bounds = clip(reportDetail_);
        float x = reportDetail_.x+16, y = top+14-reportDetailScroll_;
        auto line = [&](const std::string& str, bool bold=false, float size=12.f) {
            if (y < top+height && y+size+10 > top)
                text(str,x,y+size/2+5,size,bold,bold?tc.textPrimary:tc.textSecondary,0,bounds);
            y += size+10;
        };
        line(row.host,true,17);
        if (trackers) {
            auto& t = row.tracker;
            line(t.category,true);
            line("Owner: "+t.owner+" · "+to_string(t.blocked)+" requests blocked across "+number(row.count,"website"));
            if (!t.domains.empty()) {
                line("Observed Tracker Hosts",true,13);
                for (auto& d : t.domains) line(d);
            }
            line("Websites Contacting "+row.host,true,13);
            for (auto& host : t.websites) line(host);
        } else {
            line(to_string(row.count)+" unique trackers · "+to_string(row.secondaryCount)+" requests blocked");
            const std::tuple<const char*,int,Vec4> badges[] = {
                {"Cookies Blocked",row.cookies,Vec4::hex(0xff9500)},
                {"Links Cleaned",row.links,Vec4::hex(0x30b0c7)},
                {"Fingerprinting Neutralized",row.fingerprints,Vec4::hex(0xbf35dc)},
                {"HTTPS Upgrades",row.upgrades,green},
                {"Bounce Trackers",row.bounces,tc.accentBlue}
            };
            float chipX=x;
            bool anyBadge=false;
            auto chip = [&](const std::string& name, float bx, float by, Vec4 color, float width) {
                fill({bx,by,width,18},9,Vec4::rgba(color.x,color.y,color.z,.14f),bounds);
                text(name,bx+7,by+9,11,true,color,0,bounds);
            };
            for (const auto& [name,count,color] : badges) {
                if (!count) continue;
                const auto value = std::string(name)+": "+to_string(count);
                const float width = std::min(reportDetail_.w-32,rendererRef_->measureTextWidth(value,11,FontWeight::Semibold)+14);
                if (chipX > x && chipX+width>reportDetail_.right()-16) { chipX=x; y+=24; }
                if (y<top+height && y+18>top) chip(value,chipX,y,color,width);
                chipX+=width+6; anyBadge=true;
            }
            if (anyBadge) y+=28;
            if (y>=top && y<top+height) fill({x,y,reportDetail_.w-32,1},0,tc.separator,bounds);
            y+=10;
            line("Trackers Prevented on "+row.host,true,12.5f);
            if (row.trackers.empty()) line("No third-party trackers contacted on "+row.host+".");
            for (auto& t : row.trackers) {
                Rect trackerRow{x,y,reportDetail_.w-32,42};
                if (y<top+height && y+42>top) {
                    fill(trackerRow,10,Vec4::rgba(tc.textPrimary.x,tc.textPrimary.y,tc.textPrimary.z,.04f),bounds);
                    const auto blocked = to_string(t.blocked)+" blocked";
                    const float countWidth=rendererRef_->measureTextWidth(blocked,11,FontWeight::Semibold);
                    const float hostWidth=rendererRef_->measureTextWidth(t.host,13,FontWeight::Semibold);
                    const float categoryWidth=rendererRef_->measureTextWidth(t.category,11,FontWeight::Semibold)+14;
                    float categoryX=std::min(x+10+hostWidth+8,trackerRow.right()-countWidth-categoryWidth-24);
                    text(t.host,x+10,y+12,13,true,tc.textPrimary,0,{x+10,top,std::max(0.f,categoryX-x-16),height});
                    if (categoryX>=x+10) chip(t.category,categoryX,y+3,categoryColor(t.category),categoryWidth);
                    text(blocked,trackerRow.right()-10,y+12,11,true,tc.textSecondary,2,bounds);
                    std::string subtitle=t.owner.empty()?t.host:t.owner;
                    if(!t.domains.empty()) {
                        subtitle+=" · Hosts: ";
                        for(const auto& domain:t.domains) { if(subtitle.ends_with(": ")) subtitle+=domain; else subtitle+=", "+domain; }
                    }
                    text(subtitle,x+10,y+30,11,false,tc.textSecondary,0,{x+10,top,trackerRow.w-20,height});
                }
                y+=52;
            }
        }
        reportDetailMax_ = std::max(0.f,y+reportDetailScroll_-top-height);
        reportDetailScroll_ = clampf(reportDetailScroll_,0,reportDetailMax_);
        auto scrollbar = [&](Rect pane, float scroll, float maximum) {
            if (maximum <= 0) return;
            float h = std::max(16.f,height*height/(height+maximum));
            fill({pane.right()-4,top+(height-h)*scroll/maximum,3,h},1.5f,tc.separator);
        };
        scrollbar(reportList_,reportListScroll_,reportListMax_);
        scrollbar(reportDetail_,reportDetailScroll_,reportDetailMax_);
    };
    if (auxiliaryWindow_ == AuxiliaryWindow::PrivacyReport)
        privacySheet_.content(ctx,out,privacyReportSurfaceRect(),{});
    else privacySheet_.draw(ctx,out);
}
} // namespace safarium
