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
// Calibrated to the light-mode Describe Extension reference (#ccddfd outer focus ring, #f8f8f8 idle pill, #7c7c7c dimmed text).
constexpr float kDescribeFocusHaloW = 2.75f;
inline Vec4 describeFocusHaloColor() { return Vec4::hex(0xccddfd); }
inline Vec4 describeFocusBorderColor() { return Vec4::hex(0xa8c7fa); }
inline Vec4 describeCaretColor() { return Vec4::hex(0x5b97f7); }
void styleDescribePillField(TextArea& field, float cornerRadius, float padY, float hoverAmt, float ringAmt, float dimAmt) {
    field.overlay = true;
    field.config.wrap = true;
    field.config.useGlassSurface = false;
    field.config.cornerRadius = cornerRadius;
    field.config.fontSize = 13.5f;
    field.config.lineHeight = 18.f;
    field.config.padX = 16.f;
    field.config.padY = padY;
    const Vec4 idleBg = lerp4(Vec4::hex(0xf8f8f8), Vec4::hex(0xf2f2f4), clampf(hoverAmt, 0.f, 1.f));
    field.config.fillColor = lerp4(idleBg, Vec4::hex(0xfafafa), clampf(ringAmt, 0.f, 1.f));
    Vec4 border = describeFocusBorderColor();
    border.w *= clampf(ringAmt, 0.f, 1.f);
    field.config.borderColor = border;
    field.config.borderWidth = ringAmt > 0.005f ? 0.85f : 0.f;
    field.config.focusBorderColor = border;
    field.config.focusBorderWidth = ringAmt > 0.005f ? 0.85f : 0.f;
    field.config.focusHaloWidth = 0.f;
    field.config.focusHaloColor = describeFocusHaloColor();
    field.config.caretColor = describeCaretColor();
    field.config.showFocusRing = false;
    field.config.textColor = lerp4(Vec4::hex(0x262626), Vec4::hex(0x7c7c7c), clampf(dimAmt, 0.f, 1.f));
    field.config.placeholderColor = Vec4::hex(0x808080);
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
    describeHomeHover_={};describePillRing_={};describePillDim_={};describePillHover_={};describePillHeight_={};
    describeHomeFocus_=0.f;describeNextReady_=0.f;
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
    describeSheet_.style.fillColor=Vec4::hex(0xffffff);
    describeSheet_.style.shadowAlpha=.14f;
    describeSheet_.style.shadowBlur=18.f;
    describeSheet_.style.shadowOffsetY=6.f;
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
    describedGeneration_=AICompletion::start(profile_->aiProviders,AIFeature::DescribedExtension,
        describedExtensionInput(std::move(instruction),host,prior),std::move(instructions),
        [weak](std::string answer,std::string error){
            if(auto result=weak.lock()){result->result=std::move(answer);result->error=std::move(error);result->done=true;}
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
        previewDescribed(std::move(draft),std::move(installed));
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
            if(item&&item->id==result->result){setExtensionPopoverIdx(i);break;}
        }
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
    out.uiMainRects.push_back(makeRectCmd(c,r,0,c.darkMode?Vec4::hex(0x252525):Vec4::hex(0xffffff)));
    out.uiMainRects.push_back(makeRectCmd(c,{r.x,r.bottom()-.5f,r.w,.5f},0,tc.separator));
    Rect badge{r.x+14,r.center().y-16,32,32};
    std::string description = draft.plan.name + " " + draft.plan.summary;
    for (char& ch : description) ch = char(std::tolower(static_cast<unsigned char>(ch)));
    auto mentions = [&](std::initializer_list<const char*> words) {
        return std::any_of(words.begin(), words.end(), [&](auto word) { return description.find(word) != std::string::npos; });
    };
    const bool media = mentions({"play", "media", "audio", "video", "music"});
    const auto icon = media ? "sf:play.fill" : mentions({"color", "background", "theme", "dark", "red", "style"})
        ? "sf:paintbrush.fill" : "sf:puzzlepiece.extension.fill";
    out.uiMainRects.push_back(makeRectCmd(c, badge, 8, Vec4::rgba(.98f,.57f,.17f,1),
        Vec4::rgba(1,1,1,c.darkMode?.16f:.28f), .5f, Vec4::rgba(.95f,.52f,.14f,.22f), 2, 1));
    putTextCmd(c,out,icon,badge.center().x + (media ? 1.f : 0.f),badge.center().y,15,FontWeight::Semibold,Vec4::hex(0xffffff),1);
    describedBannerSave_={r.right()-84,r.center().y-14,72,28};
    describedBannerEdit_={describedBannerSave_.x-68,r.center().y-14,60,28};
    const float x = badge.right() + 12;
    const float width = describedBannerEdit_.x - 14 - x;
    if (width > 16) {
        const float titleWidth = std::min(width - 14, rendererRef_->measureTextWidth(draft.plan.name, 13.5f, FontWeight::Semibold));
        putTextCmd(c,out,draft.plan.name,x,r.y+20,13.5f,FontWeight::Semibold,tc.textPrimary,0,1,{x,r.y,titleWidth,r.h});
        const Rect title{x,r.y+11,titleWidth+14,18};
        putTextCmd(c,out,"sf:chevron.right",x+titleWidth+9,r.y+20.5f,10.5f,FontWeight::Semibold,
                   title.contains(c.mouse) ? tc.textPrimary : tc.textSecondary,1,1);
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
    drawGlassCapsuleButton(c, out, describedBannerEdit_, "Edit",
                           glassPress_.button(c, describedBannerEdit_, describeBannerPress_ == 2));
    drawGlassCapsuleButton(c, out, describedBannerSave_, describedInstallResult_ ? "Saving…" : "Save",
                           glassPress_.button(c, describedBannerSave_, describeBannerPress_ == 1, !describedInstallResult_), true);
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
    }
    if(e.type==InputEvent::MouseDown) {
        describePanelPressKind_ = 0; describePanelPressIndex_ = -1;
        if(describeCancel_.contains(point)){ describePanelPressKind_ = 1; return true; }
        if(describedGeneration_)return true;
        if(describeSettingsButton_.contains(point)){ describePanelPressKind_ = 2; return true; }
        if(describeBack_.w>0&&describeBack_.contains(point)){ describePanelPressKind_ = 3; return true; }
        if(!describeSubmitted_&&describeCategory_<0)for(size_t i=0;i<categories.size();++i)
            if(describeCategoryRects_[i].contains(point)){ describePanelPressKind_ = 4; describePanelPressIndex_ = int(i); return true; }
        if(describeNext_.contains(point)&&nonempty(activePromptValue())){ describePanelPressKind_ = 6; return true; }
        if(!describeSubmitted_&&describeCategory_>=0) {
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
    if(e.type==InputEvent::MouseUp && describePanelPressKind_ != 0) {
        int kind = std::exchange(describePanelPressKind_, 0);
        int idx = std::exchange(describePanelPressIndex_, -1);
        if(kind == 1 && describeCancel_.contains(point)){ cancel(); return true; }
        if(describedGeneration_) return true;
        if(kind == 2 && describeSettingsButton_.contains(point)) {
            cancel(); setSettingsTab(10); setSettingsSheetOpen(true); return true;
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
            describePillRing_={};describePillDim_={};describePillHover_={};describePillHeight_={};
            blurAll();
            for(size_t i=0;i<describeExampleFields_.size();++i) {
                describeExampleFields_[i].setValue(i<describeExamples_.size()?describeExamples_[i]:"");
                styleDescribePillField(describeExampleFields_[i], 17.5f, 10.5f, 0.f, 0.f, 0.f);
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
            const float tgtH = lc == 1 ? 40.f : (18.f * float(lc) + 26.f);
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

    bool ready = false;
    if (!describedGeneration_) {
        if (describeSubmitted_ || describeCategory_ < 0) ready = nonempty(describePrompt_.value());
        else if (activeTarget >= 0 && activeTarget < int(describeExamples_.size()) && activeTarget < int(describeExampleFields_.size()))
            ready = nonempty(describeExampleFields_[size_t(activeTarget)].value());
        else if (activeTarget == 4) ready = nonempty(describePrompt_.value());
    }
    stepDescribeEase(describeNextReady_, ready ? 1.f : 0.f, 0.15f, dt, reduced);
}

bool SafariumApp::describePanelAnimating() const {
    if (!describeSheet_.isRendered()) return false;
    if (std::fabs(describeScreenAnim_.value - describeScreenAnim_.target) > 0.001f ||
        std::fabs(describeScreenAnim_.velocity) > 0.002f) return true;
    auto inFlight = [](float v) { return v > 0.002f && v < 0.998f; };
    for (float v : describeHomeHover_) if (inFlight(v)) return true;
    for (float v : describePillRing_) if (inFlight(v)) return true;
    for (float v : describePillDim_) if (inFlight(v)) return true;
    for (float v : describePillHover_) if (inFlight(v)) return true;
    if (inFlight(describeHomeFocus_) || inFlight(describeNextReady_)) return true;
    if (describeCategory_ >= 0 && rendererRef_) {
        for (size_t i = 0; i < describeExamples_.size() && i < 4; ++i) {
            const auto lines = wrap(*rendererRef_, describeExampleFields_[i].value(), 382.f - 56.f - 32.f, 13.5f);
            const size_t lc = std::max<size_t>(1, lines.size());
            const float tgtH = lc == 1 ? 40.f : (18.f * float(lc) + 26.f);
            if (describePillHeight_[i] > 0.f && std::fabs(describePillHeight_[i] - tgtH) > 0.25f) return true;
        }
    }
    return false;
}

void SafariumApp::drawDescribePanel(const ElementContext& ctx,DrawList& out,Renderer& renderer) {
    if(!describeSheet_.isRendered())return;
    auto light=ctx;light.darkMode=false;
    auto tc=makeThemeColors(false);
    describeSheet_.margin=std::max(8.f,std::min(52.f,(ctx.vpH-describeSheet_.size.y)*.5f));
    describeSheet_.content=[&](const ElementContext& c,DrawList& dl,Rect r,ControlState){
        const auto ink=Vec4::hex(0x272727),secondary=Vec4::hex(0x808080);
        const float footerTop=r.bottom()-60.75f;
        const Vec4 clipR{r.x,r.y,r.w,r.h};
        const Vec4 contentClip{std::max(0.f, r.x), std::max(0.f, r.y), r.w, std::max(0.f, footerTop - r.y)};
        auto fill=[&](Rect rect,float radius,Vec4 color,Vec4 border={},float stroke=0){
            dl.uiOverlayRects.push_back(makeRectCmd(c,rect,radius,color,border,stroke,{},0,0,clipR));
        };
        auto text=[&](const std::string& value,float x,float y,float size,FontWeight weight,Vec4 color,int align=0){
            putTextCmd(c,dl,value,x,y,size,weight,color,align,2,clipR);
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
        // Exact DescribeExtensionView.swift card fill, border, clean sheet elevation shadow, and footer hairline.
        dl.uiOverlayRects.push_back(makeRectCmd(
            c, r, 24.f, Vec4::hex(0xffffff), Vec4::rgba(0,0,0,.10f), .75f,
            Vec4::rgba(0,0,0,.14f), 18.f, 6.f));
        dl.beginOverlayGroup(DrawList::OverlayLayer::Panel);
        describeCategoryRects_={};describeExampleRects_={};describeBack_=describeSettingsButton_={};
        fill({r.x,footerTop,r.w,.75f},0,Vec4::rgba(0,0,0,.08f));
        const float footer=r.bottom()-46.f;
        describeNext_={r.right()-94.f,footer,74.f,30.f};describeCancel_={describeNext_.x-83.f,footer,74.f,30.f};
        bool ready=false;
        if(describeSubmitted_){
            describeBack_={r.x+22.f,r.y+16.f,36.f,36.f};
            const auto backState = glassPress_.button(c, describeBack_, describePanelPressKind_ == 3, !describedGeneration_);
            const Vec2 backOff = (backState.enabled && c.windowActive) ? backState.offset : Vec2{};
            drawGlassButtonFace(c, dl, describeBack_, backState, true);
            text("sf:chevron.left",describeBack_.center().x + backOff.x,describeBack_.center().y + backOff.y,13.5f,FontWeight::Semibold,
                 describedGeneration_?Vec4::rgba(0,0,0,.28f):Vec4::hex(0x242424),1);
            text("Describe an Extension",r.center().x,r.y+34.f,13.5f,FontWeight::Semibold,ink,1);
            Rect fieldBox{r.x+22.f,r.y+72.f,r.w-44.f,104.f};
            describePrompt_.config.useGlassSurface=false;
            describePrompt_.config.cornerRadius=17.5f;
            describePrompt_.config.padX=13.f;
            describePrompt_.config.padY=9.f;
            describePrompt_.config.fillColor=Vec4::rgba(0.f,0.f,0.f,0.035f);
            describePrompt_.config.borderColor=Vec4::rgba(0.f,0.f,0.f,0.11f);
            describePrompt_.config.borderWidth=1.f;
            describePrompt_.config.focusBorderColor=describeFocusBorderColor();
            describePrompt_.config.focusBorderWidth=1.5f;
            describePrompt_.config.focusHaloWidth=kDescribeFocusHaloW;
            describePrompt_.config.focusHaloColor=describeFocusHaloColor();
            describePrompt_.config.caretColor=describeCaretColor();
            describePrompt_.frame=fieldBox;
            describePrompt_.placeholder="Description";
            describePrompt_.draw(c,dl,renderer);
            ready=!describedGeneration_&&nonempty(describePrompt_.value());
            if(describedGeneration_){
                ProgressTrack spinner;spinner.style=ProgressTrack::Style::Spinning;spinner.indeterminate=true;spinner.animating=true;
                spinner.frame={r.center().x-12.f,r.center().y-12.f,24.f,24.f};spinner.phase=std::fmod(time_,1.f);
                spinner.drawFill=[&](const ElementContext&,DrawList&,Rect dot,ControlState){fill(dot,dot.w*.5f,tc.textSecondary);};
                spinner.draw(c,dl);
            }
            if(!describeError_.empty()){
                float yy=describePrompt_.frame.bottom()+18.f;
                for(auto& line:wrap(renderer,describeError_,r.w-44.f,12.f)){text(line,r.x+22.f,yy,12.f,FontWeight::Regular,Vec4::hex(0x8a3030));yy+=16.f;}
                describeSettingsButton_={r.x+22.f,yy+8.f,120.f,26.f};
                drawGlassCapsuleButton(c, dl, describeSettingsButton_, "AI Settings…",
                                       glassPress_.button(c, describeSettingsButton_, describePanelPressKind_ == 2));
            }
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
                Rect outer{r.x+25.5f+dx,y+8.f,r.w-51.f,40.f};
                if(describeCategory_<0) {
                    const float focusAmt = clampf(describeHomeFocus_, 0.f, 1.f);
                    const bool hov = outer.contains(c.mouse);
                    styleDescribePillField(describePrompt_, -1.f, 8.5f, hov ? 1.f : 0.f, focusAmt, 0.f);
                    describePrompt_.frame=outer.inset(2.5f);
                    describePrompt_.placeholder="Describe something else…";
                    drawFocusCapsule(outer, outer.h * 0.5f, focusAmt);
                    describePrompt_.draw(c,dl,renderer);
                    ready=!describedGeneration_&&nonempty(describePrompt_.value());
                } else {
                    // Static outgoing pill shell while Detail owns describePrompt_.
                    Rect inner = outer.inset(2.5f);
                    fill(inner, inner.h * 0.5f, Vec4::hex(0xf8f8f8));
                    text("Describe something else…", inner.x + 16.f, inner.center().y, 13.5f, FontWeight::Regular, Vec4::hex(0x808080));
                }
                finalizeSlideLayer(r0, t0, g0, homeAlpha);
            }

            // Category Detail screen: slides to/from trailing edge (+r.w) with opacity fade.
            if (detailAlpha > 0.002f && detailCat >= 0 && detailCat < int(categories.size())) {
                const size_t r0 = dl.uiOverlayRects.size(), t0 = dl.texts.size(), g0 = dl.glassOverlay.size();
                const float dx = (1.f - slide) * r.w;
                Rect backRect{r.x + 22.f + dx, r.y + 16.f, 36.f, 36.f};
                if(describeCategory_>=0) describeBack_ = {r.x + 22.f, r.y + 16.f, 36.f, 36.f};
                const auto backState = glassPress_.button(c, backRect, describePanelPressKind_ == 3, !describedGeneration_);
                const Vec2 backOff = (backState.enabled && c.windowActive) ? backState.offset : Vec2{};
                drawGlassButtonFace(c, dl, backRect, backState, true);
                text("sf:chevron.left",backRect.center().x + backOff.x,backRect.center().y + backOff.y,13.5f,FontWeight::Semibold,
                     describedGeneration_?Vec4::rgba(0,0,0,.28f):Vec4::hex(0x242424),1);

                const auto& category=categories[detailCat];
                float x = r.x + 28.f + dx, w = r.w - 56.f, y = r.y + 66.f;
                text(category.symbol,x+18.f,y+18.f,36.f,FontWeight::Medium,category.color,1);
                text(category.title,x,y+58.f,23.f,FontWeight::Bold,ink);
                text(category.detailSubtitle1,x,y+86.f,15.5f,FontWeight::Regular,secondary);
                if(category.detailSubtitle2[0]) { text(category.detailSubtitle2,x,y+106.f,15.5f,FontWeight::Regular,secondary); y+=128.f; }
                else y+=108.f;

                int activeTarget = describeDetailTarget_;
                for(size_t i=0;i<describeExamples_.size()&&i<describeExampleFields_.size();++i)
                    if(describeExampleFields_[i].state().focused) activeTarget=int(i);
                if(describePrompt_.state().focused) activeTarget=4;

                const size_t promptCount = std::min(describeExamples_.size(), describeExampleFields_.size());
                for(size_t i=0;i<promptCount;++i) {
                    auto& field=describeExampleFields_[i];
                    auto lines=wrap(renderer,field.value(),w-32.f,13.5f);
                    const size_t lineCount=std::max<size_t>(1,lines.size());
                    const float targetH = lineCount == 1 ? 40.f : (18.f * float(lineCount) + 26.f);
                    if(describePillHeight_[i] <= 0.f) describePillHeight_[i] = targetH;
                    const float height = describePillHeight_[i];
                    Rect outer{r.x+25.5f+dx,y,r.w-51.f,height};
                    if(describeCategory_>=0) describeExampleRects_[i]=Rect{r.x+25.5f,y,r.w-51.f,height};
                    const float ringAmt = clampf(describePillRing_[i], 0.f, 1.f);
                    const float dimAmt = clampf(describePillDim_[i], 0.f, 1.f);
                    const float hovAmt = clampf(describePillHover_[i], 0.f, 1.f);
                    const float padY = lineCount == 1 ? 8.5f : 9.5f;
                    const float pillRadius = lineCount == 1 ? -1.f : 24.5f;
                    styleDescribePillField(field, pillRadius, padY, hovAmt, ringAmt, dimAmt);
                    field.frame=outer.inset(2.5f);
                    drawFocusCapsule(outer, lineCount == 1 ? outer.h * 0.5f : (pillRadius + 2.5f), ringAmt);
                    field.draw(c,dl,renderer);
                    y+=height+7.f;
                }
                Rect outer{r.x+25.5f+dx,std::min(y+10.f,footerTop-52.f),r.w-51.f,40.f};
                if(describeCategory_>=0) {
                    const float customRing = clampf(describePillRing_[4], 0.f, 1.f);
                    const float customHov = clampf(describePillHover_[4], 0.f, 1.f);
                    styleDescribePillField(describePrompt_, -1.f, 8.5f, customHov, customRing, 0.f);
                    describePrompt_.frame=outer.inset(2.5f);
                    describePrompt_.placeholder="Describe something else…";
                    drawFocusCapsule(outer, outer.h * 0.5f, customRing);
                    describePrompt_.draw(c,dl,renderer);
                } else {
                    Rect inner = outer.inset(2.5f);
                    fill(inner, inner.h * 0.5f, Vec4::hex(0xf8f8f8));
                    text("Describe something else…", inner.x + 16.f, inner.center().y, 13.5f, FontWeight::Regular, Vec4::hex(0x808080));
                }
                if(describeCategory_>=0 && !describedGeneration_) {
                    if(activeTarget>=0&&activeTarget<int(promptCount))
                        ready=nonempty(describeExampleFields_[size_t(activeTarget)].value());
                    else if(activeTarget==4)
                        ready=nonempty(describePrompt_.value());
                }
                finalizeSlideLayer(r0, t0, g0, detailAlpha);
            }
        }
        drawGlassCapsuleButton(c, dl, describeCancel_, "Cancel", glassPress_.button(c, describeCancel_, describePanelPressKind_ == 1));
        {
            const auto nextState = glassPress_.button(c, describeNext_, describePanelPressKind_ == 6, ready);
            const float readyT = clampf(describeNextReady_, 0.f, 1.f);
            GlassButtonState visualNext = nextState;
            if (!ready) { visualNext.hovered = false; visualNext.pressed = false; visualNext.offset = {}; }
            visualNext.enabled = true;
            const Vec4 nextTint = readyT > 0.01f ? Vec4::hex(0x007aff, readyT) : Vec4{};
            drawGlassButtonFace(c, dl, describeNext_, visualNext, true, {}, nextTint, 0.5f + 0.5f * readyT);
            Vec4 disInk = tc.textPrimary; disInk.w *= 0.42f;
            Vec4 actInk = Vec4::hex(0xffffff);
            if (nextState.enabled && nextState.pressed) actInk.w *= 0.78f;
            const Vec4 nextInk = lerp4(disInk, actInk, readyT);
            const bool active = nextState.enabled && c.windowActive;
            putTextCmd(c, dl, describeSubmitted_ ? "Create" : "Next",
                       describeNext_.center().x + (active ? nextState.offset.x : 0.f),
                       describeNext_.center().y + (active ? nextState.offset.y : 0.f),
                       13.f, FontWeight::Regular, nextInk, 1, 2);
        }
    };
    describeSheet_.draw(light,out);
    describeSheet_.content={};
}
} // namespace safarium
