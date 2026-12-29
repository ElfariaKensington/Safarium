#include "mock_browser.hpp"
#include "mock_presets.hpp"
#include "json_lite.hpp"
#include "elements.hpp"
#include <algorithm>
#include <chrono>
#include <cmath>

namespace safarium {
namespace {
using namespace lg;
using Clock=std::chrono::steady_clock;
Vec4 color(const Json& val) {
    const auto& a=val.aval;
    return a.size()>=4?Vec4::rgba(a[0].asDouble(),a[1].asDouble(),a[2].asDouble(),a[3].asDouble()):Vec4::hex(0xffffff);
}
Json preset(std::string url) {
    static const auto pages=[] {Json r;Json::parse(mockPresets,r);return r;}();
    auto lower=url;for(char& ch:lower)ch=char(std::tolower(static_cast<unsigned char>(ch)));
    const std::array<const char*,5> sites={"gemini","apple.com","youtube","stripe","ycombinator"};
    for(size_t i=0;i<sites.size();++i)if(lower.find(sites[i])!=std::string::npos)return pages.aval[i];
    auto p=pages.aval[0];
    const auto host=BrowserSettingsStore::extractHost(url);
    p["urlString"]=url;p["title"]=host;p["heroTitle"]=host;
    p["heroSubtitle"]="Loaded "+url+" in Phase 1 MockBrowserEngine. Ready for live Chromium swap via BrowserCore.";
    p["heroHeight"]=360;p["heroTextLight"]=true;
    auto hue=float(std::hash<std::string>{}(host)%360)/60.f;
    const float v=.36f,s=.62f,c=v*s,x=c*(1-std::abs(std::fmod(hue,2.f)-1)),m=v-c;
    const std::array<Vec4,6> hues{{{c,x,0,1},{x,c,0,1},{0,c,x,1},{0,x,c,1},{x,0,c,1},{c,0,x,1}}};
    auto rgb=hues[std::clamp(int(hue),0,5)];rgb.x+=m;rgb.y+=m;rgb.z+=m;
    auto encode=[](Vec4 v){Json a=Json::array();for(auto f:{v.x,v.y,v.z,v.w})a.push(double(f));return a;};
    auto gradient=Json::array();gradient.push(encode(rgb));gradient.push(encode({rgb.x*.72f,rgb.y*.72f,rgb.z*.72f,1}));p["heroColors"]=gradient;
    p["accentColor"]=encode(rgb);p["bodyBackground"]=encode({.97,.97,.98,1});p["bodyTextColor"]=encode({.12,.13,.16,1});
    p["cardBackground"]=encode(Vec4::hex(0xffffff));
    Json sections;
    Json::parse(R"([["Interactive Navigation","Back, Forward, Reload, URL bar editing, and real top-edge 3pt pixel sampling all run live on this tab.","Phase 1"],["Switch Test Surfaces","Use the quick pills above or the Sidebar to test Dark Navy, Pure White, Crimson Red, Warm Cream, Gradient, and Start Page.","Demo"]])",sections);
    p["sections"]=sections;return p;
}
class MockTab final:public WebTab {
public:
    MockTab(std::string url,int w,int h,WebTabCallbacks callbacks):width_(w),height_(h),callbacks_(std::move(callbacks)) {navigate(url);}
    void setCallbacks(WebTabCallbacks callbacks)override{callbacks_=std::move(callbacks);}
    void navigate(const std::string& url, bool = true)override{
        if(index_+1<int(history_.size()))history_.resize(index_+1);
        if(index_<0||history_[index_]!=url){history_.push_back(url);index_=int(history_.size())-1;}
        begin();
    }
    void goBack()override{if(index_>0){--index_;begin();}}
    void goForward()override{if(index_+1<int(history_.size())){++index_;begin();}}
    bool reload(bool=false)override{begin();return true;}
    void stop()override{if(loading_){loading_=false;state();}}
    void resize(int w,int h,float)override{width_=w;height_=h;metrics();}
    bool consumeFrame(Image&)override{expirePageRequests();return false;}
    float framePixelStdDev()const override{return 0;}
    bool drawNativePage(const ElementContext& ctx,DrawList& out,Renderer& renderer,Rect viewport)override {
        expirePageRequests();
        const float factor=zoom_*scale_,scroll=scroll_;
        const float docW=std::max(200.f,viewport.w/factor);
        const float contentW=std::max(100.f,std::min(docW-96,860.f));
        const float x=(docW-contentW)/2;
        Vec4 clip{viewport.x,viewport.y,viewport.w,viewport.h};
        auto transform=[&](Rect r){return Rect{viewport.x+r.x*factor,viewport.y+(r.y-scroll)*factor,r.w*factor,r.h*factor};};
        auto shape=[&](Rect r,float radius,Vec4 fill,Vec4 border={},float stroke=0){
            auto screen=transform(r);out.uiMainRects.push_back(makeRectCmd(ctx,screen,radius*factor,fill,border,stroke*factor,{},0,0,clip));
        };
        auto label=[&](std::string text,float xx,float yy,float size,FontWeight weight,Vec4 ink){
            putTextCmd(ctx,out,text,viewport.x+xx*factor,viewport.y+(yy-scroll)*factor,size,weight,ink,0,1,clip,factor);
        };
        auto lines=[&](std::string text,float xx,float yy,float size,float maxWidth,Vec4 ink) {
            while(!text.empty()){
                size_t n=text.size();
                while(renderer.measureTextWidth(text.substr(0,n),size,FontWeight::Regular)>maxWidth){
                    auto end=text.rfind(' ',n-1);if(end==std::string::npos||end==0)break;n=end;
                }
                label(text.substr(0,n),xx,yy,size,FontWeight::Regular,ink);
                text.erase(0,std::min(text.size(),n+(n<text.size()&&text[n]==' ')));yy+=size*1.2f;
            }
        };
        const float hero=page_.get("heroHeight").asDouble(360);
        shape({0,0,docW,hero+920},0,color(page_.get("bodyBackground")));
        const auto& colors=page_.get("heroColors").aval;
        Vec4 first=color(colors.empty()?Json{}:colors.front()),last=color(colors.empty()?Json{}:colors.back());
        const bool horizontal=page_.get("gradient").asString()=="horizontal";
        constexpr int bands=96;
        for(int i=0;i<bands;++i){
            auto ink=lerp4(first,last,(i+.5f)/bands);
            shape(horizontal?Rect{docW*i/bands,0,docW/bands+.4f,hero}:Rect{0,hero*i/bands,docW,hero/bands+.4f},0,ink);
        }
        const bool light=page_.get("heroTextLight").asBool();
        auto heroInk=light?Vec4::hex(0xffffff,.96f):Vec4::rgba(.09,.10,.12,1);
        auto sub=light?Vec4::hex(0xffffff,.78f):Vec4::rgba(.28,.30,.34,1);
        auto badge=page_.get("title").sval;for(auto& ch:badge)ch=char(std::toupper(static_cast<unsigned char>(ch)));
        label(badge,x,101,11.5f,FontWeight::Bold,sub);
        label(page_.get("heroTitle").sval,x,145,38,FontWeight::Bold,heroInk);
        lines(page_.get("heroSubtitle").sval,x,188,16,std::min(contentW,680.f),sub);
        float linkX=x;links_.clear();
        for(auto& link:page_.get("quickLinks").aval){
            if(link.aval.size()<2)continue;
            float w=renderer.measureTextWidth(link.aval[0].sval,13,FontWeight::Medium)+26;
            if(linkX+w>x+contentW)break;
            Rect r{linkX,262,w,34};shape(r,17,light?Vec4::hex(0xffffff,.18f):Vec4::hex(0,.07f),light?Vec4::hex(0xffffff,.28f):Vec4::hex(0,.1f),.5f);
            label(link.aval[0].sval,linkX+13,279,13,FontWeight::Medium,heroInk);
            auto screen=transform(r);links_.push_back({{screen.x-viewport.x,screen.y-viewport.y,screen.w,screen.h},link.aval[1].sval});
            linkX+=w+10;
        }
        float y=hero+42;
        auto body=color(page_.get("bodyTextColor"));
        for(auto& section:page_.get("sections").aval){
            if(section.aval.size()<3)continue;
            shape({x,y,contentW,156},18,color(page_.get("cardBackground")),{body.x,body.y,body.z,.1f},.5f);
            auto tag=section.aval[2].sval;for(auto& ch:tag)ch=char(std::toupper(static_cast<unsigned char>(ch)));
            label(tag,x+24,y+28,11,FontWeight::Bold,color(page_.get("accentColor")));
            label(section.aval[0].sval,x+24,y+55,20,FontWeight::Semibold,body);
            auto muted=body;muted.w*=.78f;
            lines(section.aval[1].sval,x+24,y+84,14.5f,contentW-48,muted);y+=178;
        }
        return true;
    }
    void sendMouseMove(int,int,bool,uint32_t)override{}
    void sendMouseClick(int x,int y,int button,bool up,int,uint32_t=0)override{
        if(button!=0||!up)return;
        for(const auto& [r,url]:links_)if(r.contains({float(x),float(y)})){navigate(url);return;}
    }
    void sendMouseWheel(int,int,int,int dy)override{scroll_=std::clamp(scroll_-dy/(zoom_*scale_),0.f,maxScroll());metrics();}
    void sendKeyEvent(int key,uint32_t,bool down,uint32_t,int)override{
        if(down){if(key==lg::KeyCode::DownArrow)sendMouseWheel(0,0,0,-40);if(key==lg::KeyCode::UpArrow)sendMouseWheel(0,0,0,40);}
    }
    void sendCharEvent(uint32_t,uint32_t)override{}
    void setZoomFactor(float factor)override{zoom_=std::clamp(factor,.25f,5.f);metrics();}
    void setPageScale(float factor)override{scale_=std::clamp(factor,1.f,5.f);metrics();}
    void sendPinch(WebPinchPhase phase,float,float,float factor,WebPinchRoute)override{if(phase==WebPinchPhase::Update)setPageScale(scale_*factor);}
    void requestPageInfo(const std::string& method,const Json& args,std::function<void(Json)> done,RequestScope)override {
        Json value;
        if(method=="Page.getLayoutMetrics"){
            value["cssVisualViewport"]["scale"]=double(scale_);
            value["cssVisualViewport"]["pageY"]=double(scroll_);
            value["cssVisualViewport"]["clientWidth"]=double(width_/(zoom_*scale_));
            value["cssVisualViewport"]["clientHeight"]=double(height_/(zoom_*scale_));
            value["cssContentSize"]["width"]=double(width_/(zoom_*scale_));
            value["cssContentSize"]["height"]=page_.get("heroHeight").asDouble(360)+920;
        }else if(method=="Page.getNavigationHistory" || method=="Safarium.getNavigationHistory"){
            value["currentIndex"]=index_;Json entries=Json::array();
            for(size_t i=0;i<history_.size();++i){Json entry;entry["index"]=int(i);entry["id"]=int(i+1);entry["url"]=history_[i];entry["title"]=preset(history_[i]).get("title").sval;entries.push(entry);}
            value["entries"]=std::move(entries);
        }else if(method=="Runtime.evaluate"){
            const auto expr=args.get("expression").asString();
            if(expr.find("findReaderCandidate")!=std::string::npos){
                const std::string url=(index_>=0&&index_<int(history_.size()))?history_[index_]:"";
                const bool nonArticle=url.find("/search")!=std::string::npos||url.find("/login")!=std::string::npos||
                                      url.find("youtube.com")!=std::string::npos;
                const auto& sections=page_.get("sections");
                const bool readable=!nonArticle&&sections.isArray()&&sections.aval.size()>=2;
                value["result"]["value"]=readable;
            }
        }
        if(done)done(std::move(value));
    }
    void expirePageRequests()override{
        if(!loading_||Clock::now()<ready_)return;
        loading_=false;
        if(callbacks_.onTitleChange)callbacks_.onTitleChange(page_.get("title").sval);
        if(callbacks_.onAddressChange)callbacks_.onAddressChange(history_[index_]);
        if(callbacks_.onLoadEnd)callbacks_.onLoadEnd(200);
        if(callbacks_.onLoadingProgress)callbacks_.onLoadingProgress(1);
        state();metrics();
    }
    void setColorScheme(bool)override{}
    void setAudioMuted(bool m)override{muted_=m;}
    bool isAudioMuted()const override{return muted_;}
    PagePrivacy pagePrivacy()const override{return {};}
    void printPage()override{}
    void viewPageSource()override{}
    void getPageSource(std::function<void(std::string)> done)override{if(done)done("<!doctype html><title>"+page_.get("title").sval+"</title>");}
    void printToPdf(const std::string& path,std::function<void(const std::string&,bool)> done)override{if(done)done(path,false);}
    void respondToJsDialog(bool,const std::string&)override{}
    void respondToFileDialog(const std::vector<std::string>&)override{}
    void copySelection()override{}
    void pasteClipboard()override{}
    void cutSelection()override{}
    void selectAll()override{}
    void undo()override{}
    void redo()override{}
    void clearDevToolsOverlay()override{}
    void find(const std::string& text,bool,bool,bool)override{
        const auto contents=page_.dump(-1);int count=0;
        if(!text.empty())for(size_t p=0;(p=contents.find(text,p))!=std::string::npos;p+=text.size())++count;
        if(callbacks_.onFindResult)callbacks_.onFindResult(count?1:0,count);
    }
    void stopFinding()override{if(callbacks_.onFindResult)callbacks_.onFindResult(0,0);}
    void executeJavaScript(const std::string&)override{}
    void executeJavaScriptInAllFrames(const std::string&)override{}
    void startDownload(const std::string&, WebDownloadOptions)override{}
    void setFocus(bool)override{}
    void close()override{loading_=false;callbacks_={};}
private:
    int width_,height_,index_=-1;
    float zoom_=1,scale_=1,scroll_=0;
    bool loading_=false,muted_=false;
    WebTabCallbacks callbacks_;Json page_;std::vector<std::string> history_;
    std::vector<std::pair<Rect,std::string>> links_;
    Clock::time_point ready_;
    float maxScroll()const{return std::max(0.f,float(page_.get("heroHeight").asDouble(360)+920)-height_/(zoom_*scale_));}
    void begin(){
        if(index_<0)return;
        page_=preset(history_[index_]);scroll_=0;scale_=1;loading_=true;
        ready_=Clock::now()+std::chrono::milliseconds(120);
        if(callbacks_.onLoadStart)callbacks_.onLoadStart(history_[index_]);
        if(callbacks_.onLoadingProgress)callbacks_.onLoadingProgress(.1f);
        state();
    }
    void state(){if(callbacks_.onLoadingStateChange)callbacks_.onLoadingStateChange(loading_,index_>0,index_+1<int(history_.size()));}
    void metrics(){
        scroll_=std::clamp(scroll_,0.f,maxScroll());
        if(callbacks_.onScrollOffset)callbacks_.onScrollOffset(0,scroll_);
        PageViewport vp;vp.y=scroll_;vp.contentHeight=page_.get("heroHeight").asDouble(360)+920;vp.height=height_/(zoom_*scale_);vp.scale=scale_;
        if(callbacks_.onViewport)callbacks_.onViewport(vp);
        const auto& colors=page_.get("heroColors").aval;Vec4 bg=color(page_.get("bodyBackground"));
        const float hero=page_.get("heroHeight").asDouble(360);
        if(scroll_<hero&&!colors.empty())bg=lerp4(color(colors.front()),color(colors.back()),page_.get("gradient").sval=="horizontal"?.5f:scroll_/hero);
        if(callbacks_.onPageBackground)callbacks_.onPageBackground(bg.x,bg.y,bg.z);
    }
};
}
std::unique_ptr<WebTab> createMockBrowserTab(std::string url,int w,int h,WebTabCallbacks callbacks){
    return std::make_unique<MockTab>(std::move(url),w,h,std::move(callbacks));
}
} // namespace safarium
