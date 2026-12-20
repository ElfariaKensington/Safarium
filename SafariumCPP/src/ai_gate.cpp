#include "ai_gate.hpp"
#include <algorithm>
#include <chrono>
#include <filesystem>
#include <random>
#include <set>

namespace safarium {
namespace fs=std::filesystem;
namespace {
double now(){return std::chrono::duration<double>(std::chrono::system_clock::now().time_since_epoch()).count();}
std::string pathText(const fs::path& p){auto s=p.u8string();return {s.begin(),s.end()};}
std::string clean(std::string s,size_t limit){
    std::erase_if(s,[](unsigned char c){return c<32||c==127;});
    if(s.size()>limit){s.resize(limit);while(!s.empty()&&(static_cast<unsigned char>(s.back())&0xc0)==0x80)s.pop_back();}
    return s;
}
bool waiting(const std::shared_ptr<AIGateRequest>& request){std::lock_guard lock(request->mutex);return !request->response;}
}
AIGate::AIGate(){
    auto directory=aiGateDirectory();
    if(directory.empty()){enabled_=false;return;}
    settings_=directory/"approvals.json";
    Json value;if(!Json::loadFile(pathText(settings_),value))return;
    enabled_=value.get("enabled").asBool(true);
    int selected=value.get("policy").asInt(0);if(selected>=0&&selected<=2)policy_=static_cast<Policy>(selected);
    for(const auto& item:value.get("approved").aval){
        ApprovedClient client{item.get("key").sval,item.get("name").sval,item.get("executable").sval,item.get("app").sval,
                              item.get("approvedAt").asDouble(),item.get("lastUsed").asDouble()};
        if(client.key.empty()||client.executable.empty()||client.name.empty()||
            std::any_of(approved_.begin(),approved_.end(),[&](const auto& old){return old.key==client.key;}))continue;
        approved_.push_back(std::move(client));
    }
}
AIGate::~AIGate(){stop();}
bool AIGate::persist(){
    if(settings_.empty())return false;
    std::error_code ec;fs::create_directories(settings_.parent_path(),ec);if(ec)return false;
    if(fs::is_symlink(settings_.parent_path(),ec))return false;
#ifndef _WIN32
    fs::permissions(settings_.parent_path(),fs::perms::owner_all,fs::perm_options::replace,ec);if(ec)return false;
#endif
    Json value;value["enabled"]=enabled_;value["policy"]=int(policy_);
    auto clients=Json::array();
    for(const auto& client:approved_){
        Json c;c["key"]=client.key;c["name"]=client.name;c["executable"]=client.executable;c["app"]=client.app;
        c["approvedAt"]=client.approvedAt;c["lastUsed"]=client.lastUsed;clients.push(std::move(c));
    }
    value["approved"]=std::move(clients);
    auto temp=settings_;temp+=".tmp-"+std::to_string(std::random_device{}());
    if(!Json::saveFile(pathText(temp),value))return false;
#ifndef _WIN32
    fs::permissions(temp,fs::perms::owner_read|fs::perms::owner_write,fs::perm_options::replace,ec);
    if(ec){fs::remove(temp,ec);return false;}
#endif
    fs::rename(temp,settings_,ec);
    if(ec){fs::remove(temp,ec);return false;}return true;
}
void AIGate::start(){
    started_=true;
    if(enabled_&&!server_.running())server_.start();
}
void AIGate::stop(){
    started_=false;
    disconnectAll();server_.stop();
}
bool AIGate::setEnabled(bool enabled){
    bool previous=enabled_;enabled_=enabled;
    if(!persist()){enabled_=previous;return false;}
    if(started_){
        if(enabled_)server_.start();
        else {disconnectAll();server_.stop();}
    }
    return true;
}
bool AIGate::setPolicy(Policy policy){
    auto previous=policy_;policy_=policy;
    if(!persist()){policy_=previous;return false;}
    if(policy_==Policy::ApprovedOnly){
        std::erase_if(sessions_,[&](const auto& entry){
            return std::none_of(approved_.begin(),approved_.end(),[&](const auto& item){return item.key==entry.second.key;});
        });
        if(approval_){approval_->reply({403,"Only approved assistants may connect."});approval_.reset();++consentGeneration_;}
    }
    return true;
}
bool AIGate::revoke(const std::string& key){
    auto previous=approved_;
    std::erase_if(approved_,[&](const auto& item){return item.key==key;});
    if(!persist()){approved_=std::move(previous);return false;}
    std::erase_if(sessions_,[&](const auto& entry){return entry.second.key==key;});
    if(approval_){approval_->reply({403,"Access was revoked."});approval_.reset();++consentGeneration_;}
    return true;
}
bool AIGate::revokeAll(){
    auto previous=approved_;approved_.clear();
    if(!persist()){approved_=std::move(previous);return false;}
    disconnectAll();return true;
}
void AIGate::disconnectAll(){
    sessions_.clear();++consentGeneration_;
    if(approval_){approval_->reply({403,"Access was disconnected."});approval_.reset();}
}
bool AIGate::connected(const std::string& key)const{
    return std::any_of(sessions_.begin(),sessions_.end(),[&](const auto& entry){return entry.second.key==key;});
}
std::string AIGate::manual()const{
    return "Safarium AI gate — local tab metadata\n"
        "A verified local client must connect and be approved before viewing tabs.\n"
        "Available commands: help, connect, whoami, tabs, windows, disconnect.\n"
        "The service provides only tab titles and website origins from non-private windows.\n"
        "Page contents, passwords, scripts, cookies, extension data and browser actions are unavailable.\n";
}
std::string AIGate::instructions()const{
    auto client=aiClientExecutable();
    return "Safarium has a local AI gate for tab metadata. Run "+pathText(client)+
        " help, then safarium-ai tabs to request access to non-private open tabs. I will approve the connection in Safarium.";
}
void AIGate::grant(std::shared_ptr<AIGateRequest> request,std::string key,bool always){
    if(!enabled_||!server_.running()||!waiting(request)){request->reply({403,"AI access is off."});return;}
    if(always){
        auto previous=approved_;
        std::erase_if(approved_,[&](const auto& item){return item.key==key;});
        approved_.push_back({key,request->name,request->peer.executable,request->peer.app,now(),now()});
        if(!persist()){approved_=std::move(previous);request->reply({500,"Could not save the client approval."});return;}
    }
    // Session capabilities remain limited to metadata and bound to the verified
    // executable and the original live process, even if another process knows a token.
    auto token=aiGateToken();if(token.empty()){request->reply({500,"Could not create a secure session."});return;}
    std::erase_if(sessions_,[&](const auto& entry){return entry.second.pid==request->peer.pid;});
    sessions_[token]={token,key,request->name,request->peer.executable,request->peer.app,request->peer.pid,now()};
    request->reply({200,"token "+token+"\n"});
}
void AIGate::connect(std::shared_ptr<AIGateRequest> request,const Prompt& prompt){
    request->name=clean(request->name,60);
    if(request->name.empty())request->name="AI assistant";
    if(request->peer.pid==0||request->peer.executable.empty()){request->reply({403,"Local client identity could not be verified."});return;}
    auto key=request->peer.executable+"|"+request->name;
    auto saved=std::find_if(approved_.begin(),approved_.end(),[&](const auto& item){return item.key==key;});
    if(saved!=approved_.end()||policy_==Policy::AllowAll){grant(request,key,false);return;}
    if(policy_==Policy::ApprovedOnly){request->reply({403,"This assistant is not on the approved list."});return;}
    if(approval_&&!waiting(approval_)){approval_.reset();++consentGeneration_;}
    if(approval_){request->reply({409,"A permission request is already open."});return;}
    approval_=request;
    auto generation=++consentGeneration_;auto weak=weak_from_this();
    if(!prompt||!prompt({request->name,request->peer.executable,request->peer.app},[weak,request,key,generation](bool allowed,bool always){
        auto gate=weak.lock();if(!gate||gate->consentGeneration_!=generation)return;
        gate->approval_.reset();
        if(allowed)gate->grant(request,key,always);
        else request->reply({403,"The user declined access."});
    })){
        approval_.reset();request->reply({403,"Open a non-private Safarium window to approve this connection."});
    }
}
AIGateResponse AIGate::list(const List& listWindows,bool json){
    auto windows=Json::array();std::string text;
    if(listWindows)for(const auto& window:listWindows()){
        auto id=windowIDs_.find(window.key);
        if(id==windowIDs_.end())id=windowIDs_.emplace(window.key,"w"+std::to_string(nextWindow_++)).first;
        Json record;record["id"]=id->second;record["private"]=false;record["front"]=window.front;
        text+=id->second+(window.front?" front":"")+"\n";
        Json tabs=Json::array();
        for(const auto& tab:window.tabs){
            auto key=std::pair{window.key,tab.key};
            auto it=tabIDs_.find(key);
            if(it==tabIDs_.end())it=tabIDs_.emplace(key,"t"+std::to_string(nextTab_++)).first;
            auto title=clean(tab.title,80);auto origin=clean(tab.origin,160);
            if(title.empty())title="(untitled)";
            Json item;item["id"]=it->second;item["title"]=title;item["url"]=origin;
            item["active"]=tab.active;item["loading"]=tab.loading;tabs.push(std::move(item));
            text+="  "+it->second+(tab.active?"* ":"  ")+title+" — "+origin+(tab.loading?" (loading)":"")+"\n";
        }
        record["tabs"]=std::move(tabs);windows.push(std::move(record));
    }
    if(text.empty())text="(no accessible windows)\n";
    Json object;object["windows"]=std::move(windows);
    auto value=json?object.dump(-1):text;
    if(value.size()>48*1024)return {413,"Too many tabs to return in a single response."};
    return {200,std::move(value),json};
}
void AIGate::dispatch(std::shared_ptr<AIGateRequest> request,const List& windows,const Prompt& prompt){
    if(request->command=="help"){request->reply({200,manual()});return;}
    if(!enabled_){request->reply({403,"AI access is off."});return;}
    if(!windows){request->reply({403,"A non-private Safarium window must be available."});return;}
    if(request->command=="connect"){connect(request,prompt);return;}
    auto session=sessions_.find(request->token);
    if(session==sessions_.end()||session->second.pid!=request->peer.pid||
       session->second.executable!=request->peer.executable){
        request->reply({401,"Not connected or access was revoked."});return;
    }
    auto& client=session->second;
    if(now()-client.lastUsed>3600){sessions_.erase(session);request->reply({401,"The session expired."});return;}
    client.lastUsed=now();
    auto saved=std::find_if(approved_.begin(),approved_.end(),[&](const auto& item){return item.key==client.key;});
    if(saved!=approved_.end()&&now()-saved->lastUsed>=60){saved->lastUsed=now();persist();}
    if(request->command=="disconnect"){sessions_.erase(session);request->reply({200,"disconnected"});return;}
    if(request->command=="whoami"){
        Json reply;reply["name"]=client.name;reply["executable"]=client.executable;reply["app"]=client.app;
        reply["privateWindows"]=false;reply["pageScripts"]=false;
        request->reply({200,request->json?reply.dump(-1):client.name+" — "+fs::path(client.executable).filename().string()+
            "\nprivate windows: hidden\npage scripts (eval): off",request->json});return;
    }
    if(request->command=="tabs"||request->command=="windows"){request->reply(list(windows,request->json));return;}
    request->reply({403,"Only tab metadata is available."});
}
void AIGate::tick(const List& windows,const Prompt& prompt){
    if(approval_&&!waiting(approval_)){approval_.reset();++consentGeneration_;}
    if(auto request=server_.take())dispatch(std::move(request),windows,prompt);
    const auto time=now();
    std::erase_if(sessions_,[&](const auto& session){return time-session.second.lastUsed>3600;});
}
} // namespace safarium
