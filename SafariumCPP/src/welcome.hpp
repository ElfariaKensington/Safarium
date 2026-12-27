#pragma once
#include "glass_dialog.hpp"
#include "browser_settings.hpp"
#include "elements.hpp"
#include "welcome_film.hpp"

namespace safarium {

struct WelcomeWallpaper {
    int index = -1;  // Index in the browser wallpaper manifest. -1 is plain.
    lg::Image preview;
};

class WelcomeScreen {
public:
    enum class Action { None, Start, Skip, ImportBrowser, ImportFile };
    using Wallpapers = std::array<WelcomeWallpaper, 4>;
    WelcomeScreen(bool play, std::filesystem::path assets, Wallpapers wallpapers, DecodeJPEG decode);
    WelcomeScreen(const WelcomeScreen&) = delete;
    WelcomeScreen& operator=(const WelcomeScreen&) = delete;

    bool tick(float dt, bool reducedMotion);
    bool animating() const;
    bool closing() const { return closing_; }
    float pageOpacity() const;
    bool ready() const { return elapsed_ >= readyTime && !closing_; }
    void close(bool reducedMotion);
    void saveFailed() { error_ = true; }
    std::function<std::vector<std::string>()> discoverBrowsers;
    std::string importSource;
    void importFinished(bool success);
    void apply(BrowserSettingsData& settings) const;
    lg::Image preview() const { return wallpapers_[paper_].preview; }
    Action input(const lg::InputEvent& event, const lg::ElementContext& ctx);
    bool drawFilm(const lg::ElementContext& ctx, lg::DrawList& out);
    void draw(const lg::ElementContext& ctx, lg::DrawList& out, lg::Renderer* renderer);

private:
    GlassDialog surface_;
    static constexpr float readyTime = 5.762f;
    enum class Focus { None, Layout, Engine, Wallpaper, Import, Start, Skip };
    void focus(Focus group);
    void skipIntro();
    void drawSkip(const lg::ElementContext& ctx, lg::DrawList& out);
    void drawChoices(const lg::ElementContext& ctx, lg::DrawList& out, lg::Renderer* renderer);
    void drawLayout(const lg::ElementContext& ctx, lg::DrawList& out, int i, float alpha);
    int hit(lg::Vec2 pointer) const;
    std::filesystem::path assets_;
    Wallpapers wallpapers_;
    DecodeJPEG decode_;
    std::unique_ptr<WelcomeFilm> film_;
    lg::Image wordmark_, pearl_, lastFrame_, google_;
    lg::PopUpButton engine_, import_;
    lg::GlassButton start_, skip_;
    std::array<lg::Rect, 3> layouts_{};
    std::array<lg::Rect, 4> swatches_{};
    lg::Rect card_{};
    float scale_ = 1, elapsed_ = 0, exit_ = 0;
    bool begun_ = false, closing_ = false, error_ = false, showSkip_ = false;
    int layout_ = 0, paper_ = 0, pressed_ = -1;
    Focus focus_ = Focus::None;
    Action action_ = Action::None;
};

} // namespace safarium
