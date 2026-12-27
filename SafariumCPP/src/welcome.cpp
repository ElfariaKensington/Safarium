#include "welcome.hpp"
#include "glass_button_style.hpp"
#include "settings_ui_state.hpp"
#include <algorithm>
#include <cmath>
#include <utility>

namespace safarium {
using namespace lg;
namespace {
constexpr const char* layouts[] = {"compact", "separate", "vertical"};
constexpr const char* names[] = {"Compact", "Separate", "Vertical"};
constexpr float filmEnd = 4.025f;
constexpr float exitDuration = .275f;

float smooth(float a, float b, float t) {
    const float u = clampf((t-a)/(b-a), 0, 1);
    return u*u*(3-2*u);
}
float ease(float a, float b, float t) {
    const float u = clampf((t-a)/(b-a), 0, 1);
    return u*u*u*(u*(6*u-15)+10);
}
float bell(float x) { return std::exp(-x*x); }

Vec4 opacity(Vec4 color, float amount) {
    color.w *= amount;
    return color;
}

// The film and the moving wordmark must use precisely the same crop.
// Limit the crop on tall windows so the entire name stays on screen.
Rect filmBounds(const ElementContext& c) {
    const float h = std::min(c.vpW * .94f, std::max(c.vpH, c.vpW * 9 / 16));
    const float w = h * 16 / 9;
    return {(c.vpW-w)*.5f, (c.vpH-h)*.5f, w, h};
}

} // namespace

WelcomeScreen::WelcomeScreen(bool play, std::filesystem::path assets, Wallpapers wallpapers, DecodeJPEG decode)
    : assets_(std::move(assets)), wallpapers_(std::move(wallpapers)), decode_(decode) {
    wordmark_ = loadImageFile(assets_ / "welcome/wordmark.png");
    if (wordmark_.width() != 2400 || wordmark_.height() != 900) wordmark_ = {};
    if (!play || !wordmark_) skipIntro();
    if (wallpapers_[2].preview) paper_ = 2;
    else if (wallpapers_[1].preview) paper_ = 1;
    configureSettingsPopup(engine_);
    for (const auto& e : BrowserSettingsStore::searchEngines()) engine_.addItem(e.name, int(e.id)+1);
    engine_.setValue(int(SearchEngineId::Google)+1);
    google_ = loadImageFile(assets_ / "Components/FavoriteArtwork/google.com.png");
    engine_.drawLabel = [this](const ElementContext& c, DrawList& dl, Rect label, ControlState) {
        auto color = themeFor(c).textPrimary;
        if (!c.windowActive) color.w *= .48f;
        if (google_ && engine_.value() == int(SearchEngineId::Google)+1) {
            const float side = 17*scale_;
            dl.drawImage(google_, {label.x, label.center().y-side*.5f, side, side},
                         {.layer=ImageLayer::Overlay, .opacity=color.w});
            label.x += side + 6*scale_;
        }
        putTextCmd(c, dl, engine_.selectedItem()->label, label.x, label.center().y, engine_.config.fontSize,
                   FontWeight::Regular, color, 0, 2);
    };
    configureSettingsPopup(import_);
    import_.placeholder = "Choose Browser…";
    import_.onCommit = [this](int id) {
        importSource = import_.selectedItem()->label;
        action_ = id == 1 ? Action::ImportFile : Action::ImportBrowser;
        import_.setValue(0);
    };
    configureGlassCapsuleButton(start_, "Start Browsing", true, 43);
    start_.config.fontWeight = FontWeight::Semibold;
    start_.config.onClick = [this] { action_ = Action::Start; };
    configureGlassCapsuleButton(skip_, "Skip", false, 27);
    skip_.config.onClick = [this] { action_ = Action::Skip; };
}

void WelcomeScreen::importFinished(bool success) {
    import_.placeholder = success ? "Imported" : "Try Again…";
}

void WelcomeScreen::apply(BrowserSettingsData& prefs) const {
    prefs.tabLayout = layouts[layout_];
    prefs.searchEngine = SearchEngineId(engine_.value()-1);
    const int index = wallpapers_[paper_].index;
    prefs.showBackgroundImage = index >= 0;
    prefs.startPageWallpaperIndex = std::max(0, index);
    prefs.customWallpaperPath.clear();
}

void WelcomeScreen::focus(Focus group) {
    focus_ = group;
    engine_.blur();
    import_.blur();
    start_.blur();
    skip_.blur();
    if (group == Focus::Engine) engine_.focus();
    if (group == Focus::Import) import_.focus();
    if (group == Focus::Start) start_.focus();
    if (group == Focus::Skip) skip_.focus();
}

void WelcomeScreen::skipIntro() {
    elapsed_ = readyTime;
    film_.reset();
    pearl_ = {};
    lastFrame_ = {};
}

void WelcomeScreen::close(bool reducedMotion) {
    focus(Focus::None);
    error_ = false;
    surface_.cancel();
    closing_ = true;
    exit_ = reducedMotion ? exitDuration : 0;
}

bool WelcomeScreen::tick(float dt, bool reducedMotion) {
    if (reducedMotion && elapsed_ < readyTime) skipIntro();
    if (begun_ && elapsed_ < readyTime) elapsed_ = std::min(elapsed_ + dt, readyTime);
    start_.tick(dt, reducedMotion);
    skip_.tick(dt, reducedMotion);
    if (closing_) exit_ = reducedMotion ? exitDuration : exit_ + dt;
    return closing_ && exit_ >= exitDuration;
}

float WelcomeScreen::pageOpacity() const {
    return smooth(.075f, exitDuration, exit_);
}

bool WelcomeScreen::animating() const {
    return !ready() || surface_.animating() || start_.needsAnimation() || skip_.needsAnimation();
}

int WelcomeScreen::hit(Vec2 p) const {
    for (int i = 0; i < 3; ++i)
        if (Rect{layouts_[i].x, layouts_[i].y, layouts_[i].w, 104*scale_}.contains(p)) return i;
    for (int i = 0; i < 4; ++i)
        if ((!i || wallpapers_[i].preview) && swatches_[i].contains(p)) return i+3;
    return -1;
}

WelcomeScreen::Action WelcomeScreen::input(const InputEvent& ev, const ElementContext& c) {
    using E = InputEvent;
    if (closing_) return Action::None;
    if (ev.type != E::MouseDown) surface_.input(ev);
    const bool plainKey = ev.type == E::KeyDown && !ev.cmd && !ev.alt && !ev.ctrl;
    const bool enter = plainKey && (ev.keyCode == KeyCode::Return || ev.keyCode == KeyCode::KeypadEnter);
    const bool escape = plainKey && ev.keyCode == KeyCode::Escape;
    if (ev.type == E::Cancel || ev.type == E::FocusLost) {
        pressed_ = -1;
        focus(Focus::None);
        return Action::None;
    }
    if (!ready()) {
        if (ev.type == E::MouseMove) showSkip_ = true;
        if (escape || enter || (plainKey && ev.ch == ' ') || ev.type == E::MouseDown) skipIntro();
        return Action::None;
    }
    action_ = Action::None;
    for (auto* popup : {&engine_, &import_}) {
        if (popup->isOpen()) {
            popup->input(ev, c);
            return action_;
        }
    }
    if (escape) {
        if (pressed_ >= 0 || c.pointerDown) {
            surface_.cancel();
            pressed_ = -1;
            focus(Focus::None);
            return Action::None;
        }
        return Action::Skip;
    }
    if (plainKey && ev.keyCode == KeyCode::Tab) {
        constexpr int count = int(Focus::Skip);
        const int pos = focus_ == Focus::None && ev.shift ? 1 : int(focus_);
        focus(Focus((pos + (ev.shift ? count-2 : 0)) % count + 1));
        return Action::None;
    }
    const Vec2 p{ev.x,ev.y};
    if (ev.type == E::MouseDown) {
        focus(Focus::None);
        pressed_ = hit(p);
    }
    if (ev.type == E::MouseUp && pressed_ >= 0) {
        const int pressed = std::exchange(pressed_, -1);
        if (pressed == hit(p)) {
            if (pressed < 3) layout_ = pressed;
            else paper_ = pressed-3;
        }
        return Action::None;
    }
    if (plainKey && (focus_ == Focus::Layout || focus_ == Focus::Wallpaper)) {
        const int direction = ev.keyCode == KeyCode::LeftArrow || ev.keyCode == KeyCode::UpArrow ? -1 :
            ev.keyCode == KeyCode::RightArrow || ev.keyCode == KeyCode::DownArrow ? 1 : 0;
        if (direction) {
            if (focus_ == Focus::Layout) layout_ = (layout_+direction+3)%3;
            else do { paper_ = (paper_+direction+4)%4; } while (paper_ && !wallpapers_[paper_].preview);
            return Action::None;
        }
    }
    // Directory discovery may need access to protected data. Do it only
    // when the user actually opens the import picker, never on launch.
    if ((ev.type == E::MouseDown && import_.frame.contains(p)) ||
        (focus_ == Focus::Import && plainKey && (enter || ev.ch == ' ' ||
           ev.keyCode == KeyCode::UpArrow || ev.keyCode == KeyCode::DownArrow))) {
        import_.contextMenu.items.clear();
        int id = 1;
        if (discoverBrowsers)
            for (const auto& name : discoverBrowsers()) import_.addItem(name, ++id);
        if (id == 1) import_.addItem("No browsers found", 2).enabled = false;
        import_.contextMenu.addSeparator();
        import_.addItem("Bookmarks File or Folder…", 1);
    }
    if (engine_.input(ev,c) || import_.input(ev,c)) return action_;
    if (start_.input(ev) || skip_.input(ev)) return action_;
    if (ev.type == E::MouseDown && pressed_ < 0) surface_.input(ev);
    if (enter && pressed_ < 0 && !c.pointerDown) return Action::Start;
    return Action::None;
}

static void drawArt(const ElementContext& c, DrawList& dl, const Image& image, float alpha) {
    const Rect frame = filmBounds(c);
    ImageStyle style{.layer=ImageLayer::Overlay, .scale=ImageScale::Stretch, .opacity=alpha};
    dl.drawImage(image, frame, style);
    if (frame.y > 0) {
        style.source = {0, 0, float(image.width()), 1};
        dl.drawImage(image, {frame.x, 0, frame.w, frame.y}, style);
        style.source.y = float(image.height()-1);
        dl.drawImage(image, {frame.x, frame.bottom(), frame.w, frame.y}, style);
    }
}

void WelcomeScreen::drawSkip(const ElementContext& c, DrawList& dl) {
    skip_.frame = {c.vpW-78, c.vpH-46, 60, 27};
    skip_.config.label = ready() ? "Skip" : "Skip Intro";
    if (!ready()) skip_.frame = {c.vpW-106, c.vpH-48, 88, 28};
    skip_.draw(c, dl);
}

bool WelcomeScreen::drawFilm(const ElementContext& c, DrawList& dl) {
    if (c.reducedMotion && !ready() && !closing_) skipIntro();
    if (!begun_) {
        begun_ = true;
        if (!ready() && !closing_)
            film_ = std::make_unique<WelcomeFilm>(assets_ / "welcome", decode_);
    }
    if (elapsed_ >= filmEnd) {
        if (film_) {
            pearl_ = std::move(film_->pearl);
            film_.reset();
        }
        return false;
    }
    auto frame = film_ ? film_->frame(elapsed_) : Image{};
    if (!frame) {
        skipIntro();
        return false;
    }
    lastFrame_ = frame;
    drawArt(c, dl, frame, 1);
    if (showSkip_) drawSkip(c, dl);
    return true;
}

void WelcomeScreen::draw(const ElementContext& ctx, DrawList& dl, Renderer* renderer) {
    ElementContext c = ctx;
    c.showButtonFocusRings = focus_ != Focus::None;
    const float t = elapsed_;
    const float exit = smooth(0, .175f, exit_);
    if (exit >= 1) return;
    const float fit = ease(4.025f, 4.949f, t);
    const float prefix = ease(4.53f, 5.044f, t);
    const float open = ease(4.665f, 5.539f, t) +
        .01f*bell((t-5.49f)/.093f)*smooth(5.69f, 5.47f, t);
    const float glass = smooth(4.408f, 4.815f, t);
    const float blend = smooth(4.29f, 5.616f, t);
    const float s = scale_ = std::min({1.f, (c.vpW-32)/480, (c.vpH-62)/520});
    const float cx = c.vpW*.5f;
    const float cy = c.vpH*.5f + 18*smooth(4.29f,5.28f,t) + 4*bell((t-4.46f)/.162f) + 6*exit;
    const float hw = (178 + 62*open + 69*(1-smooth(4.425f,4.744f,t)))*s;
    const float hh = (46 + 214*open + 24*(1-smooth(4.39f,4.736f,t)))*s;
    card_ = {cx-hw, cy-hh, hw*2, hh*2};
    DrawList::ScopedOverlayGroup panel(dl, DrawList::OverlayLayer::Panel);
    const ScopedPopoverTransform dismiss(dl, {{},1,1-exit});
    const Rect window{0,0,c.vpW,c.vpH};
    if (blend < 1 && pearl_) drawArt(c, dl, pearl_, 1-blend);
    else pearl_ = {};
    if (blend > 0) {
        dl.uiOverlayRects.push_back(makeRectCmd(c, window, 0,
            c.darkMode ? Vec4::hex(0x071124,.28f*blend) : Vec4::hex(0xc9daed,.16f*blend)));
    }
    surface_.draw(c, dl, card_, [&] {
        if (glass > 0) {
            dl.beginOverlayGroup();
            drawSettingsGlassPanel(c, dl, card_, (43-11*open)*s);
            auto& surface = dl.glassOverlay.back();
            surface.fillColor = c.darkMode ? Vec4::hex(0x252932,.75f) : Vec4::hex(0xf9fcff,.79f);
            surface.shadowAlpha = c.darkMode ? .34f : .20f;
            surface.shadowOffsetY = 9*s;
            surface.shadowBlur = 30*s;
            surface.transparency = 1-glass;
            dl.beginOverlayGroup();
        }

        const float pt = 30*s;
        const float prefixW = renderer ? renderer->measureTextWidth("Welcome to ",pt,FontWeight::Semibold) : 158*s;
        const float nameW = 113*s;
        const float nameX = cx + .5f*prefixW*prefix;
        const float titleY = cy-214*s*open + 1.93f*bell((t-4.465f)/.161f);
        const Vec4 titleInk = c.darkMode ? Vec4::hex(0xf7fbff) : Vec4::hex(0x101c36);
        const float pre = smooth(4.798f, 5.136f, t);
        if (wordmark_) {
            // Four prefiltered sizes keep the same silhouette all the way into
            // the heading, including on renderers without mipmap sampling.
            const float w = filmBounds(c).h*(800.f/720)*(1-fit) + (nameW/.84f)*fit;
            const Rect source = w > 600 ? Rect{0,0,2400,600} : w > 300 ? Rect{0,600,1200,300} :
                                w > 150 ? Rect{1200,600,600,150} : Rect{1800,600,300,75};
            const auto ink = lerp4(Vec4::hex(0x121c37), titleInk, glass);
            float wordmarkY = titleY;
    #ifdef __APPLE__
            // Align the settled wordmark with the Core Text baseline.
            wordmarkY += 1.25f*s*fit;
    #endif
            dl.drawImage(wordmark_, {nameX-w*.5f, wordmarkY-w*.125f, w, w*.25f},
                         {.layer=ImageLayer::Overlay, .scale=ImageScale::Stretch, .tint=ink, .source=source});
            if (lastFrame_ && t < 4.16f) {
                const float fade = 1-smooth(filmEnd,4.16f,t);
                const ScopedPopoverTransform settle(dl, {{cx,cy},w/(filmBounds(c).h*(800.f/720)),fade});
                drawArt(c,dl,lastFrame_,1);
            } else lastFrame_ = {};
        } else {
            putTextCmd(c,dl,"Safarium",nameX,titleY,pt,FontWeight::Semibold,titleInk,1,2);
        }
        if (pre > 0) putTextCmd(c, dl, "Welcome to", nameX - nameW*.5f - 7*s - (1-pre)*8,
                                titleY + 4*(1-pre), pt, FontWeight::Semibold, opacity(titleInk,pre), 2, 2);
        if (t > 4.97f) {
            const ScopedPopoverTransform clip(dl, {{},1,1}, t < 5.54f ? card_.inset(8*s) : Rect{});
            drawChoices(c, dl, renderer);
        }
    });
    if (ready() || (showSkip_ && !closing_)) drawSkip(c, dl);
}

void WelcomeScreen::drawLayout(const ElementContext& c, DrawList& dl, int i, float alpha) {
    if (alpha <= 0) return;
    const ScopedPopoverTransform fade(dl, {{},1,alpha});
    const float s = scale_;
    const auto theme = themeFor(c);
    const bool selected = layout_ == i;
    const bool hover = c.windowActive && hit(c.mouse) == i;
    auto& box = layouts_[i];
    box = {card_.center().x+(-210+145*i)*s, card_.y+(141+6*(1-alpha))*s, 130*s, 78*s};
    auto fill = [&](float x, float y, float w, float h, float radius, Vec4 ink) {
        dl.uiOverlayRects.push_back(makeRectCmd(c, {box.x+x*s, box.y+y*s, w*s, h*s}, radius*s, ink));
    };
    const auto paper = c.darkMode ? Vec4::hex(0x353944) : Vec4::hex(0xf8fbff);
    const auto ink = opacity(theme.textPrimary,.23f);
    const auto image = preview() ? preview() : wallpapers_[1].preview;
    fill(0,0,130,78,8, paper);
    if (image) dl.drawImage(image, box, {.layer=ImageLayer::Overlay, .scale=ImageScale::Fill, .radius=8*s});
    fill(0,0,130,14,8,paper);
    fill(0,7,130,7,0,paper);
    if (i == 0) {
        fill(30,3,38,8,4,Vec4::hex(0x5a95fc,.49f));
        fill(71,3,25,8,4,opacity(ink,.5f));
        fill(99,3,26,8,4,opacity(ink,.5f));
    } else if (i == 1) {
        fill(42,3,55,8,4,opacity(ink,.45f));
        fill(0,14,130,11,0,opacity(paper,.86f));
        for (int j = 0; j < 3; ++j) fill(3+42*j,16,40,7,3.5f, j ? opacity(ink,.48f) : paper);
    } else {
        fill(56,3,58,8,4,opacity(ink,.45f));
        fill(0,6,32,72,7,paper);
        fill(25,6,7,72,0,paper);
        for (int row = 0; row < 4; ++row) {
            if (!row) fill(2,16,28,10,4,Vec4::hex(0x5a95fc,.45f));
            fill(5,19+12*row,4,4,2,ink);
            fill(11,20+12*row,15,2,1,ink);
        }
    }
    constexpr unsigned colors[] = {0xff6058,0xffbd44,0x28c840};
    for (int d=0; d<3; ++d) fill(5+6*d,5,4,4,2,Vec4::hex(colors[d]));
    if (hover) fill(0,0,130,78,8, Vec4::hex(0,pressed_==i ? .17f : .045f));
    const auto ring = selected ? theme.accentBlue : theme.separator;
    dl.uiOverlayRects.push_back(makeRectCmd(c,box.inset(selected ? -3*s : 0),selected ? 11*s : 8*s,
                                           {},ring,(selected ? 2.5f : .7f)*s));
    if (selected && focus_ == Focus::Layout && c.windowActive)
        dl.uiOverlayRects.push_back(makeRectCmd(c,box.inset(-6*s),14*s,{},opacity(ring,.5f),3*s));
    putTextCmd(c,dl,names[i],box.center().x,box.bottom()+18*s,13.5f*s,FontWeight::Medium,
               selected ? theme.accentBlue : theme.textPrimary,1,2);
}

void WelcomeScreen::drawChoices(const ElementContext& c, DrawList& dl, Renderer* renderer) {
    const auto theme = themeFor(c);
    const float s = scale_;
    auto rect = [&](float x,float y,float w,float h) -> Rect {
        return {card_.center().x+(x-240)*s, card_.y+y*s, w*s, h*s};
    };
    auto label = [&](const char* name, float y, float a) {
        putTextCmd(c,dl,name,card_.center().x-210*s,card_.y+(y+(1-a)*4)*s,15.5f*s,
                   FontWeight::Semibold,opacity(theme.textPrimary,a),0,2);
    };
    auto divider = [&](float y, float a) {
        dl.uiOverlayRects.push_back(makeRectCmd(c,rect(30,y,420,.8f),0,opacity(theme.separator,a)));
    };
    auto popup = [&](PopUpButton& button, float y, float a) {
        const ScopedPopoverTransform fade(dl, {{},1,a});
        button.frame = rect(282,y-15.5f+(1-a)*4,168,31);
        button.config.fontSize = 14*s;
        button.config.padX = 11*s;
        // Match the Website Settings controls and use the toolbar menu material.
        button.config.idleColor = c.darkMode ? Vec4::hex(0xffffff,.13f) : Vec4::hex(0,.065f);
        button.config.pressedColor = c.darkMode ? Vec4::hex(0xffffff,.21f) : Vec4::hex(0,.12f);
        auto appearance = c;
        if (button.isOpen()) {
            appearance.materialStyle = MaterialStyle::Vibrant;
            button.contextMenu.glassStyle = {};
            applyToolbarMenuStyle(appearance, button.contextMenu.glassStyle, OverlayMaterial::Menu);
        }
        button.draw(appearance,dl,renderer);
    };
    const float a = smooth(4.97f,5.31f,elapsed_);
    putTextCmd(c,dl,error_ ? "Couldn’t save settings. Try again or skip." :
                             "You can change these later in Settings.",
               card_.center().x,card_.y+(76+4*(1-a))*s,14.4f*s,FontWeight::Regular,
               opacity(error_ ? Vec4::hex(c.darkMode ? 0xff968d : 0xb22621) : theme.textSecondary,a),1,2);
    label("Tab layout",115,smooth(5.06f,5.395f,elapsed_));
    for (int i=0; i<3; ++i) drawLayout(c,dl,i,smooth(5.117f+.034f*i,5.451f+.034f*i,elapsed_));
    const float search = smooth(5.23f,5.583f,elapsed_);
    const float wallpaper = smooth(5.296f,5.647f,elapsed_);
    const float importing = smooth(5.33f,5.70f,elapsed_);
    label("Search engine",286,search);
    divider(316,search);
    label("Start Page",350,wallpaper);
    for (int i=0; i<4; ++i) {
        auto& box = swatches_[i];
        box = rect(247+54*i,329.5f+(1-wallpaper)*4,41,41);
        if (i && !wallpapers_[i].preview) continue;
        if (i) dl.drawImage(wallpapers_[i].preview,box,{.layer=ImageLayer::Overlay,.scale=ImageScale::Fill,
                                                       .opacity=wallpaper,.radius=10*s});
        else dl.uiOverlayRects.push_back(makeRectCmd(c,box,10*s,
            Vec4::hex(c.darkMode ? 0x333439 : 0xdfe1e6,wallpaper),opacity(theme.separator,wallpaper),.75f));
        if (box.contains(c.mouse) && c.windowActive)
            dl.uiOverlayRects.push_back(makeRectCmd(c,box,10*s,Vec4::hex(0,pressed_==i+3 ? .18f : .065f)));
        if (paper_ == i) {
            dl.uiOverlayRects.push_back(makeRectCmd(c,box.inset(-3*s),13*s,{},opacity(theme.accentBlue,wallpaper),2.5f*s));
            if (focus_ == Focus::Wallpaper && c.windowActive)
                dl.uiOverlayRects.push_back(makeRectCmd(c,box.inset(-6*s),16*s,{},opacity(theme.accentBlue,.5f),3*s));
        }
    }
    divider(383,importing);
    label("Import from Browser",412,importing);
    const float start = smooth(5.37f,readyTime,elapsed_);
    start_.frame = rect(30,449+(1-start)*6,420,43);
    start_.config.fontSize = 16*s;
    {
        const ScopedPopoverTransform fade(dl, {{},1,start});
        start_.draw(c,dl);
    }
    if (!engine_.isOpen()) popup(engine_,286,search);
    popup(import_,412,importing);
    if (engine_.isOpen()) popup(engine_,286,search);
}

} // namespace safarium
