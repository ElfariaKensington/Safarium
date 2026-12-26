#include "safarium_app.hpp"
#include "described_extension_installation.hpp"
#include <algorithm>
#include <array>
#include <cctype>

namespace safarium {
using namespace lg;
namespace {
struct Category {
    const char* title;
    const char* subtitle1;
    const char* subtitle2;
    const char* detailSubtitle1;
    const char* detailSubtitle2;
    const char* symbol;
    float iconSize;
    Vec4 color;
    std::vector<std::string> prompts;
};
const std::array<Category,4> categories{{
    {"Boost Productivity","Streamline the way you read,","research, and reference.",
     "Streamline the way you read, research,","and reference.","sf:gearshape.fill",24.f,Vec4::rgba(.02,.49,.99,1),
        {"Highlight this word:","Create a citation for the current webpage and copy it to my clipboard",
         "Close duplicate tabs pointing to the same URL when I click the extension","Display a reading time estimate as a badge on the extension"}},
    {"Improve Focus","Stay on task and minimize","distractions.",
     "Stay on task and minimize distractions.","","sf:clock.fill",23.f,Vec4::rgba(.93,.51,.06,1),
        {"Create a 3 minute focus timer for the page","Set the minimum font size to 14pt","Make the web page grayscale"}},
    {"Get Creative","Express yourself with playful","twists and creative touches.",
     "Express yourself with playful twists","and creative touches.","sf:fireworks",24.f,Vec4::rgba(.14,.74,.30,1),
        {"Turn the page into pirate speak","Style webpages like fun 90s websites with bold colors and type",
         "Show a colorful and explosive firework every time I click","Every time I open a new tab, draw me a different flower"}},
    {"Design & Develop","Inspect, measure, and adjust","without missing a beat.",
     "Inspect, measure, and adjust without","missing a beat.","sf:hammer.fill",22.f,Vec4::rgba(.36,.33,.90,1),
        {"Highlight and show the dimensions of webpage elements when I click on them","Show the fonts used in a webpage element when I click on it",
         "Show the Open Graph metadata for the webpage in a popup","Enter design mode for a website so that I can edit the contents"}}
}};
std::vector<std::string> wrap(Renderer& renderer,std::string value,float width,float size) {
    std::vector<std::string> lines;
    while(!value.empty()) {
        size_t n=value.size();
        while(renderer.measureTextWidth(value.substr(0,n),size,FontWeight::Regular)>width) {
            auto space=value.rfind(' ',n-1);
            if(space==std::string::npos||space==0)break;
            n=space;
        }
        lines.push_back(value.substr(0,n));
        value.erase(0,std::min(value.size(),n+(n<value.size()&&value[n]==' ')));
    }
    return lines;
}
bool nonempty(const std::string& text){return text.find_first_not_of(" \t\r\n")!=std::string::npos;}
// Exact DescribeExtensionView.swift light-mode palette & focus rings.
constexpr float kDescribeFocusHaloW = 3.0f;
inline Vec4 describeFocusHaloColor() { return Vec4::rgba(0.35f, 0.64f, 0.98f, 0.55f); }
inline Vec4 describeFocusBorderColor() { return Vec4::rgba(0.24f, 0.55f, 0.96f, 0.58f); }
inline Vec4 describeCaretColor() { return Vec4::rgba(0.00f, 0.48f, 1.00f, 1.00f); }
void styleDescribePillField(TextArea& field, float cornerRadius, float padY, float hoverAmt, float ringAmt, float dimAmt) {
    field.overlay = true;
    field.config.wrap = true;
    field.config.useGlassSurface = false;
    field.config.cornerRadius = cornerRadius;
    field.config.fontSize = 13.5f;
    field.config.lineHeight = 18.f;
    field.config.padX = 15.f;
    field.config.padY = padY;
    const float fillAlpha = lerpf(lerpf(0.045f, 0.055f, clampf(hoverAmt, 0.f, 1.f)),
                                  0.035f, clampf(ringAmt, 0.f, 1.f));
    field.config.fillColor = Vec4::rgba(0.f, 0.f, 0.f, fillAlpha);
    Vec4 border = describeFocusBorderColor();
    border.w *= clampf(ringAmt, 0.f, 1.f);
    field.config.borderColor = border;
    field.config.borderWidth = ringAmt > 0.005f ? 0.9f : 0.f;
    field.config.focusBorderColor = border;
    field.config.focusBorderWidth = ringAmt > 0.005f ? 0.9f : 0.f;
    field.config.focusHaloWidth = 0.f;
    field.config.focusHaloColor = describeFocusHaloColor();
    field.config.caretColor = describeCaretColor();
    field.config.showFocusRing = false;
    field.config.textColor = lerp4(Vec4::rgba(0.11f, 0.11f, 0.11f, 1.f),
                                   Vec4::rgba(0.36f, 0.36f, 0.36f, 1.f), clampf(dimAmt, 0.f, 1.f));
    field.config.placeholderColor = Vec4::rgba(0.50f, 0.50f, 0.50f, 1.f);
}
const Image& describedOrangeBadgeImage() {
    static Image badge;
    if (badge) return badge;
    constexpr int kPx = 64;
    constexpr float kR = 16.f;
    std::vector<uint8_t> rgba(size_t(kPx) * size_t(kPx) * 4u, 0);
    const Vec4 top = Vec4::rgba(1.00f, 0.62f, 0.20f, 1.f);
    const Vec4 bot = Vec4::rgba(0.95f, 0.52f, 0.14f, 1.f);
    for (int y = 0; y < kPx; ++y) {
        const Vec4 col = lerp4(top, bot, float(y) / float(kPx - 1));
        for (int x = 0; x < kPx; ++x) {
            const float dx = std::max(0.f, std::fabs(float(x) + 0.5f - kPx * 0.5f) - (kPx * 0.5f - kR));
            const float dy = std::max(0.f, std::fabs(float(y) + 0.5f - kPx * 0.5f) - (kPx * 0.5f - kR));
            const float d = std::sqrt(dx * dx + dy * dy) - kR;
            const float a = clampf(0.5f - d, 0.f, 1.f);
            const size_t i = (size_t(y) * size_t(kPx) + size_t(x)) * 4u;
            rgba[i + 0] = uint8_t(std::clamp(col.x * a * 255.f + 0.5f, 0.f, 255.f));
            rgba[i + 1] = uint8_t(std::clamp(col.y * a * 255.f + 0.5f, 0.f, 255.f));
            rgba[i + 2] = uint8_t(std::clamp(col.z * a * 255.f + 0.5f, 0.f, 255.f));
            rgba[i + 3] = uint8_t(std::clamp(a * 255.f + 0.5f, 0.f, 255.f));
        }
    }
    badge = Image::fromPixels(kPx, kPx, rgba, PixelFormat::PremultipliedRGBA8);
    return badge;
}
bool stepDescribeEase(float& value, float target, float duration, float dt, bool reduced) {
    if (reduced || duration <= 0.f || std::fabs(value - target) <= 0.001f) {
        const bool moved = value != target;
        value = target;
        return moved;
    }
    const float k = 1.f - std::exp(-std::max(0.f, dt) / (duration * 0.32f));
    value += (target - value) * k;
    if (std::fabs(value - target) <= 0.001f) value = target;
    return true;
}
}

void SafariumApp::openDescribePanel() {
    if(privateMode_||privateLocked_||!WebEngine::shared().isAvailable())return;
    if(auxiliaryWindow_==AuxiliaryWindow::Settings&&profile_->activeBrowserWindow&&profile_->activeBrowserWindow!=this) {
        auto* browser=profile_->activeBrowserWindow;
        browser->activateWindow();
        browser->openDescribePanel();
        return;
    }
    if(describedInstallResult_)return;
    if(describedPreview_) {
        openDescribedDraft(describedPreview_->draft,describedPreview_->installedID.value_or(""),true);
        return;
    }
    dismissPopovers();
    describeCategory_=-1;describeTransitionCategory_=-1;describeDetailTarget_=-1;
    describeScreenAnim_.snap(0.f);
    describeDetailScroll_.scrollTo({});
    describeHomeHover_={};describePillRing_={};describePillDim_={};describePillHover_={};describePillHeight_={};
    describeHomeFocus_=0.f;describeNextReady_=0.f;describeBackHover_=0.f;describeBuildAnim_=0.f;
    describeSubmitted_=false;describeError_.clear();describeExamples_.clear();
    describePrompt_.setValue("");
    describePrompt_.blur();
    for(auto& f:describeExampleFields_){f.setValue("");f.blur();}
    styleDescribePillField(describePrompt_, -1.f, 8.5f, 0.f, 0.f, 0.f);
    describePrompt_.placeholder="Describe something else…";
    describeSheet_.size={382,590};
    describeSheet_.drawGlassBacking=false;
    describeSheet_.verticalAlignment=0.50f;
    describeSheet_.style.cornerRadius=24.f;
    describeSheet_.style.fillColor=Vec4::rgba(0.985f,0.985f,0.985f,1.f);
    describeSheet_.style.shadowAlpha=.18f;
    describeSheet_.style.shadowBlur=22.f;
    describeSheet_.style.shadowOffsetY=8.f;
    describeSheet_.dismissOnOutsideClick=false;
    describeSheet_.open();
}

void SafariumApp::beginDescribedGeneration(std::string instruction,bool edit) {
    if(privateMode_||describedGeneration_||!nonempty(instruction))return;
    if(instruction.size()>6000){describeError_="Shorten your description to under 6,000 bytes and try again.";return;}
    std::optional<std::string> host;
    std::optional<DescribedExtension> prior;
    if(edit&&describedEditorDraft_){
        prior=describedEditorDraft_->plan;
        if(!prior->sites.empty()&&prior->sites.front()!="*")host=prior->sites.front();
    }else if(bar_.selected>=0&&bar_.selected<int(bar_.tabs.size()))host=DescribedExtension::host(bar_.tabs[bar_.selected].address);
    describedGeneratingEdit_=edit;
    describeError_.clear();
    describedResult_=std::make_shared<AIGenerationResult>();
    std::weak_ptr<AIGenerationResult> weak=describedResult_;
    // The provider receives only the requested description and the prior draft,
    // never page contents, login data or browser history.
    std::string instructions(describedExtensionInstructions());
    instructions+="\nCreate only benign browser customization packages. Do not collect credentials, transmit browsing data, bypass access controls, or automate attacks.";
    std::weak_ptr<BrowserProfile> weakProfile=profile_;
    describedGeneration_=AICompletion::start(profile_->aiProviders,AIFeature::DescribedExtension,
        describedExtensionInput(std::move(instruction),host,prior),std::move(instructions),
        [weak,weakProfile](std::string answer,std::string error){
            if(auto result=weak.lock()){result->result=std::move(answer);result->error=std::move(error);result->done=true;}
            if(auto p=weakProfile.lock()){
                for(auto* w:p->browserWindows) if(w) w->wakeDisplay();
                if(auto sw=p->settingsWindow.lock()) sw->wakeDisplay();
            }
        });
}

void SafariumApp::tickDescribedGeneration() {
    if(describedResult_&&describedResult_->done) {
        auto result=std::exchange(describedResult_,{});
        describedGeneration_.reset();
        if(!result->error.empty()){describeError_=std::move(result->error);return;}
        std::optional<std::string> host;
        if(describedGeneratingEdit_&&describedEditorDraft_&&!describedEditorDraft_->plan.sites.empty()){
            auto site=describedEditorDraft_->plan.sites.front();if(site!="*")host=site;
        }else if(bar_.selected>=0&&bar_.selected<int(bar_.tabs.size()))host=DescribedExtension::host(bar_.tabs[bar_.selected].address);
        auto plan=DescribedExtension::parse(result->result,host,&describeError_);
        if(!plan)return;
        // Generated code stays a draft until the user explicitly saves it.
        DescribedExtensionDraft draft(std::move(*plan),describedGeneratingEdit_&&describedEditorDraft_?&*describedEditorDraft_:nullptr);
        auto installed=describedGeneratingEdit_&&!describedEditorID_.empty()?std::optional<std::string>(describedEditorID_):std::nullopt;
        SafariumApp* previewTarget = this;
        if (auxiliaryWindow_ != AuxiliaryWindow::None && profile_) {
            if (profile_->activeBrowserWindow && profile_->activeBrowserWindow->auxiliaryWindow_ == AuxiliaryWindow::None)
                previewTarget = profile_->activeBrowserWindow;
            else {
                for (auto* w : profile_->browserWindows) {
                    if (w && !w->privateMode_ && w->auxiliaryWindow_ == AuxiliaryWindow::None) { previewTarget = w; break; }
                }
            }
        }
        previewTarget->previewDescribed(std::move(draft),std::move(installed));
        if (previewTarget != this) previewTarget->activateWindow();
        describeSheet_.dismiss();describedEditorSheet_.dismiss();
        describePrompt_.blur();describedChange_.blur();describedSiteControls_.clear();
    }
    if(describedInstallResult_&&describedInstallResult_->done){
        auto result=std::exchange(describedInstallResult_,{});
        if(!result->error.empty()){describedInstallError_=std::move(result->error);return;}
        describedPreview_.reset();
        resizeWebTabs();
        refreshExtensionButtons();
        for(int i=0;i<int(bar_.extensions.buttons.size());++i) {
            auto* item=toolbarExtensionForSlot(i);
            if(item&&item->id==result->result&&item->enabled){setExtensionPopoverIdx(i);break;}
        }
    }
    if(describedEditorSaveResult_&&describedEditorSaveResult_->done){
        auto result=std::exchange(describedEditorSaveResult_,{});
        const bool wasDeleting=std::exchange(describedEditorDeleting_,false);
        if(!result->error.empty()){
            describeError_=std::move(result->error);
            return;
        }
        if(wasDeleting&&describedPreview_&&describedPreview_->installedID==describedEditorID_){
            describedPreview_.reset();
            resizeWebTabs();
        }
        describedEditorSheet_.dismiss();
        describedChange_.blur();
        describedNameFocused_=false;
        describedSiteControls_.clear();
        refreshExtensionButtons();
    }
}

void SafariumApp::previewDescribed(DescribedExtensionDraft draft,std::optional<std::string> installed) {
    describedPreview_=DescribedPreview{std::move(draft),std::move(installed)};
    describedInstallError_.clear();resizeWebTabs();
}
void SafariumApp::saveDescribedPreview() {
    if(privateMode_||!describedPreview_||describedInstallResult_)return;
    const auto preview=*describedPreview_;
    describedInstallError_.clear();
    describedInstallResult_=std::make_shared<AIGenerationResult>();
    auto result=describedInstallResult_;
    auto registry=std::shared_ptr<ExtensionRegistryStore>(profile_,&profile_->extensions);
    std::weak_ptr<BrowserProfile> weak=profile_;
    DescribedExtensionInstallation::install(preview.draft,preview.installedID,std::move(registry),
        [result,weak](bool ok,std::string value){
            if(auto profile=weak.lock();ok&&profile)++profile->extensionsRevision;
            if(ok)result->result=std::move(value);else result->error=std::move(value);
            result->done=true;
        });
}

Rect SafariumApp::describedBannerBounds() const {
    const auto cb = contentBounds();
    return {cb.x, chromeBottom(), cb.w, describedPreview_ && !webFullscreen_ ? 58.f : 0.f};
}
bool SafariumApp::describedBannerInput(const InputEvent& e) {
    if(!describedPreview_) { describeBannerPress_ = 0; return false; }
    if(e.type==InputEvent::Cancel||e.type==InputEvent::FocusLost) { describeBannerPress_ = 0; return false; }
    Vec2 point{e.x,e.y};
    if(e.type==InputEvent::MouseDown) {
        describeBannerPress_ = 0;
        if(!describedBannerBounds().contains(point)) return false;
        if(describedInstallResult_) return true;
        if(describedBannerSave_.contains(point)) describeBannerPress_ = 1;
        else if(describedBannerEdit_.contains(point)||point.x<describedBannerEdit_.x) describeBannerPress_ = 2;
        return true;
    }
    if(e.type==InputEvent::MouseUp && describeBannerPress_ != 0) {
        int pressed = std::exchange(describeBannerPress_, 0);
        if(!describedInstallResult_ && describedBannerBounds().contains(point)) {
            if(pressed == 1 && describedBannerSave_.contains(point)) saveDescribedPreview();
            else if(pressed == 2 && (describedBannerEdit_.contains(point)||point.x<describedBannerEdit_.x))
                openDescribedDraft(describedPreview_->draft,describedPreview_->installedID.value_or(""),true);
        }
        return true;
    }
    if(e.type==InputEvent::MouseMove && describeBannerPress_ != 0) return true;
    return false;
}
void SafariumApp::drawDescribedBanner(const ElementContext& c,DrawList& out,const ThemeColors& tc) {
    if(!describedPreview_)return;
    auto r=describedBannerBounds();if(r.h==0)return;
    const auto& draft=describedPreview_->draft;
    out.uiMainRects.push_back(makeRectCmd(c,r,0,c.darkMode?Vec4::hex(0x1e1e1e):Vec4::hex(0xffffff)));
    out.uiMainRects.push_back(makeRectCmd(c,{r.x,r.bottom()-.5f,r.w,.5f},0,
                                          c.darkMode?Vec4::rgba(1,1,1,.10f):Vec4::rgba(0,0,0,.08f)));
    Rect badge{r.x+14,r.center().y-16,32,32};
    std::string description = draft.plan.name + " " + draft.plan.summary;
    for (char& ch : description) ch = char(std::tolower(static_cast<unsigned char>(ch)));
    auto mentions = [&](std::initializer_list<const char*> words) {
        return std::any_of(words.begin(), words.end(), [&](auto word) { return description.find(word) != std::string::npos; });
    };
    const bool media = mentions({"play", "media", "audio", "video", "music"});
    const auto icon = media ? "sf:play.fill" : mentions({"color", "background", "theme", "dark", "red", "style"})
        ? "sf:paintbrush.fill" : "sf:puzzlepiece.extension.fill";
    // Drop shadow + exact Swift vertical orange gradient badge + crisp white border.
    out.uiMainRects.push_back(makeRectCmd(c, badge, 8, {}, {}, 0.f, Vec4::rgba(.95f,.52f,.14f,.22f), 2.f, 1.f));
    ImageStyle badgeSt;
    badgeSt.layer = ImageLayer::Main;
    badgeSt.scale = ImageScale::Stretch;
    out.drawImage(describedOrangeBadgeImage(), badge, badgeSt);
    out.uiMainRects.push_back(makeRectCmd(c, badge, 8, {}, Vec4::rgba(1,1,1,c.darkMode?.16f:.28f), .5f));
    putTextCmd(c,out,icon,badge.center().x + (media ? 1.f : 0.f),badge.center().y,15,FontWeight::Semibold,Vec4::hex(0xffffff),1);
    const std::string saveLabel = describedInstallResult_ ? "Saving…" : "Save";
    const float saveW = std::ceil(std::max(64.f, (rendererRef_ ? rendererRef_->measureTextWidth(saveLabel, 13.f, FontWeight::Medium) : 40.f) + 32.f));
    const float editW = std::ceil(std::max(56.f, (rendererRef_ ? rendererRef_->measureTextWidth("Edit", 13.f, FontWeight::Medium) : 28.f) + 32.f));
    describedBannerSave_={r.right()-12.f-saveW,r.center().y-14.f,saveW,28.f};
    describedBannerEdit_={describedBannerSave_.x-8.f-editW,r.center().y-14.f,editW,28.f};
    const float x = badge.right() + 12;
    const float width = describedBannerEdit_.x - 14 - x;
    if (width > 16) {
        const float titleWidth = std::min(width - 14, rendererRef_->measureTextWidth(draft.plan.name, 13.5f, FontWeight::Semibold));
        putTextCmd(c,out,draft.plan.name,x,r.y+20,13.5f,FontWeight::Semibold,tc.textPrimary,0,1,{x,r.y,titleWidth,r.h});
        const Rect title{x,r.y+11,titleWidth+14,18};
        putTextCmd(c,out,"sf:chevron.right",x+titleWidth+9,r.y+20.5f,10.5f,FontWeight::Semibold,
                   (!describedInstallResult_ && title.contains(c.mouse)) ? tc.textPrimary : tc.textSecondary,1,1);
        auto subtitle = draft.plan.summary;
        const auto first = subtitle.find_first_not_of(" \t\r\n");
        if (first != std::string::npos) {
            subtitle = subtitle.substr(first, subtitle.find_last_not_of(" \t\r\n") - first + 1);
        } else if (draft.allowedSites.empty()) {
            subtitle = "Website access is off. Click Edit to adjust access.";
        } else {
            subtitle = "Applies on ";
            for (const auto& site : draft.allowedSites) {
                if (site != *draft.allowedSites.begin()) subtitle += ", ";
                subtitle += DescribedExtension::displayLabel(site);
            }
            subtitle += ".";
        }
        putTextCmd(c,out,describedInstallError_.empty()?subtitle:describedInstallError_,x,r.y+37,11.5f,
                   FontWeight::Regular,describedInstallError_.empty()?tc.textSecondary:Vec4::hex(0xff3b30),0,1,{x,r.y,width,r.h});
    }
    auto drawBannerBtn = [&](Rect br, const std::string& label, bool prominent, bool pressed) {
        const bool disabled = describedInstallResult_ != nullptr;
        const bool hov = !disabled && br.contains(c.mouse);
        const bool act = !disabled && pressed && hov;
        const Rect scaled = act ? br.inset(br.w * 0.01f, br.h * 0.01f) : br;
        const float alphaMul = disabled ? 0.55f : 1.f;
        Vec4 bg{};
        Vec4 bdr{};
        float stroke = 0.f;
        if (prominent) {
            bg = Vec4::rgba(0.16f, 0.49f, 0.98f, (hov ? 0.90f : 1.f) * alphaMul);
            if (act) { bg.x *= 0.92f; bg.y *= 0.92f; bg.z *= 0.92f; }
        } else {
            bg = c.darkMode ? Vec4::rgba(1.f, 1.f, 1.f, (hov ? 0.18f : 0.13f) * alphaMul)
                            : Vec4::rgba(0.f, 0.f, 0.f, (hov ? 0.10f : 0.068f) * alphaMul);
            if (act) bg.w += 0.04f * alphaMul;
            bdr = c.darkMode ? Vec4::rgba(1.f, 1.f, 1.f, 0.08f * alphaMul)
                             : Vec4::rgba(0.f, 0.f, 0.f, 0.04f * alphaMul);
            stroke = 0.5f;
        }
        out.uiMainRects.push_back(makeRectCmd(c, scaled, scaled.h * 0.5f, bg, bdr, stroke));
        Vec4 fg = prominent ? Vec4::hex(0xffffff) : tc.textPrimary;
        fg.w *= alphaMul;
        putTextCmd(c, out, label, scaled.center().x, scaled.center().y, 13.f, FontWeight::Medium, fg, 1, 1);
    };
    drawBannerBtn(describedBannerEdit_, "Edit", false, describeBannerPress_ == 2);
    drawBannerBtn(describedBannerSave_, saveLabel, true, describeBannerPress_ == 1);
}
bool SafariumApp::describePanelInput(const InputEvent& e) {
    if(!describeSheet_.isOpen())return false;
    Vec2 point{e.x,e.y};
    auto blurAll=[&] {
        describePrompt_.blur();
        for(auto& f:describeExampleFields_) f.blur();
    };
    auto activeDetailTarget=[&]() -> int {
        if(describeCategory_<0||describeSubmitted_) return -1;
        for(size_t i=0;i<describeExamples_.size()&&i<describeExampleFields_.size();++i)
            if(describeExampleFields_[i].state().focused) return int(i);
        if(describePrompt_.state().focused) return 4;
        return describeDetailTarget_;
    };
    auto activePromptValue=[&]() -> std::string {
        if(describeSubmitted_) return describePrompt_.value();
        if(describeCategory_>=0) {
            const int tgt=activeDetailTarget();
            if(tgt>=0&&tgt<int(describeExamples_.size())&&tgt<int(describeExampleFields_.size()))
                return describeExampleFields_[size_t(tgt)].value();
            if(tgt==4) return describePrompt_.value();
            return {};
        }
        return describePrompt_.value();
    };
    auto submitActive=[&]() -> bool {
        const std::string val=activePromptValue();
        if(describedGeneration_||!nonempty(val)) return false;
        describePrompt_.setValue(val);
        blurAll();
        describeSubmitted_=true;
        beginDescribedGeneration(val,false);
        return true;
    };
    auto cancel=[&] {
        if(describedGeneration_)describedGeneration_->cancel();
        describedGeneration_.reset();describedResult_.reset();blurAll();
        describeDetailTarget_=-1;
        describeSheet_.dismiss();
    };
    if(e.type==InputEvent::KeyDown&&e.keyCode==KeyCode::Escape){cancel();return true;}
    if(e.type==InputEvent::KeyDown&&e.keyCode==KeyCode::Return&&!e.shift&&submitActive()) return true;
    if(e.type==InputEvent::Cancel||e.type==InputEvent::FocusLost) {
        describePanelPressKind_ = 0; describePanelPressIndex_ = -1;
        describeCancelBtn_.input(e);
        describeNextBtn_.input(e);
    }
    if(e.type==InputEvent::MouseMove) {
        describeCancelBtn_.input(e);
        describeNextBtn_.input(e);
    }
    if(e.type==InputEvent::MouseDown) {
        describePanelPressKind_ = 0; describePanelPressIndex_ = -1;
        if(describeCancel_.contains(point)){ describeCancelBtn_.input(e); describePanelPressKind_ = 1; return true; }
        if(describedGeneration_)return true;
        if(describeSettingsButton_.contains(point)){ describePanelPressKind_ = 2; return true; }
        if(describeBack_.w>0&&describeBack_.contains(point)){ describePanelPressKind_ = 3; return true; }
        if(!describeSubmitted_&&describeCategory_<0)for(size_t i=0;i<categories.size();++i)
            if(describeCategoryRects_[i].contains(point)){ describePanelPressKind_ = 4; describePanelPressIndex_ = int(i); return true; }
        if(describeNext_.contains(point)&&nonempty(activePromptValue())){ describeNextBtn_.input(e); describePanelPressKind_ = 6; return true; }
        if(!describeSubmitted_&&describeCategory_>=0) {
            const bool inDetailViewport = describeDetailScroll_.frame.w <= 0.f || describeDetailScroll_.frame.contains(point);
            if(inDetailViewport) {
                for(size_t i=0;i<describeExamples_.size()&&i<describeExampleFields_.size();++i) {
                    if(describeExampleRects_[i].contains(point)) {
                        // Exact DescribeExtensionView.swift: clicking a suggestion pill focuses it
                        // for inline editing (e.g. "Highlight this word: |") and clears customPrompt.
                        describeDetailTarget_=int(i);
                        describePrompt_.setValue("");
                        describePrompt_.blur();
                        for(size_t j=0;j<describeExampleFields_.size();++j)
                            if(j!=i) describeExampleFields_[j].blur();
                        describeExampleFields_[i].input(e,time_);
                        describeExamples_[i]=describeExampleFields_[i].value();
                        return true;
                    }
                }
                if(describePrompt_.frame.inset(-2.5f).contains(point)) {
                    describeDetailTarget_=4;
                    for(auto& f:describeExampleFields_) f.blur();
                    describePrompt_.input(e,time_);
                    return true;
                }
            }
        }
    }
    if(e.type==InputEvent::MouseUp && describePanelPressKind_ != 0) {
        describeCancelBtn_.input(e);
        describeNextBtn_.input(e);
        int kind = std::exchange(describePanelPressKind_, 0);
        int idx = std::exchange(describePanelPressIndex_, -1);
        if(kind == 1 && describeCancel_.contains(point)){ cancel(); return true; }
        if(describedGeneration_) return true;
        if(kind == 2 && describeSettingsButton_.contains(point)) {
            if (!profile_->nativeLifecycle) cancel();
            setSettingsTab(10); setSettingsSheetOpen(true); return true;
        }
        if(kind == 3 && describeBack_.w>0 && describeBack_.contains(point)) {
            describeError_.clear();
            if(describeSubmitted_) describeSubmitted_=false;
            else {
                describeTransitionCategory_=describeCategory_;
                describeCategory_=-1;
                describeDetailTarget_=-1;
                describePrompt_.setValue("");
                blurAll();
                if(prefersReducedMotion()) {
                    describeScreenAnim_.snap(0.f);
                    describeTransitionCategory_=-1;
                } else {
                    describeScreenAnim_.target=0.f;
                }
            }
            return true;
        }
        if(kind == 4 && !describeSubmitted_ && describeCategory_<0 && idx>=0 && idx<int(categories.size()) &&
           describeCategoryRects_[idx].contains(point)) {
            describeCategory_=idx;
            describeTransitionCategory_=idx;
            describeDetailTarget_=-1;
            describeExamples_=categories[idx].prompts;
            describePrompt_.setValue("");
            describeDetailScroll_.scrollTo({});
            describePillRing_={};describePillDim_={};describePillHover_={};describePillHeight_={};
            blurAll();
            for(size_t i=0;i<describeExampleFields_.size();++i) {
                describeExampleFields_[i].setValue(i<describeExamples_.size()?describeExamples_[i]:"");
                styleDescribePillField(describeExampleFields_[i], 17.5f, 7.5f, 0.f, 0.f, 0.f);
            }
            if(prefersReducedMotion()) describeScreenAnim_.snap(1.f);
            else describeScreenAnim_.target=1.f;
            return true;
        }
        if(kind == 6 && describeNext_.contains(point)) {
            submitActive();
            return true;
        }
        return true;
    }
    if(!describedGeneration_) {
        if(!describeSubmitted_&&describeCategory_>=0) {
            if(e.type==InputEvent::Scroll && describeDetailScroll_.input(e)) return true;
            bool handled=false;
            for(size_t i=0;i<describeExamples_.size()&&i<describeExampleFields_.size();++i) {
                if(describeExampleFields_[i].state().focused||describeExampleFields_[i].state().pressed) {
                    describeExampleFields_[i].input(e,time_);
                    describeExamples_[i]=describeExampleFields_[i].value();
                    if(describeExampleFields_[i].state().focused) {
                        describeDetailTarget_=int(i);
                        if(!describePrompt_.value().empty()) describePrompt_.setValue("");
                    }
                    handled=true;
                }
            }
            if(!handled) {
                if(describeDetailScroll_.input(e)) return true;
                describePrompt_.input(e,time_);
                if(describePrompt_.state().focused) describeDetailTarget_=4;
            }
        } else {
            describePrompt_.input(e,time_);
        }
    }
    return describeSheet_.input(e);
}

void SafariumApp::tickDescribePanel(float dt) {
    if (!describeSheet_.isRendered()) return;
    if (!describeSubmitted_ && describeCategory_ >= 0) describeDetailScroll_.tick(dt);
    const bool reduced = prefersReducedMotion();
    const float screenTarget = describeCategory_ >= 0 ? 1.f : 0.f;
    if (reduced) {
        describeScreenAnim_.snap(screenTarget);
    } else {
        describeScreenAnim_.target = screenTarget;
        describeScreenAnim_.step(dt);
        if (std::fabs(describeScreenAnim_.value - screenTarget) < 0.001f &&
            std::fabs(describeScreenAnim_.velocity) < 0.002f) {
            describeScreenAnim_.snap(screenTarget);
        }
    }
    if (describeCategory_ < 0 && !describeScreenAnim_.moving()) {
        describeTransitionCategory_ = -1;
    }

    int activeTarget = describeDetailTarget_;
    if (describeCategory_ >= 0 && !describeSubmitted_) {
        for (size_t i = 0; i < describeExamples_.size() && i < describeExampleFields_.size(); ++i)
            if (describeExampleFields_[i].state().focused) activeTarget = int(i);
        if (describePrompt_.state().focused) activeTarget = 4;
    } else {
        activeTarget = -1;
    }

    // Exact DescribeExtensionView.swift timings:
    // 0.12s ease-out for category/pill hover, 0.15s ease-in-out for focus ring, dimming, wrap height, and Next button.
    for (size_t i = 0; i < 4; ++i) {
        const float homeHov = (!describeSubmitted_ && describeCategory_ < 0 && describeCategoryRects_[i].contains(mouse_)) ? 1.f : 0.f;
        stepDescribeEase(describeHomeHover_[i], homeHov, 0.12f, dt, reduced);

        const float ringTgt = (!describeSubmitted_ && describeCategory_ >= 0 && activeTarget == int(i)) ? 1.f : 0.f;
        const float dimTgt = (!describeSubmitted_ && describeCategory_ >= 0 && activeTarget >= 0 && activeTarget < 4 && activeTarget != int(i)) ? 1.f : 0.f;
        const float pillHov = (!describeSubmitted_ && describeCategory_ >= 0 && describeExampleRects_[i].contains(mouse_)) ? 1.f : 0.f;
        stepDescribeEase(describePillRing_[i], ringTgt, 0.15f, dt, reduced);
        stepDescribeEase(describePillDim_[i], dimTgt, 0.15f, dt, reduced);
        stepDescribeEase(describePillHover_[i], pillHov, 0.12f, dt, reduced);

        if (describeCategory_ >= 0 && i < describeExamples_.size() && rendererRef_) {
            const auto lines = wrap(*rendererRef_, describeExampleFields_[i].value(), 382.f - 56.f - 32.f, 13.5f);
            const size_t lc = std::max<size_t>(1, lines.size());
            const float tgtH = lc == 1 ? 42.f : (18.f * float(lc) + 26.f);
            if (describePillHeight_[i] <= 0.f || reduced) describePillHeight_[i] = tgtH;
            else stepDescribeEase(describePillHeight_[i], tgtH, 0.15f, dt, false);
        }
    }
    const float customRingTgt = (!describeSubmitted_ && describeCategory_ >= 0 && activeTarget == 4) ? 1.f : 0.f;
    const float customHovTgt = (!describeSubmitted_ && describeCategory_ >= 0 && describePrompt_.frame.inset(-2.5f).contains(mouse_)) ? 1.f : 0.f;
    stepDescribeEase(describePillRing_[4], customRingTgt, 0.15f, dt, reduced);
    stepDescribeEase(describePillHover_[4], customHovTgt, 0.12f, dt, reduced);

    const float homeFocusTgt = (!describeSubmitted_ && describeCategory_ < 0 && describePrompt_.state().focused) ? 1.f : 0.f;
    stepDescribeEase(describeHomeFocus_, homeFocusTgt, 0.15f, dt, reduced);
    const float backHovTgt = (!describedGeneration_ && describeBack_.w > 0.f && describeBack_.contains(mouse_)) ? 1.f : 0.f;
    stepDescribeEase(describeBackHover_, backHovTgt, 0.12f, dt, reduced);
    stepDescribeEase(describeBuildAnim_, describeSubmitted_ ? 1.f : 0.f, 0.18f, dt, reduced);

    bool ready = false;
    if (!describedGeneration_) {
        if (describeSubmitted_ || describeCategory_ < 0) ready = nonempty(describePrompt_.value());
        else if (activeTarget >= 0 && activeTarget < int(describeExamples_.size()) && activeTarget < int(describeExampleFields_.size()))
            ready = nonempty(describeExampleFields_[size_t(activeTarget)].value());
        else if (activeTarget == 4) ready = nonempty(describePrompt_.value());
    }
    stepDescribeEase(describeNextReady_, ready ? 1.f : 0.f, 0.15f, dt, reduced);
    describeCancelBtn_.tick(dt, reduced);
    describeNextBtn_.tick(dt, reduced);
}

bool SafariumApp::describePanelAnimating() const {
    if (!describeSheet_.isRendered()) return false;
    if (describeCancelBtn_.needsAnimation() || describeNextBtn_.needsAnimation()) return true;
    if (std::fabs(describeScreenAnim_.value - describeScreenAnim_.target) > 0.001f ||
        std::fabs(describeScreenAnim_.velocity) > 0.002f) return true;
    auto inFlight = [](float v) { return v > 0.002f && v < 0.998f; };
    for (float v : describeHomeHover_) if (inFlight(v)) return true;
    for (float v : describePillRing_) if (inFlight(v)) return true;
    for (float v : describePillDim_) if (inFlight(v)) return true;
    for (float v : describePillHover_) if (inFlight(v)) return true;
    if (inFlight(describeHomeFocus_) || inFlight(describeNextReady_) ||
        inFlight(describeBackHover_) || inFlight(describeBuildAnim_)) return true;
    if (describeCategory_ >= 0 && rendererRef_) {
        for (size_t i = 0; i < describeExamples_.size() && i < 4; ++i) {
            const auto lines = wrap(*rendererRef_, describeExampleFields_[i].value(), 382.f - 56.f - 32.f, 13.5f);
            const size_t lc = std::max<size_t>(1, lines.size());
            const float tgtH = lc == 1 ? 42.f : (18.f * float(lc) + 26.f);
            if (describePillHeight_[i] > 0.f && std::fabs(describePillHeight_[i] - tgtH) > 0.25f) return true;
        }
    }
    if (describeDetailScroll_.animating()) return true;
    return false;
}

void SafariumApp::drawDescribePanel(const ElementContext& ctx,DrawList& out,Renderer& renderer) {
    if(!describeSheet_.isRendered())return;
    auto light=ctx;light.darkMode=false;
    auto tc=makeThemeColors(false);
    describeSheet_.margin=std::max(8.f,std::min(52.f,(ctx.vpH-describeSheet_.size.y)*.5f));
    describeSheet_.content=[&](const ElementContext& c,DrawList& dl,Rect r,ControlState){
        const auto ink=Vec4::rgba(0.10f,0.10f,0.10f,1.f),secondary=Vec4::rgba(0.38f,0.38f,0.38f,1.f);
        const float footerTop=r.bottom()-60.75f;
        const Vec4 clipR{r.x,r.y,r.w,r.h};
        const Vec4 contentClip{std::max(0.f, r.x), std::max(0.f, r.y), r.w, std::max(0.f, footerTop - r.y)};
        auto fill=[&](Rect rect,float radius,Vec4 color,Vec4 border={},float stroke=0){
            dl.uiOverlayRects.push_back(makeRectCmd(c,rect,radius,color,border,stroke,{},0,0,clipR));
        };
        auto text=[&](const std::string& value,float x,float y,float size,FontWeight weight,Vec4 color,int align=0){
            putTextCmd(c,dl,value,x,y,size,weight,color,align,2,clipR);
        };
        auto drawSwiftBackButton=[&](Rect br, bool disabled){
            const float hov = disabled ? 0.f : clampf(describeBackHover_, 0.f, 1.f);
            const bool down = !disabled && describePanelPressKind_ == 3 && br.contains(c.mouse);
            const float fillA = down ? 0.10f : (0.06f * hov);
            fill(br, br.h * 0.5f, Vec4::rgba(0.f, 0.f, 0.f, fillA), Vec4::rgba(0.f, 0.f, 0.f, 0.11f), 1.f);
            text("sf:chevron.left", br.center().x, br.center().y, 13.5f, FontWeight::Semibold,
                 disabled ? Vec4::rgba(0.f, 0.f, 0.f, 0.28f) : Vec4::rgba(0.14f, 0.14f, 0.14f, 1.f), 1);
        };
        auto drawFocusCapsule=[&](Rect outer,float radius,float strength){
            if(strength <= 0.005f) return;
            Vec4 halo = describeFocusHaloColor();
            halo.w *= clampf(strength, 0.f, 1.f);
            fill(outer,radius,{},halo,kDescribeFocusHaloW);
        };
        // Clips and fades every rect, text, and glass command in an animated slide layer
        // strictly to the sheet content viewport [contentClip] (exact SwiftUI .clipped()).
        auto finalizeSlideLayer = [&](size_t r0, size_t t0, size_t g0, float opacity) {
            const float alpha = clampf(opacity, 0.f, 1.f);
            auto clipTo = [&](Vec4& cr) -> bool {
                const float lx = (cr.z > 0.f && cr.w > 0.f) ? std::max(cr.x, contentClip.x) : contentClip.x;
                const float ly = (cr.z > 0.f && cr.w > 0.f) ? std::max(cr.y, contentClip.y) : contentClip.y;
                const float rx = (cr.z > 0.f && cr.w > 0.f)
                    ? std::min(cr.x + cr.z, contentClip.x + contentClip.z) : (contentClip.x + contentClip.z);
                const float ry = (cr.z > 0.f && cr.w > 0.f)
                    ? std::min(cr.y + cr.w, contentClip.y + contentClip.w) : (contentClip.y + contentClip.w);
                if (rx <= lx || ry <= ly) return false;
                cr = {lx, ly, rx - lx, ry - ly};
                return true;
            };
            for (size_t k = r0; k < dl.uiOverlayRects.size(); ++k) {
                auto& cmd = dl.uiOverlayRects[k];
                if (!clipTo(cmd.clipRect) || alpha <= 0.002f) {
                    cmd.x = -1e6f; cmd.y = -1e6f; cmd.w = 0.f; cmd.h = 0.f;
                    cmd.fillColor.w = 0.f; cmd.borderColor.w = 0.f; cmd.shadowColor.w = 0.f;
                    cmd.clipRect = contentClip;
                } else {
                    cmd.fillColor.w *= alpha;
                    cmd.borderColor.w *= alpha;
                    cmd.shadowColor.w *= alpha;
                }
            }
            for (size_t k = t0; k < dl.texts.size(); ++k) {
                auto& cmd = dl.texts[k];
                if (!clipTo(cmd.clipRect) || alpha <= 0.002f) {
                    cmd.text.clear(); cmd.color.w = 0.f; cmd.clipRect = contentClip;
                } else {
                    cmd.color.w *= alpha;
                }
            }
            for (size_t k = g0; k < dl.glassOverlay.size(); ++k) {
                auto& cmd = dl.glassOverlay[k];
                if (!clipTo(cmd.clipRect) || alpha <= 0.002f) {
                    cmd.shapeCount = 1;
                    cmd.shapes[0] = {-1e6f, -1e6f, 0.f, 0.f, 0.f, 1.f, 1.f, 1.f};
                    cmd.transparency = 1.f; cmd.shadowAlpha = 0.f;
                    cmd.clipRect = contentClip;
                } else {
                    cmd.transparency = 1.f - (1.f - cmd.transparency) * alpha;
                }
            }
        };
        // Exact DescribeExtensionView.swift card fill (0.985), border, elevation shadow, and footer hairline.
        dl.uiOverlayRects.push_back(makeRectCmd(
            c, r, 24.f, Vec4::rgba(0.985f,0.985f,0.985f,1.f), Vec4::rgba(0,0,0,.10f), .75f,
            Vec4::rgba(0,0,0,.18f), 22.f, 8.f));
        dl.beginOverlayGroup(DrawList::OverlayLayer::Panel);
        describeCategoryRects_={};describeExampleRects_={};describeBack_=describeSettingsButton_={};
        fill({r.x,footerTop,r.w,.75f},0,Vec4::rgba(0,0,0,.08f));
        const float footer=r.bottom()-46.f;
        describeNext_={r.right()-94.f,footer,74.f,30.f};describeCancel_={describeNext_.x-83.f,footer,74.f,30.f};
        bool ready=false;
        if(describeSubmitted_){
            const size_t br0 = dl.uiOverlayRects.size(), bt0 = dl.texts.size(), bg0 = dl.glassOverlay.size();
            describeBack_={r.x+22.f,r.y+20.f,36.f,36.f};
            drawSwiftBackButton(describeBack_, describedGeneration_ != nullptr);
            text("Describe an Extension",r.center().x,r.y+38.f,13.5f,FontWeight::Semibold,ink,1);
            const auto buildLines = wrap(renderer, describePrompt_.value(), r.w - 44.f - 26.f, 13.5f);
            const size_t clampedLines = std::clamp<size_t>(std::max<size_t>(1, buildLines.size()), 1, 6);
            const float buildFieldH = std::max(38.f, 18.f * float(clampedLines) + 20.f);
            Rect fieldBox{r.x+22.f,r.y+72.f,r.w-44.f,buildFieldH};
            describePrompt_.config.useGlassSurface=false;
            describePrompt_.config.cornerRadius=17.5f;
            describePrompt_.config.padX=13.f;
            describePrompt_.config.padY=9.f;
            describePrompt_.config.fillColor=Vec4::rgba(0.f,0.f,0.f,0.035f);
            describePrompt_.config.borderColor=Vec4::rgba(0.f,0.f,0.f,0.11f);
            describePrompt_.config.borderWidth=1.f;
            describePrompt_.config.focusBorderColor=Vec4::rgba(tc.accentBlue.x,tc.accentBlue.y,tc.accentBlue.z,0.55f);
            describePrompt_.config.focusBorderWidth=2.f;
            describePrompt_.config.focusHaloWidth=0.f;
            describePrompt_.config.showFocusRing=false;
            describePrompt_.config.caretColor=describeCaretColor();
            describePrompt_.config.textColor=Vec4::rgba(0.11f,0.11f,0.11f,1.f);
            describePrompt_.frame=fieldBox;
            describePrompt_.placeholder="Description";
            describePrompt_.setEnabled(!describedGeneration_);
            describePrompt_.draw(c,dl,renderer);
            ready=!describedGeneration_&&nonempty(describePrompt_.value());
            if(describedGeneration_){
                const float cx = r.center().x, cy = (fieldBox.bottom() + footerTop) * 0.5f;
                const int head = int(std::floor(time_ * 10.f)) % 8;
                for (int i = 0; i < 8; ++i) {
                    const float angle = float(i) * 0.78539816f;
                    const int lag = (head - i + 8) % 8;
                    const float spokeA = 0.18f + 0.65f * std::pow(1.f - float(lag) / 8.f, 1.8f);
                    const float mx = cx + std::cos(angle) * 7.5f;
                    const float my = cy + std::sin(angle) * 7.5f;
                    const float sw = std::abs(std::cos(angle)) > 0.5f ? 4.4f : 2.1f;
                    const float sh = std::abs(std::sin(angle)) > 0.5f ? 4.4f : 2.1f;
                    fill({mx - sw * 0.5f, my - sh * 0.5f, sw, sh}, std::min(sw, sh) * 0.5f,
                         Vec4::rgba(0.22f, 0.22f, 0.24f, spokeA));
                }
            }
            if(!describeError_.empty()){
                float yy=describePrompt_.frame.bottom()+16.f;
                for(auto& line:wrap(renderer,describeError_,r.w-44.f,12.f)){
                    text(line,r.x+22.f,yy,12.f,FontWeight::Regular,Vec4::rgba(0.54f,0.19f,0.19f,1.f));
                    yy+=16.f;
                }
                describeSettingsButton_={r.x+22.f,yy+8.f,112.f,28.f};
                const bool sHov = describeSettingsButton_.contains(c.mouse);
                const bool sDown = describePanelPressKind_ == 2 && sHov;
                fill(describeSettingsButton_, 14.f, Vec4::rgba(0.f,0.f,0.f, sDown ? 0.13f : (sHov ? 0.10f : 0.075f)));
                text("AI Settings…", describeSettingsButton_.center().x, describeSettingsButton_.center().y,
                     13.f, FontWeight::Medium, ink, 1);
            }
            finalizeSlideLayer(br0, bt0, bg0, std::max(0.05f, describeBuildAnim_));
        }else{
            const float slide = describeScreenAnim_.value;
            const float homeAlpha = clampf(1.f - slide, 0.f, 1.f);
            const float detailAlpha = clampf(slide, 0.f, 1.f);
            const int detailCat = describeCategory_ >= 0 ? describeCategory_ : describeTransitionCategory_;

            // Home screen: slides to/from leading edge (-r.w) with opacity fade.
            if (homeAlpha > 0.002f) {
                const size_t r0 = dl.uiOverlayRects.size(), t0 = dl.texts.size(), g0 = dl.glassOverlay.size();
                const float dx = -slide * r.w;
                float x = r.x + 28.f + dx, w = r.w - 56.f, y = r.y + 30.f;
                text("Describe an Extension",x,y+12.f,23.f,FontWeight::Bold,ink);
                text("Create an extension to customize or",x,y+43.f,15.f,FontWeight::Regular,Vec4::hex(0x5e5e5e));
                text("add to any webpage you visit.",x,y+63.f,15.f,FontWeight::Regular,Vec4::hex(0x5e5e5e));
                y+=92.f;
                for(size_t i=0;i<categories.size();++i) {
                    const auto& category=categories[i];
                    Rect row{x,y,w,74.f};
                    if(describeCategory_<0) describeCategoryRects_[i]=Rect{r.x+28.f,y,w,74.f};
                    const float rowBgAlpha = 0.045f + (0.062f - 0.045f) * clampf(describeHomeHover_[i], 0.f, 1.f);
                    fill(row,15.f,Vec4::rgba(0,0,0,rowBgAlpha));
                    text(category.symbol,row.x+32.f,row.center().y,category.iconSize,FontWeight::Medium,category.color,1);
                    text(category.title,row.x+62.f,row.y+19.f,14.5f,FontWeight::Semibold,ink);
                    text(category.subtitle1,row.x+62.f,row.y+38.f,12.5f,FontWeight::Regular,secondary);
                    text(category.subtitle2,row.x+62.f,row.y+54.f,12.5f,FontWeight::Regular,secondary);
                    text("sf:chevron.right",row.right()-16.f,row.center().y,11.f,FontWeight::Regular,Vec4::rgba(0,0,0,.30f),1);
                    y+=84.f;
                }
                Rect outer{r.x+25.5f+dx,y+8.f,r.w-51.f,41.f};
                if(describeCategory_<0) {
                    const float focusAmt = clampf(describeHomeFocus_, 0.f, 1.f);
                    const bool hov = outer.contains(c.mouse);
                    styleDescribePillField(describePrompt_, -1.f, 9.f, hov ? 1.f : 0.f, focusAmt, 0.f);
                    describePrompt_.frame=outer.inset(2.5f);
                    describePrompt_.placeholder="Describe something else…";
                    drawFocusCapsule(outer, outer.h * 0.5f, focusAmt);
                    describePrompt_.draw(c,dl,renderer);
                    ready=!describedGeneration_&&nonempty(describePrompt_.value());
                } else {
                    // Static outgoing pill shell while Detail owns describePrompt_.
                    Rect inner = outer.inset(2.5f);
                    fill(inner, inner.h * 0.5f, Vec4::rgba(0.f,0.f,0.f,0.045f));
                    text("Describe something else…", inner.x + 15.f, inner.center().y, 13.5f, FontWeight::Regular, Vec4::rgba(0.50f,0.50f,0.50f,1.f));
                }
                finalizeSlideLayer(r0, t0, g0, homeAlpha);
            }

            // Category Detail screen: slides to/from trailing edge (+r.w) with opacity fade.
            if (detailAlpha > 0.002f && detailCat >= 0 && detailCat < int(categories.size())) {
                const size_t r0 = dl.uiOverlayRects.size(), t0 = dl.texts.size(), g0 = dl.glassOverlay.size();
                const float dx = (1.f - slide) * r.w;
                Rect backRect{r.x + 22.f + dx, r.y + 16.f, 36.f, 36.f};
                if(describeCategory_>=0) describeBack_ = {r.x + 22.f, r.y + 16.f, 36.f, 36.f};
                drawSwiftBackButton(backRect, describedGeneration_ != nullptr);

                const auto& category=categories[detailCat];
                const float scrollTop = backRect.bottom() + 4.f;
                const float scrollH = std::max(1.f, footerTop - scrollTop);
                const size_t promptCount = std::min(describeExamples_.size(), describeExampleFields_.size());
                const float w = r.w - 56.f;
                float contentH = 14.f + (category.detailSubtitle2[0] ? 128.f : 108.f);
                for (size_t i = 0; i < promptCount; ++i) {
                    auto lines = wrap(renderer, describeExampleFields_[i].value(), w - 32.f, 13.5f);
                    const size_t lineCount = std::max<size_t>(1, lines.size());
                    const float targetH = lineCount == 1 ? 42.f : (18.f * float(lineCount) + 26.f);
                    if (describePillHeight_[i] <= 0.f) describePillHeight_[i] = targetH;
                    contentH += describePillHeight_[i] + 6.f;
                }
                contentH += 12.f + 41.f + 18.f;

                int activeTarget = describeDetailTarget_;
                for(size_t i=0;i<promptCount;++i)
                    if(describeExampleFields_[i].state().focused) activeTarget=int(i);
                if(describePrompt_.state().focused) activeTarget=4;

                describeDetailScroll_.frame = {r.x + dx, scrollTop, r.w, scrollH};
                describeDetailScroll_.showsIndicators = true;
                describeDetailScroll_.contentSize = {r.w, contentH};
                describeDetailScroll_.content = [&](const ElementContext&, DrawList&, Rect body, ControlState) {
                    const Vec4 scrollClip{describeDetailScroll_.frame.x, describeDetailScroll_.frame.y,
                                          describeDetailScroll_.frame.w, describeDetailScroll_.frame.h};
                    auto sText = [&](const std::string& value, float tx, float ty, float size, FontWeight weight, Vec4 color, int align = 0) {
                        putTextCmd(c, dl, value, tx, ty, size, weight, color, align, 2, scrollClip);
                    };
                    auto sFill = [&](Rect rect, float radius, Vec4 color, Vec4 border = {}, float stroke = 0.f) {
                        dl.uiOverlayRects.push_back(makeRectCmd(c, rect, radius, color, border, stroke, {}, 0, 0, scrollClip));
                    };
                    auto sFocusCapsule = [&](Rect outer, float radius, float strength) {
                        if (strength <= 0.005f) return;
                        Vec4 halo = describeFocusHaloColor();
                        halo.w *= clampf(strength, 0.f, 1.f);
                        sFill(outer, radius, {}, halo, kDescribeFocusHaloW);
                    };
                    float x = body.x + 28.f, y = body.y + 14.f;
                    sText(category.symbol, x + 18.f, y + 18.f, 36.f, FontWeight::Medium, category.color, 1);
                    sText(category.title, x, y + 58.f, 23.f, FontWeight::Bold, ink);
                    sText(category.detailSubtitle1, x, y + 86.f, 15.5f, FontWeight::Regular, secondary);
                    if (category.detailSubtitle2[0]) { sText(category.detailSubtitle2, x, y + 106.f, 15.5f, FontWeight::Regular, secondary); y += 128.f; }
                    else y += 108.f;

                    for (size_t i = 0; i < promptCount; ++i) {
                        auto& field = describeExampleFields_[i];
                        const float height = describePillHeight_[i];
                        Rect outer{body.x + 25.5f, y, body.w - 51.f, height};
                        if (describeCategory_ >= 0) describeExampleRects_[i] = {r.x + 25.5f, y, r.w - 51.f, height};
                        const float ringAmt = clampf(describePillRing_[i], 0.f, 1.f);
                        const float dimAmt = clampf(describePillDim_[i], 0.f, 1.f);
                        const float hovAmt = clampf(describePillHover_[i], 0.f, 1.f);
                        const float padY = 7.5f;
                        const float pillRadius = 17.5f;
                        styleDescribePillField(field, pillRadius, padY, hovAmt, ringAmt, dimAmt);
                        field.frame = outer.inset(2.5f);
                        sFocusCapsule(outer, 20.f, ringAmt);
                        field.draw(c, dl, renderer);
                        y += height + 6.f;
                    }
                    Rect outer{body.x + 25.5f, y + 12.f, body.w - 51.f, 41.f};
                    if (describeCategory_ >= 0) {
                        const float customRing = clampf(describePillRing_[4], 0.f, 1.f);
                        const float customHov = clampf(describePillHover_[4], 0.f, 1.f);
                        styleDescribePillField(describePrompt_, -1.f, 9.f, customHov, customRing, 0.f);
                        describePrompt_.frame = outer.inset(2.5f);
                        describePrompt_.placeholder = "Describe something else…";
                        sFocusCapsule(outer, outer.h * 0.5f, customRing);
                        describePrompt_.draw(c, dl, renderer);
                    } else {
                        Rect inner = outer.inset(2.5f);
                        sFill(inner, inner.h * 0.5f, Vec4::rgba(0.f,0.f,0.f,0.045f));
                        sText("Describe something else…", inner.x + 15.f, inner.center().y, 13.5f, FontWeight::Regular, Vec4::rgba(0.50f,0.50f,0.50f,1.f));
                    }
                };
                describeDetailScroll_.draw(c, dl);
                describeDetailScroll_.content = {};
                if(describeCategory_>=0 && !describedGeneration_) {
                    if(activeTarget>=0&&activeTarget<int(promptCount))
                        ready=nonempty(describeExampleFields_[size_t(activeTarget)].value());
                    else if(activeTarget==4)
                        ready=nonempty(describePrompt_.value());
                }
                finalizeSlideLayer(r0, t0, g0, detailAlpha);
            }
        }
        // Liquid Glass capsule footer buttons (74x30) matching macOS 27 Safari sheets.
        {
            if (describeCancelBtn_.config.label != "Cancel") {
                configureGlassCapsuleButton(describeCancelBtn_, "Cancel", false, 30.f);
                describeCancelBtn_.config.fontWeight = FontWeight::Medium;
            }
            describeCancelBtn_.frame = describeCancel_;
            describeCancelBtn_.setEnabled(true);
            describeCancelBtn_.draw(c, dl);

            const std::string nextLbl = describeSubmitted_ ? "Create" : "Next";
            if (describeNextBtn_.config.label != nextLbl || describeNextBtn_.emphasized != ready) {
                configureGlassCapsuleButton(describeNextBtn_, nextLbl, ready, 30.f);
                describeNextBtn_.config.fontWeight = FontWeight::Medium;
            }
            describeNextBtn_.frame = describeNext_;
            describeNextBtn_.setEnabled(ready);
            describeNextBtn_.draw(c, dl);
        }
    };
    describeSheet_.draw(light,out);
    describeSheet_.content={};
}
} // namespace safarium
