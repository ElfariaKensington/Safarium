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
    describeCategory_=-1;describeSubmitted_=false;describeError_.clear();describeExamples_.clear();
    describePrompt_.setValue("");
    describePrompt_.overlay=true;
    describePrompt_.config.useGlassSurface=false;
    describePrompt_.config.cornerRadius=-1.f;
    describePrompt_.config.fontSize=13.5f;
    describePrompt_.config.lineHeight=19.f;
    describePrompt_.config.padX=15.f;
    describePrompt_.config.padY=8.5f;
    describePrompt_.config.fillColor=Vec4::rgba(0.f,0.f,0.f,0.045f);
    describePrompt_.config.borderColor=Vec4{};
    describePrompt_.config.borderWidth=0.f;
    describePrompt_.config.focusBorderColor=Vec4::rgba(0.24f,0.55f,0.96f,0.58f);
    describePrompt_.config.focusBorderWidth=0.9f;
    describePrompt_.config.focusHaloWidth=3.0f;
    describePrompt_.config.focusHaloColor=Vec4::rgba(0.35f,0.64f,0.98f,0.55f);
    describePrompt_.config.showFocusRing=true;
    describePrompt_.config.textColor=Vec4::hex(0x1a1a1a);
    describePrompt_.config.placeholderColor=Vec4::hex(0x808080);
    describePrompt_.placeholder="Describe something else…";
    describeSheet_.size={382,590};
    describeSheet_.drawGlassBacking=false;
    describeSheet_.verticalAlignment=0.50f;
    describeSheet_.style.cornerRadius=24.f;
    describeSheet_.style.fillColor=Vec4::hex(0xfbfbfb);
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
    ControlState editSt{}, saveSt{};
    editSt.hovered = describedBannerEdit_.contains(c.mouse);
    editSt.pressed = editSt.hovered && describeBannerPress_ == 2;
    saveSt.hovered = describedBannerSave_.contains(c.mouse);
    saveSt.pressed = saveSt.hovered && describeBannerPress_ == 1;
    drawPushButton(c,out,describedBannerEdit_,"Edit",tc.borderedIdle,tc.textPrimary,{},false,14,nullptr,editSt);
    drawPushButton(c,out,describedBannerSave_,describedInstallResult_?"Saving…":"Save",tc.accentBlue,Vec4::hex(0xffffff),{},false,14,nullptr,saveSt);
}
bool SafariumApp::describePanelInput(const InputEvent& e) {
    if(!describeSheet_.isOpen())return false;
    Vec2 point{e.x,e.y};
    auto cancel=[&] {
        if(describedGeneration_)describedGeneration_->cancel();
        describedGeneration_.reset();describedResult_.reset();describePrompt_.blur();
        describeSheet_.dismiss();
    };
    if(e.type==InputEvent::KeyDown&&e.keyCode==KeyCode::Escape){cancel();return true;}
    if(e.type==InputEvent::KeyDown&&e.keyCode==KeyCode::Return&&!describedGeneration_&&nonempty(describePrompt_.value())){
        describeSubmitted_=true;describePrompt_.blur();
        beginDescribedGeneration(describePrompt_.value(),false);
        return true;
    }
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
        if(!describeSubmitted_&&describeCategory_>=0)for(size_t i=0;i<describeExamples_.size();++i)
            if(describeExampleRects_[i].contains(point)){ describePanelPressKind_ = 5; describePanelPressIndex_ = int(i); return true; }
        if(describeNext_.contains(point)&&nonempty(describePrompt_.value())){ describePanelPressKind_ = 6; return true; }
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
            else { describeCategory_=-1; describePrompt_.setValue(""); }
            return true;
        }
        if(kind == 4 && !describeSubmitted_ && describeCategory_<0 && idx>=0 && idx<int(categories.size()) &&
           describeCategoryRects_[idx].contains(point)) {
            describeCategory_=idx; describeExamples_=categories[idx].prompts; describePrompt_.setValue(""); describePrompt_.blur(); return true;
        }
        if(kind == 5 && !describeSubmitted_ && describeCategory_>=0 && idx>=0 && idx<int(describeExamples_.size()) &&
           describeExampleRects_[idx].contains(point)) {
            describePrompt_.setValue(describeExamples_[idx]); describePrompt_.blur(); return true;
        }
        if(kind == 6 && describeNext_.contains(point) && nonempty(describePrompt_.value())) {
            describeSubmitted_=true; describePrompt_.blur();
            beginDescribedGeneration(describePrompt_.value(),false);
            return true;
        }
        return true;
    }
    if(!describedGeneration_)describePrompt_.input(e,time_);
    return describeSheet_.input(e);
}

void SafariumApp::drawDescribePanel(const ElementContext& ctx,DrawList& out,Renderer& renderer) {
    if(!describeSheet_.isRendered())return;
    auto light=ctx;light.darkMode=false;
    auto tc=makeThemeColors(false);
    describeSheet_.margin=std::max(8.f,std::min(52.f,(ctx.vpH-describeSheet_.size.y)*.5f));
    describeSheet_.content=[&](const ElementContext& c,DrawList& dl,Rect r,ControlState){
        const auto ink=Vec4::hex(0x1a1a1a),secondary=Vec4::hex(0x616161);
        const Vec4 clipR{r.x,r.y,r.w,r.h};
        auto fill=[&](Rect rect,float radius,Vec4 color,Vec4 border={},float stroke=0){
            dl.uiOverlayRects.push_back(makeRectCmd(c,rect,radius,color,border,stroke,{},0,0,clipR));
        };
        auto text=[&](const std::string& value,float x,float y,float size,FontWeight weight,Vec4 color,int align=0){
            putTextCmd(c,dl,value,x,y,size,weight,color,align,2,clipR);
        };
        auto drawFocusCapsule=[&](Rect outer,float radius,bool focused){
            if(focused) fill(outer,radius,{},Vec4::rgba(.35f,.64f,.98f,.55f),3.f);
        };
        // Exact DescribeExtensionView.swift card fill, border, clean sheet elevation shadow, and footer hairline.
        dl.uiOverlayRects.push_back(makeRectCmd(
            c, r, 24.f, Vec4::hex(0xfbfbfb), Vec4::rgba(0,0,0,.10f), .75f,
            Vec4::rgba(0,0,0,.14f), 18.f, 6.f));
        describeCategoryRects_={};describeExampleRects_={};describeBack_=describeSettingsButton_={};
        const float footerTop=r.bottom()-60.75f;
        fill({r.x,footerTop,r.w,.75f},0,Vec4::rgba(0,0,0,.08f));
        const float footer=r.bottom()-46.f;
        describeNext_={r.right()-94.f,footer,74.f,30.f};describeCancel_={describeNext_.x-83.f,footer,74.f,30.f};
        float x=r.x+28.f,w=r.w-56.f,y=r.y+30.f;
        if(describeSubmitted_||describeCategory_>=0) {
            describeBack_={r.x+22.f,r.y+16.f,36.f,36.f};
            fill(describeBack_,18.f,describeBack_.contains(c.mouse)&&!describedGeneration_?Vec4::rgba(0,0,0,.06f):Vec4{},Vec4::rgba(0,0,0,.11f),1.f);
            text("sf:chevron.left",describeBack_.center().x,describeBack_.center().y,13.5f,FontWeight::Semibold,
                 describedGeneration_?Vec4::rgba(0,0,0,.28f):Vec4::hex(0x242424),1);
        }
        if(describeSubmitted_){
            text("Describe an Extension",r.center().x,r.y+34.f,13.5f,FontWeight::Semibold,ink,1);
            Rect fieldBox{r.x+22.f,r.y+72.f,r.w-44.f,104.f};
            describePrompt_.config.useGlassSurface=false;
            describePrompt_.config.cornerRadius=17.5f;
            describePrompt_.config.padX=13.f;
            describePrompt_.config.padY=9.f;
            describePrompt_.config.fillColor=Vec4::rgba(0.f,0.f,0.f,0.035f);
            describePrompt_.config.borderColor=Vec4::rgba(0.f,0.f,0.f,0.11f);
            describePrompt_.config.borderWidth=1.f;
            describePrompt_.config.focusBorderColor=Vec4::rgba(0.f,0.48f,1.f,0.55f);
            describePrompt_.config.focusBorderWidth=2.f;
            describePrompt_.config.focusHaloWidth=0.f;
            describePrompt_.frame=fieldBox;
            describePrompt_.placeholder="Description";
            describePrompt_.draw(c,dl,renderer);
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
                const auto before=dl.glassOverlay.size();
                drawGlassButton(c,dl,describeSettingsButton_,"AI Settings…",{},GlassVariant::ControlPill,{},ink,{},true);
                safarium::applyGlassButtonWhiteTint(c,dl,before,true);
            }
        }else if(describeCategory_<0){
            text("Describe an Extension",x,y+12.f,23.f,FontWeight::Bold,ink);
            text("Create an extension to customize or",x,y+43.f,15.f,FontWeight::Regular,Vec4::hex(0x5e5e5e));
            text("add to any webpage you visit.",x,y+63.f,15.f,FontWeight::Regular,Vec4::hex(0x5e5e5e));
            y+=92.f;
            for(size_t i=0;i<categories.size();++i) {
                const auto& category=categories[i];Rect row{x,y,w,74.f};describeCategoryRects_[i]=row;
                fill(row,15.f,row.contains(c.mouse)?Vec4::rgba(0,0,0,.062f):Vec4::rgba(0,0,0,.045f));
                text(category.symbol,row.x+32.f,row.center().y,category.iconSize,FontWeight::Medium,category.color,1);
                text(category.title,row.x+62.f,row.y+19.f,14.5f,FontWeight::Semibold,ink);
                text(category.subtitle1,row.x+62.f,row.y+38.f,12.5f,FontWeight::Regular,secondary);
                text(category.subtitle2,row.x+62.f,row.y+54.f,12.5f,FontWeight::Regular,secondary);
                text("sf:chevron.right",row.right()-16.f,row.center().y,11.f,FontWeight::Regular,Vec4::rgba(0,0,0,.30f),1);
                y+=84.f;
            }
            Rect outer{r.x+25.5f,y+8.f,r.w-51.f,41.f};
            describePrompt_.config.useGlassSurface=false;
            describePrompt_.config.cornerRadius=-1.f;
            describePrompt_.config.padX=15.f;
            describePrompt_.config.padY=8.5f;
            describePrompt_.config.fillColor=Vec4::rgba(0.f,0.f,0.f,0.045f);
            describePrompt_.config.borderColor=Vec4{};
            describePrompt_.config.borderWidth=0.f;
            describePrompt_.config.focusBorderColor=Vec4::rgba(0.24f,0.55f,0.96f,0.58f);
            describePrompt_.config.focusBorderWidth=0.9f;
            describePrompt_.config.focusHaloWidth=3.0f;
            describePrompt_.config.focusHaloColor=Vec4::rgba(0.35f,0.64f,0.98f,0.55f);
            describePrompt_.frame=outer.inset(2.5f);
            describePrompt_.placeholder="Describe something else…";
            describePrompt_.draw(c,dl,renderer);
        }else{
            const auto& category=categories[describeCategory_];y=r.y+70.f;
            text(category.symbol,x+18.f,y+18.f,36.f,FontWeight::Medium,category.color,1);
            text(category.title,x,y+60.f,23.f,FontWeight::Bold,ink);
            text(category.detailSubtitle1,x,y+89.f,15.5f,FontWeight::Regular,secondary);
            if(category.detailSubtitle2[0]) { text(category.detailSubtitle2,x,y+109.f,15.5f,FontWeight::Regular,secondary); y+=132.f; }
            else y+=112.f;
            int selectedExample=-1;
            if(!describePrompt_.state().focused) for(size_t i=0;i<describeExamples_.size();++i)
                if(describePrompt_.value()==describeExamples_[i]) selectedExample=int(i);
            for(size_t i=0;i<describeExamples_.size();++i) {
                auto lines=wrap(renderer,describeExamples_[i],w-30.f,13.5f);
                float height=std::max(41.f,19.f*lines.size()+21.f);
                Rect outer{r.x+25.5f,y,r.w-51.f,height};describeExampleRects_[i]=outer;
                bool selected=selectedExample==int(i);
                bool hovered=outer.contains(c.mouse);
                drawFocusCapsule(outer,20.f,selected);
                Rect inner=outer.inset(2.5f);
                fill(inner,17.5f,selected?Vec4::rgba(0,0,0,.035f):(hovered?Vec4::rgba(0,0,0,.055f):Vec4::rgba(0,0,0,.045f)),
                     selected?Vec4::rgba(.24f,.55f,.96f,.58f):Vec4{},selected?.9f:0.f);
                Vec4 rowInk=(selectedExample>=0&&!selected)?Vec4::hex(0x5c5c5c):Vec4::hex(0x1c1c1c);
                float yy=inner.y+inner.h*.5f-(float(lines.size()-1)*19.f)*.5f;
                for(auto& line:lines){text(line,inner.x+15.f,yy,13.5f,FontWeight::Regular,rowInk);yy+=19.f;}
                y+=height+6.f;
            }
            Rect outer{r.x+25.5f,std::min(y+12.f,footerTop-54.f),r.w-51.f,41.f};
            describePrompt_.config.useGlassSurface=false;
            describePrompt_.config.cornerRadius=-1.f;
            describePrompt_.config.padX=15.f;
            describePrompt_.config.padY=8.5f;
            describePrompt_.config.fillColor=Vec4::rgba(0.f,0.f,0.f,0.045f);
            describePrompt_.config.borderColor=Vec4{};
            describePrompt_.config.borderWidth=0.f;
            describePrompt_.config.focusBorderColor=Vec4::rgba(0.24f,0.55f,0.96f,0.58f);
            describePrompt_.config.focusBorderWidth=0.9f;
            describePrompt_.config.focusHaloWidth=3.0f;
            describePrompt_.config.focusHaloColor=Vec4::rgba(0.35f,0.64f,0.98f,0.55f);
            describePrompt_.frame=outer.inset(2.5f);
            describePrompt_.placeholder="Describe something else…";
            describePrompt_.draw(c,dl,renderer);
        }
        const bool ready=!describedGeneration_&&nonempty(describePrompt_.value());
        fill(describeCancel_,15.f,describeCancel_.contains(c.mouse)?Vec4::rgba(0,0,0,.11f):Vec4::rgba(0,0,0,.08f));
        fill(describeNext_,15.f,ready?Vec4::hex(0x007aff):Vec4::rgba(0,0,0,.036f));
        text("Cancel",describeCancel_.center().x,describeCancel_.center().y,13.5f,FontWeight::Medium,ink,1);
        text(describeSubmitted_?"Create":"Next",describeNext_.center().x,describeNext_.center().y,13.5f,FontWeight::Medium,
             ready?Vec4::hex(0xffffff):Vec4::rgba(0,0,0,.24f),1);
    };
    describeSheet_.draw(light,out);
    describeSheet_.content={};
}
} // namespace safarium
