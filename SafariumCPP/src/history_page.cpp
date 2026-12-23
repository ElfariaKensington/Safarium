#include "safarium_app.hpp"
#include "SXPrivacyEngine.h"
#include <algorithm>
#include <cstdio>
#include <ctime>
#include <limits>
#include <unordered_set>

namespace safarium {
using namespace lg;
namespace {
std::tm localDate(double time) {
    std::tm date{};
    std::time_t seconds=0;
    if(std::isfinite(time) && time>=double(std::numeric_limits<std::time_t>::lowest()) &&
       time<double(std::numeric_limits<std::time_t>::max())) seconds=static_cast<std::time_t>(time);
#ifdef _WIN32
    localtime_s(&date,&seconds);
#else
    localtime_r(&seconds,&date);
#endif
    return date;
}
std::string dayKey(const std::tm& date) {
    char text[32];
    std::snprintf(text,sizeof(text),"%04d-%02d-%02d",date.tm_year+1900,date.tm_mon+1,date.tm_mday);
    return text;
}
std::string dayTitle(const std::tm& date) {
    constexpr const char* months[]={"January","February","March","April","May","June","July","August","September","October","November","December"};
    constexpr const char* weekdays[]={"Sunday","Monday","Tuesday","Wednesday","Thursday","Friday","Saturday"};
    return std::to_string(date.tm_mday)+" "+months[std::clamp(date.tm_mon,0,11)]+" "+
        std::to_string(date.tm_year+1900)+" "+weekdays[std::clamp(date.tm_wday,0,6)];
}
std::string trimmed(const std::string& value) {
    size_t start=value.find_first_not_of(" \t\r\n");
    return start==std::string::npos ? std::string{} : value.substr(start,value.find_last_not_of(" \t\r\n")-start+1);
}
std::string fittedMiddle(Renderer& renderer,const std::string& value,float width,float size) {
    auto fits=[&](const std::string& text) { return renderer.measureTextWidth(text,size,FontWeight::Regular)<=width; };
    if(fits(value)) return value;
    if(!fits("…")) return {};
    std::vector<size_t> boundaries{0};
    for(size_t i=1;i<value.size();++i) if((static_cast<unsigned char>(value[i])&0xc0)!=0x80) boundaries.push_back(i);
    boundaries.push_back(value.size());
    auto shorten=[&](size_t count){
        size_t leading=(count+1)/2, trailing=count/2;
        return value.substr(0,boundaries[leading])+"…"+value.substr(boundaries[boundaries.size()-trailing-1]);
    };
    size_t low=0, high=boundaries.size()-1;
    while(low+1<high) {
        size_t mid=(low+high)/2;
        if(fits(shorten(mid))) low=mid;
        else high=mid;
    }
    return shorten(low);
}
std::string urlFromId(const std::string& id) {
    return id.starts_with("url:")?id.substr(4):std::string{};
}
}

void SafariumApp::configureHistoryPage() {
    historyOutline_.config.showHeader=true;
    historyOutline_.config.headerHeight=26;
    historyOutline_.config.rowHeight=24;
    historyOutline_.config.indentationPerLevel=14;
    historyOutline_.config.intercellSpacingX=8;
    historyOutline_.config.alternatingRowBackgrounds=true;
    historyOutline_.config.allowsMultipleSelection=true;
    historyOutline_.config.allowsColumnResizing=true;
    historyOutline_.config.allowsColumnReordering=false;
    historyOutline_.config.cornerRadius=0;
    historyOutline_.config.hoverColor=Vec4{};
    historyOutline_.onActivate=[this](const auto& selection){openHistorySelection(selection,historyActivateNewTab_);};
    historyOutline_.onDelete=[this](const auto& selection){removeHistorySelection(selection);};
    historyOutline_.onContextMenu=[this](const auto& id,Vec2 point){openHistoryContextMenu(id,point);};
}

void SafariumApp::syncHistoryOutline() {
    auto today=dayKey(localDate(notificationTime()));
    auto query=trimmed(historySearchEdit_.text);
    if(historyOutlineRevision_==historyStore_.revision() && query==historyOutlineQuery_ && today==historyOutlineDay_) return;
    bool searchChanged=query!=historyOutlineQuery_;
    historyOutlineQuery_=query;
    historyOutlineDay_=today;
    historyOutlineRevision_=historyStore_.revision();
    std::vector<OutlineNode> groups;
    std::unordered_map<std::string,size_t> index;
    const auto results=historyStore_.search(query,historyStore_.entries().size());
    for(const auto& entry:results) {
        auto date=localDate(entry.lastVisitedUnix);
        auto key=dayKey(date);
        auto [it,inserted]=index.emplace(key,groups.size());
        if(inserted) {
            OutlineNode group;
            group.id="day:"+key;
            group.cells={key==today?"Last Visited Today":dayTitle(date),""};
            group.isGroup=true;
            group.height=26;
            if(!historyInitializedExpansion_) {
                group.initiallyExpanded=true;
                historyInitializedExpansion_=true;
            }
            groups.push_back(std::move(group));
        }
        auto& group=groups[it->second];
        auto title=trimmed(entry.title);
        group.children.push_back({"url:"+entry.url,{title.empty()?"(no title)":title,entry.url}});
    }
    for(auto& group:groups) {
        size_t count=group.children.size();
        group.cells[1]=std::to_string(count)+(count==1?" item":" items");
    }
    historyOutline_.setRoots(std::move(groups));
    if(!query.empty()) historyOutline_.expandAll();
    if(searchChanged) historyOutline_.setScrollOffsetY(0);
}

void SafariumApp::openHistorySelection(const std::vector<std::string>& ids,bool newTab) {
    if(ids.size()==1 && ids.front().starts_with("day:")) {
        historyOutline_.toggleExpanded(ids.front());
        return;
    }
    std::vector<std::string> urls;
    for(const auto& id:ids) if(auto url=urlFromId(id);!url.empty()) urls.push_back(std::move(url));
    for(size_t i=0;i<urls.size();++i) {
        if(newTab||i>0) {
            syncWebTabsSize();
            if(bar_.selected>=0&&bar_.selected<int(webTabs_.size()))
                openLinkInTab(webTabs_[bar_.selected].slotId,urls[i],true);
        } else navigateActiveTab(urls[i]);
    }
}

void SafariumApp::removeHistorySelection(const std::vector<std::string>& ids) {
    std::unordered_set<std::string> selected;
    for(const auto& id:ids) {
        if(auto url=urlFromId(id);!url.empty()) selected.insert(url);
        else for(const auto& group:historyOutline_.roots()) if(group.id==id) {
            for(const auto& child:group.children) selected.insert(urlFromId(child.id));
            break;
        }
    }
    std::vector<std::string> urls(selected.begin(),selected.end());
    if(!urls.empty()&&historyStore_.removeURLs(urls)) {
        profile_->suggestionUsage.removeURLs(urls);
        savedPagesChanged();
        syncHistoryOutline();
    }
}

void SafariumApp::openHistoryContextMenu(const std::string& id,Vec2 point) {
    historyContextId_=id;
    std::vector<ContextMenu::Item> items;
    if(id.starts_with("url:")) items={{"Open",1},{"Open in New Tab",2},{"Copy Address",3},{},{"Delete",4}};
    else if(id.starts_with("day:")) items={{"Delete All Items in Group",4}};
    if(!items.empty()) historyMenu_.open(point,std::move(items),vpW_,vpH_,true);
}

bool SafariumApp::historyPageInput(const InputEvent& ev) {
    using E=InputEvent;
    if(historyMenu_.isOpen()) {
        int action=historyMenu_.input(ev);
        if(action==1||action==2) openHistorySelection({historyContextId_},action==2);
        else if(action==3) setClipboardText(urlFromId(historyContextId_));
        else if(action==4) removeHistorySelection(historyOutline_.selectedRowIds());
        return true;
    }
    syncHistoryOutline();
    const Vec2 point{ev.x,ev.y};
    if(ev.type==E::KeyDown && historySearchFocused_) {
        if(ev.keyCode==KeyCode::Tab) {
            historySearchFocused_=false;
            historyOutline_.setFocused(true);
        } else {
            auto action=historySearchEdit_.handleKey(ev,time_);
            if(action==TextEditAction::Cancelled||action==TextEditAction::Submitted) historySearchFocused_=false;
        }
        return true;
    }
    if(ev.type==E::Cancel||ev.type==E::FocusLost) {
        historySearchClearPressed_=false;
    }
    if(ev.type==E::MouseDown) {
        historySearchClearPressed_=false;
        if(historySearchClear_.w>0&&historySearchClear_.contains(point)) {
            historySearchClearPressed_=true;
            return true;
        }
        if(historySearchRect_.contains(point)) {
            historySearchFocused_=true;
            historyOutline_.setFocused(false);
            historySearchEdit_.handleMouseDown(ev.x,ev.clickCount,ev.shift,time_);
            return true;
        }
        historySearchFocused_=false;
        if(historyClearBtnRect_.contains(point)&&!historyStore_.entries().empty()) {
            historyClearPressed_=true;
            return true;
        }
    }
    if(ev.type==E::MouseUp&&historySearchClearPressed_) {
        historySearchClearPressed_=false;
        if(historySearchClear_.w>0&&historySearchClear_.contains(point)) {
            historySearchEdit_.setText("");
            historySearchFocused_=true;
            historyOutline_.setFocused(false);
        }
        return true;
    }
    if(ev.type==E::MouseUp&&historyClearPressed_) {
        historyClearPressed_=false;
        if(historyClearBtnRect_.contains(point)&&!historyStore_.entries().empty()) setClearHistorySheetOpen(true);
        return true;
    }
    if(ev.type==E::MouseMove&&historySearchEdit_.mouseSelecting) {
        historySearchEdit_.handleMouseDrag(ev.x,time_);
        return true;
    }
    if(ev.type==E::MouseUp) historySearchEdit_.handleMouseUp();
    if(ev.type==E::Scroll&&historyOutline_.frame.contains(point)) {
        auto scroll=ev;
        if(!scroll.precise) scroll.dy*=24;
        historyOutline_.input(scroll);
        return true;
    }
    if(ev.type==E::KeyDown&&ev.keyCode==KeyCode::Tab&&historyOutline_.focused()) {
        historyOutline_.setFocused(false);
        historySearchFocused_=true;
        historySearchEdit_.selectAll(time_);
        return true;
    }
    auto event=ev;
    historyActivateNewTab_=ev.type==E::MouseDown&&ev.clickCount>=2&&(ev.cmd||ev.ctrl);
    if(historyActivateNewTab_) event.cmd=event.ctrl=false;
    bool handled=historyOutline_.input(event);
    historyActivateNewTab_=false;
    return handled;
}

void SafariumApp::drawHistoryPage(const ElementContext& ctx,DrawList& out,Renderer& renderer,const ThemeColors& tc) {
    syncHistoryOutline();
    const Rect cb=contentBounds();
    const float top=pageTop();
    const Vec4 clip{cb.x,top,cb.w,std::max(0.f,vpH_-top)};
    const auto bg=Vec4::hex(ctx.darkMode?0x1c1c1e:0xffffff);
    out.backdropRects.push_back(makeRectCmd(ctx,{cb.x,0,cb.w,vpH_},0,bg));
    const float center=top+28;
    putTextCmd(ctx,out,"History",cb.x+20,center,26,FontWeight::Bold,
        ctx.darkMode?Vec4::hex(0xffffff,.95f):Vec4::hex(0x1a1a1a),0,1,clip);

    historySearchRect_={cb.right()-210,center-12,190,24};
    historyClearBtnRect_={historySearchRect_.x-122,center-12,112,24};
    const bool enabled=!historyStore_.entries().empty();
    auto button=ctx.darkMode?Vec4::hex(0xffffff,.12f):Vec4::hex(0xebebeb);
    if(historyClearPressed_&&historyClearBtnRect_.contains(ctx.mouse)) button=tc.borderedClicked;
    auto text=ctx.darkMode?Vec4::hex(0xffffff,.92f):Vec4::hex(0x242424);
    if(!enabled) text.w*=.42f;
    drawPushButton(ctx,out,historyClearBtnRect_,"Clear History...",button,text,clip,false,12);

    TextFieldConfig cfg;
    cfg.useGlassSurface=true;
    cfg.cornerRadius=12.f;
    cfg.showFocusRing=false;
    cfg.fontSize=12.5f;
    cfg.fontWeight=FontWeight::Regular;
    cfg.padX=8;
    historySearchClear_=drawTextField(ctx,out,renderer,tc,historySearchRect_,historySearchEdit_,"Search",
        historySearchFocused_,clip,-1,12,-1,-1,1,false,"sf:magnifyingglass",&cfg);
    Rect frame{cb.x,top+54,cb.w,std::max(0.f,vpH_-top-54)};
    auto& config=historyOutline_.config;
    config.backgroundColor=bg;
    config.dividerColor=ctx.darkMode?Vec4::hex(0xffffff,.12f):Vec4::hex(0,.12f);
    config.headerBackgroundColor=bg;
    config.textColor=tc.textPrimary;
    config.headerTextColor=tc.textSecondary;
    config.selectionColor=tc.accentBlue;
    const float width=std::max(420.f,frame.w);
    if(historyOutline_.columns().empty()||std::fabs(historyOutlineWidth_-width)>12) {
        const float website=std::max(240.f,std::floor(width*.56f));
        const float address=std::max(180.f,width-website-8.f);
        historyOutline_.setColumns({{"Website","Website",website,240,0,true,false},
                                   {"Address","Address",address,180,0,true,false}});
        historyOutlineWidth_=width;
    }
    historyOutline_.customCellRenderer=[this,tc](const TableCellDrawContext& cell,const ElementContext& c,DrawList& dl,Renderer& r){
        Rect textRect=cell.cellRect;
        Vec4 ink=cell.selected?Vec4::hex(0xffffff):cell.columnIndex==0?tc.textPrimary:tc.textSecondary;
        float size=cell.columnIndex==0?13.f:12.5f;
        if(cell.columnIndex==0) {
            Rect icon{textRect.x+2,textRect.center().y-8,16,16};
            Image image;
            if(!cell.isGroup) {
                auto host=BrowserSettingsStore::normalizeHost(urlFromId(cell.rowId));
                auto found=images_.find("ico:"+host);
                if(found!=images_.end()) image=found->second;
            }
            if(image) {
                ImageStyle style;style.layer=ImageLayer::Main;style.scale=ImageScale::Fit;style.radius=3;
                dl.drawImage(image,icon,style);
            } else putTextCmd(c,dl,cell.isGroup?"sf:clock":"sf:globe",icon.center().x,icon.center().y,13,
                 FontWeight::Regular,cell.selected?Vec4::hex(0xffffff):tc.textSecondary,1,1);
            textRect.x+=25;textRect.w-=25;
        } else { textRect.x+=4;textRect.w-=10; }
        auto label=fittedMiddle(r,cell.text,textRect.w,size);
        putTextCmd(c,dl,label,textRect.x,textRect.center().y,size,FontWeight::Regular,ink,0,1,
                   {textRect.x,textRect.y,textRect.w,textRect.h});
    };
    historyOutline_.draw(ctx,out,renderer,frame);
    if(historyOutline_.roots().empty()) putTextCmd(ctx,out,historyOutlineQuery_.empty()?"No Browsing History":"No Matching History",
         frame.center().x,frame.center().y-20,15,FontWeight::Medium,tc.textSecondary,1,1,clip);
}

void SafariumApp::confirmClearHistory() {
    const auto cutoff=HistoryStore::cutoffForRange(static_cast<ClearHistoryRange>(clearHistoryRangeIdx_));
    historyStore_.clearSince(cutoff);
    if(cutoff<=0) {
        profile_->suggestionUsage.clearAll();
        sx::privacy::SXPrivacyEngine::Shared().ResetNormalHTTPState();
    } else {
        profile_->suggestionUsage.removeEntries(cutoff);
    }
    privacyEngine_.clearReport(cutoff);
    savedPagesChanged();
    setClearHistorySheetOpen(false);
    clearWebsiteData([](bool){});
}

bool SafariumApp::clearHistoryInput(const InputEvent& ev) {
    ElementContext ctx{};
    ctx.vpW=vpW_;ctx.vpH=vpH_;ctx.mouse=mouse_;ctx.time=time_;
    ctx.darkMode=darkMode_;ctx.windowActive=bar_.active();
    if(clearHistoryRangePopup_.isOpen()) { clearHistoryRangePopup_.input(ev,ctx); return true; }
    if(ev.type==InputEvent::KeyDown&&(ev.keyCode==KeyCode::Return||ev.keyCode==KeyCode::KeypadEnter)) {
        confirmClearHistory();return true;
    }
    if(clearHistoryRangePopup_.input(ev,ctx)) return true;
    const auto sh=clearHistorySheet_.frame();
    Rect help{sh.x+20,sh.bottom()-40,24,24};
    Rect clear{sh.right()-128,sh.bottom()-40,108,24};
    Rect cancel{clear.x-88,clear.y,78,24};
    if(ev.type==InputEvent::KeyDown) {
        if(ev.keyCode==KeyCode::Return||ev.keyCode==KeyCode::KeypadEnter) { confirmClearHistory();return true; }
        if(ev.keyCode==KeyCode::Escape) {setClearHistorySheetOpen(false);return true;}
    }
    if(ev.type==InputEvent::MouseDown) {
        const Vec2 point{ev.x,ev.y};
        clearHistoryPressed_=help.contains(point)?1:cancel.contains(point)?2:clear.contains(point)?3:0;
    }
    if(ev.type==InputEvent::MouseUp) {
        const Vec2 point{ev.x,ev.y};
        int pressed=std::exchange(clearHistoryPressed_,0);
        if(pressed==1&&help.contains(point)) {
            AlertOptions info;
            info.headline="Clear History";
            info.informativeText="Choose a time range to remove visited websites from your " + settingsStore_.data().effectiveAppName() + " browsing history along with related cookies and cached website data.";
            info.actions={{1,"OK",AlertActionRole::Default}};
            clearHistoryHelpAlert_.present(std::move(info),[](AlertResult){});
        } else if(pressed==2&&cancel.contains(point)) setClearHistorySheetOpen(false);
        else if(pressed==3&&clear.contains(point)) confirmClearHistory();
    }
    clearHistorySheet_.input(ev);
    return true;
}
} // namespace safarium
