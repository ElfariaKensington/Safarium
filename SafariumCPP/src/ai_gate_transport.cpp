#include "ai_gate_transport.hpp"
#include "json_lite.hpp"
#include <algorithm>
#include <array>
#include <chrono>
#include <cctype>
#include <cstdlib>
#include <fstream>
#include <map>
#include <set>
#include <utility>
#include <sstream>
#include <vector>
#ifdef _WIN32
#include <windows.h>
#include <sddl.h>
#include <bcrypt.h>
#else
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <poll.h>
#include <fcntl.h>
#include <unistd.h>
#include <cerrno>
#ifdef __APPLE__
#include <libproc.h>
#include <mach-o/dyld.h>
#else
#include <sys/random.h>
#endif
#endif

namespace safarium {
namespace fs=std::filesystem;
namespace {
using namespace std::chrono_literals;
using Clock=std::chrono::steady_clock;
constexpr size_t maxHeader=16384;
constexpr size_t maxResponse=1048576;
std::string pathText(const fs::path& p){auto u=p.u8string();return {u.begin(),u.end()};}
std::string lower(std::string s){for(auto& c:s)c=char(std::tolower(static_cast<unsigned char>(c)));return s;}
std::string trim(std::string s){auto first=s.find_first_not_of(" \t");return first==std::string::npos?std::string{}:s.substr(first,s.find_last_not_of(" \t")-first+1);}
std::optional<std::string> decode(std::string_view s){
    std::string out;
    auto digit=[](char c){if(c>='0'&&c<='9')return c-'0';if(c>='a'&&c<='f')return c-'a'+10;if(c>='A'&&c<='F')return c-'A'+10;return -1;};
    for(size_t i=0;i<s.size();++i){
        unsigned char c=s[i];
        if(c=='%'&&i+2<s.size()){
            auto a=digit(s[i+1]),b=digit(s[i+2]);if(a<0||b<0)return {};
            c=static_cast<unsigned char>((a<<4)|b);i+=2;
        }else if(c=='%')return {};
        else if(c=='+')c=' ';
        if(c<32||c==127)return {};out+=char(c);
    }
    return out;
}
std::string encode(std::string_view s){
    const char* hex="0123456789ABCDEF";std::string out;
    for(unsigned char c:s){if(std::isalnum(c)||c=='-'||c=='_'||c=='.')out+=char(c);else{out+='%';out+=hex[c>>4];out+=hex[c&15];}}
    return out;
}
uint64_t processID(){
#ifdef _WIN32
    return GetCurrentProcessId();
#else
    return getpid();
#endif
}
std::optional<AIGatePeer> peerFor(uint64_t pid){
    if(!pid)return {};
#ifdef _WIN32
    HANDLE process=OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION,FALSE,DWORD(pid));if(!process)return {};
    HANDLE token=nullptr,current=nullptr;
    bool same=false;
    if(OpenProcessToken(process,TOKEN_QUERY,&token)&&OpenProcessToken(GetCurrentProcess(),TOKEN_QUERY,&current)){
        auto user=[](HANDLE h){DWORD count=0;GetTokenInformation(h,TokenUser,nullptr,0,&count);std::vector<unsigned char> b(count);if(!count||!GetTokenInformation(h,TokenUser,b.data(),count,&count))b.clear();return b;};
        auto a=user(token),b=user(current);
        if(!a.empty()&&!b.empty())same=EqualSid(reinterpret_cast<TOKEN_USER*>(a.data())->User.Sid,reinterpret_cast<TOKEN_USER*>(b.data())->User.Sid);
    }
    if(token)CloseHandle(token);if(current)CloseHandle(current);
    std::wstring path(32768,L'\0');DWORD len=DWORD(path.size());
    bool ok=same&&QueryFullProcessImageNameW(process,0,path.data(),&len);
    CloseHandle(process);if(!ok)return {};
    path.resize(len);return AIGatePeer{pid,pathText(fs::path(path)),{}};
#elif defined(__APPLE__)
    char path[PROC_PIDPATHINFO_MAXSIZE]{};
    if(proc_pidpath(int(pid),path,sizeof(path))<=0)return {};
    auto text=std::string(path);std::string app;
    if(auto end=text.find(".app/");end!=std::string::npos)app=fs::path(text.substr(0,end)).filename().string();
    return AIGatePeer{pid,std::move(text),std::move(app)};
#else
    std::error_code ec;auto path=fs::read_symlink("/proc/"+std::to_string(pid)+"/exe",ec);
    if(ec||path.empty())return {};
    return AIGatePeer{pid,pathText(path),{}};
#endif
}
std::shared_ptr<AIGateRequest> parse(std::string request,AIGatePeer peer,AIGateResponse& refusal){
    if(request.size()>maxHeader||!request.ends_with("\r\n\r\n"))return {};
    auto end=request.find("\r\n");if(end==std::string::npos)return {};
    std::istringstream line(request.substr(0,end));std::string method,target,version,extra;
    if(!(line>>method>>target>>version)||(line>>extra)||method!="GET"||version!="HTTP/1.1")return {};
    std::map<std::string,std::string> headers;
    size_t at=end+2;
    while(at<request.size()-2){
        end=request.find("\r\n",at);if(end==std::string::npos)return {};
        if(end==at)break;
        auto h=request.substr(at,end-at);auto colon=h.find(':');
        if(!colon||colon==std::string::npos||h[0]==' '||h[0]=='\t')return {};
        auto name=lower(h.substr(0,colon));auto value=trim(h.substr(colon+1));
        if(!headers.emplace(name,value).second)return {};
        at=end+2;
    }
    for(const auto* h:{"origin","referer","sec-fetch-site","sec-fetch-mode","sec-fetch-dest","transfer-encoding"})
        if(headers.contains(h)){refusal={403,"Browser-originated requests are not accepted."};return {};}
    if(headers.contains("content-length")&&headers["content-length"]!="0")return {};
    if(headers["x-safarium-ai"]!="1"){refusal={403,"A native AI client is required."};return {};}
    if(headers["host"]!="safarium"){refusal={403,"Invalid local host."};return {};}
    auto q=target.find('?');auto path=target.substr(0,q);
    if(path!="/"&&path!="/help"&&!path.starts_with("/v1/"))return {};
    auto result=std::make_shared<AIGateRequest>();
    result->command=path=="/"||path=="/help"?"help":path.substr(4);
    if(result->command!="help"&&result->command!="connect"&&result->command!="whoami"&&result->command!="disconnect"&&
       result->command!="tabs"&&result->command!="windows"){
        refusal={403,"This local service exposes approved tab metadata only."};return {};
    }
    if(q!=std::string::npos){
        std::string query=target.substr(q+1);
        size_t pos=0;std::set<std::string> seen;
        while(pos<query.size()){
            auto next=query.find('&',pos);auto kv=query.substr(pos,next-pos);auto equal=kv.find('=');
            if(equal==std::string::npos)return {};
            auto key=kv.substr(0,equal);auto value=decode(kv.substr(equal+1));
            if(!value||!seen.insert(key).second)return {};
            if(key=="name"&&result->command=="connect")result->name=value->substr(0,60);
            else if(key=="format")result->json=*value=="json";
            else return {};
            if(next==std::string::npos)break;pos=next+1;
        }
    }
    if(auto auth=headers.find("authorization");auth!=headers.end()){
        if(!auth->second.starts_with("Bearer ")||auth->second.size()!=55)return {};
        result->token=auth->second.substr(7);
    }
    result->peer=std::move(peer);return result;
}
std::string httpResponse(const AIGateResponse& response){
    return "HTTP/1.1 "+std::to_string(response.status)+(response.status==200?" OK":" Error")+"\r\nContent-Type: "+
        (response.json?"application/json":"text/plain; charset=utf-8")+"\r\nContent-Length: "+std::to_string(response.body.size())+
        "\r\nConnection: close\r\nCache-Control: no-store\r\n\r\n"+response.body;
}
std::optional<AIGateResponse> parseResponse(const std::string& data){
    auto line=data.find("\r\n"),body=data.find("\r\n\r\n");
    if(line==std::string::npos||body==std::string::npos||!data.starts_with("HTTP/1.1 ")||line<12)return {};
    int status=0;try{status=std::stoi(data.substr(9,3));}catch(...){return {};}
    return AIGateResponse{status,data.substr(body+4),data.find("Content-Type: application/json")!=std::string::npos};
}
#ifdef _WIN32
struct Channel {
    HANDLE handle=INVALID_HANDLE_VALUE;
    ~Channel(){if(handle!=INVALID_HANDLE_VALUE)CloseHandle(handle);}
};
std::wstring wide(std::string_view s){if(s.empty())return {};int n=MultiByteToWideChar(CP_UTF8,MB_ERR_INVALID_CHARS,s.data(),int(s.size()),nullptr,0);if(!n)return {};std::wstring w(n,L'\0');MultiByteToWideChar(CP_UTF8,MB_ERR_INVALID_CHARS,s.data(),int(s.size()),w.data(),n);return w;}
std::string pipeName(const fs::path& directory){
    uint64_t hash=1469598103934665603ull;
    for(unsigned char c:pathText(directory)){hash^=c;hash*=1099511628211ull;}
    return "\\\\.\\pipe\\SafariumAI-"+std::to_string(hash)+"-"+std::to_string(processID());
}
PSECURITY_DESCRIPTOR restrictedDescriptor(){
    HANDLE token=nullptr;if(!OpenProcessToken(GetCurrentProcess(),TOKEN_QUERY,&token))return nullptr;
    DWORD n=0;GetTokenInformation(token,TokenUser,nullptr,0,&n);std::vector<unsigned char> data(n);
    bool ok=n&&GetTokenInformation(token,TokenUser,data.data(),n,&n);CloseHandle(token);if(!ok)return nullptr;
    LPWSTR sid=nullptr;if(!ConvertSidToStringSidW(reinterpret_cast<TOKEN_USER*>(data.data())->User.Sid,&sid))return nullptr;
    std::wstring sddl=L"D:P(A;;GA;;;"+std::wstring(sid)+L")";LocalFree(sid);
    PSECURITY_DESCRIPTOR sd=nullptr;if(!ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl.c_str(),SDDL_REVISION_1,&sd,nullptr))return nullptr;
    return sd;
}
std::optional<std::string> readChannel(HANDLE h,const std::atomic_bool& running,size_t limit,bool headerOnly,int seconds){
    std::string data;const auto deadline=Clock::now()+std::chrono::seconds(seconds);
    while(running&&Clock::now()<deadline){
        DWORD available=0;
        if(!PeekNamedPipe(h,nullptr,0,nullptr,&available,nullptr)){
            if(!headerOnly&&GetLastError()==ERROR_BROKEN_PIPE)return data;return {};
        }
        if(available){
            char buf[4096];DWORD got=0;
            if(!ReadFile(h,buf,std::min<DWORD>(available,sizeof(buf)),&got,nullptr))return {};
            if(got>limit-data.size())return {};data.append(buf,got);
            if(headerOnly&&data.find("\r\n\r\n")!=std::string::npos)return data;
            if(!headerOnly){
                auto end=data.find("\r\n\r\n");auto length=data.find("Content-Length: ");
                if(end!=std::string::npos&&length!=std::string::npos){try{auto count=std::stoull(data.substr(length+16));if(data.size()>=end+4+count)return data;}catch(...){return {};}}
            }
        }else std::this_thread::sleep_for(15ms);
    }
    return {};
}
bool sendChannel(HANDLE h,const std::string& data){
    size_t at=0;
    while(at<data.size()){
        DWORD sent=0;if(!WriteFile(h,data.data()+at,DWORD(std::min<size_t>(4096,data.size()-at)),&sent,nullptr)||!sent)return false;at+=sent;
    }return true;
}
#else
struct Channel {
    int fd=-1;
    ~Channel(){if(fd>=0)close(fd);}
};
bool socketAddress(const std::string& path,sockaddr_un& address){
    if(path.size()>=sizeof(address.sun_path))return false;
    address={};address.sun_family=AF_UNIX;std::copy(path.begin(),path.end(),address.sun_path);return true;
}
std::optional<AIGatePeer> socketPeer(int fd){
#ifdef __APPLE__
    uid_t uid;gid_t gid;pid_t pid=0;socklen_t size=sizeof(pid);
    if(getpeereid(fd,&uid,&gid)||uid!=geteuid()||getsockopt(fd,SOL_LOCAL,LOCAL_PEERPID,&pid,&size))return {};
    return peerFor(pid);
#else
    ucred cred{};socklen_t size=sizeof(cred);
    if(getsockopt(fd,SOL_SOCKET,SO_PEERCRED,&cred,&size)||cred.uid!=geteuid())return {};
    return peerFor(cred.pid);
#endif
}
std::optional<std::string> readChannel(int fd,const std::atomic_bool& running,size_t limit,bool headerOnly,int seconds){
    std::string data;auto deadline=Clock::now()+std::chrono::seconds(seconds);
    while(running&&Clock::now()<deadline){
        pollfd p{fd,POLLIN,0};int result=poll(&p,1,100);if(result<0){if(errno==EINTR)continue;return {};}if(!result)continue;
        char buf[4096];auto n=recv(fd,buf,sizeof(buf),0);
        if(n<=0){if(n<0&&(errno==EINTR||errno==EAGAIN))continue;return !headerOnly&&n==0?std::optional<std::string>(data):std::nullopt;}
        if(size_t(n)>limit-data.size())return {};data.append(buf,n);
        if(headerOnly&&data.find("\r\n\r\n")!=std::string::npos)return data;
    }
    return {};
}
bool sendChannel(int fd,const std::string& data){
#ifdef __APPLE__
    int yes=1;setsockopt(fd,SOL_SOCKET,SO_NOSIGPIPE,&yes,sizeof(yes));
    constexpr int flags=0;
#else
    constexpr int flags=MSG_NOSIGNAL;
#endif
    size_t at=0;while(at<data.size()){
        pollfd p{fd,POLLOUT,0};if(poll(&p,1,1000)<=0)return false;
        auto n=send(fd,data.data()+at,data.size()-at,flags);if(n<=0)return false;at+=n;
    }return true;
}
#endif
} // namespace

fs::path aiGateDirectory(){
    if(auto v=std::getenv("SAFARIUM_AI_DIR");v&&*v)return fs::u8path(v);
    if(auto v=std::getenv("SAFARIUM_PROFILE_DIR");v&&*v)return fs::u8path(v)/"AI";
#ifdef _WIN32
    if(auto v=std::getenv("APPDATA");v&&*v)return fs::u8path(v)/"Safarium/AI";
    if(auto v=std::getenv("USERPROFILE");v&&*v)return fs::u8path(v)/"AppData/Roaming/Safarium/AI";
    return {};
#elif defined(__APPLE__)
    if(auto v=std::getenv("HOME");v&&*v)return fs::path(v)/"Library/Application Support/SafariumCPP/AI";
    return {};
#else
    if(auto v=std::getenv("XDG_CONFIG_HOME");v&&*v)return fs::path(v)/"Safarium/AI";
    if(auto v=std::getenv("HOME");v&&*v)return fs::path(v)/".config/Safarium/AI";
    return {};
#endif
}
fs::path aiClientExecutable(){
#ifdef _WIN32
    std::wstring p(32768,L'\0');auto size=GetModuleFileNameW(nullptr,p.data(),DWORD(p.size()));
    if(!size||size>=p.size())return {};p.resize(size);return fs::path(p).parent_path()/"safarium-ai.exe";
#elif defined(__APPLE__)
    uint32_t size=0;_NSGetExecutablePath(nullptr,&size);std::vector<char> p(size);
    if(_NSGetExecutablePath(p.data(),&size))return {};return fs::path(p.data()).parent_path()/"safarium-ai";
#else
    std::error_code ec;auto p=fs::read_symlink("/proc/self/exe",ec);return ec?fs::path{}:p.parent_path()/"safarium-ai";
#endif
}
std::string aiGateToken(){
    std::array<unsigned char,24> bytes{};
#ifdef _WIN32
    if(BCryptGenRandom(nullptr,bytes.data(),ULONG(bytes.size()),BCRYPT_USE_SYSTEM_PREFERRED_RNG)<0)return {};
#elif defined(__APPLE__)
    arc4random_buf(bytes.data(),bytes.size());
#else
    if(getrandom(bytes.data(),bytes.size(),0)!=ssize_t(bytes.size()))return {};
#endif
    const char* hex="0123456789abcdef";std::string token;for(auto c:bytes){token+=hex[c>>4];token+=hex[c&15];}return token;
}
void AIGateRequest::reply(AIGateResponse value){
    {std::lock_guard lock(mutex);if(response)return;response=std::move(value);}changed.notify_all();
}
struct AIGateServer::State {
    std::atomic_bool running{false};
    std::mutex mutex;
    std::shared_ptr<AIGateRequest> pending;
    std::function<void()> onRequest;
    std::string endpoint;
    fs::path discovery;
#ifndef _WIN32
    int wakePipe[2]{-1,-1};
    ~State(){
        if(wakePipe[0]>=0)close(wakePipe[0]);
        if(wakePipe[1]>=0)close(wakePipe[1]);
    }
#endif
    AIGateResponse dispatch(std::string raw,AIGatePeer peer){
        AIGateResponse refusal{400,"Invalid local request."};
        auto req=parse(std::move(raw),std::move(peer),refusal);if(!req)return refusal;
        std::function<void()> notify;
        {std::lock_guard lock(mutex);pending=req;notify=onRequest;}
        if(notify)notify();
        std::unique_lock lock(req->mutex);const auto deadline=Clock::now()+120s;
        while(running&&!req->response&&Clock::now()<deadline)req->changed.wait_for(lock,100ms);
        if(req->response)return *req->response;
        req->response=AIGateResponse{408,"The permission request expired."};
        return *req->response;
    }
};
AIGateServer::AIGateServer()=default;
AIGateServer::~AIGateServer(){stop();}
bool AIGateServer::running()const{return state_&&state_->running;}
std::string AIGateServer::endpoint()const{return state_?state_->endpoint:"";}
fs::path AIGateServer::discoveryFile()const{return state_?state_->discovery:fs::path{};}
std::shared_ptr<AIGateRequest> AIGateServer::take(){
    if(!state_)return {};
    std::lock_guard lock(state_->mutex);return std::exchange(state_->pending,{});
}
bool AIGateServer::start(){
    if(running())return true;
    stop();
    auto directory=aiGateDirectory();if(directory.empty())return false;
    std::error_code ec;fs::create_directories(directory,ec);
    if(ec||fs::is_symlink(directory,ec))return false;
    auto state=std::make_shared<State>();
    state->onRequest=onRequest_;
#ifdef _WIN32
    state->endpoint=pipeName(directory);
    auto sd=restrictedDescriptor();if(!sd)return false;
    SECURITY_ATTRIBUTES attrs{sizeof(attrs),sd,FALSE};
    auto native=CreateNamedPipeW(wide(state->endpoint).c_str(),PIPE_ACCESS_DUPLEX|FILE_FLAG_FIRST_PIPE_INSTANCE,
        PIPE_TYPE_BYTE|PIPE_READMODE_BYTE|PIPE_NOWAIT|PIPE_REJECT_REMOTE_CLIENTS,1,65536,65536,100,&attrs);
    LocalFree(sd);if(native==INVALID_HANDLE_VALUE)return false;
#else
    struct stat dir{};if(lstat(directory.c_str(),&dir)||!S_ISDIR(dir.st_mode)||dir.st_uid!=geteuid()||chmod(directory.c_str(),0700))return false;
    auto socket=directory/"gate.sock";
    if(fs::exists(socket,ec)||fs::is_symlink(socket,ec))socket=directory/("gate-"+std::to_string(processID())+".sock");
    state->endpoint=pathText(socket);
    sockaddr_un address{};if(!socketAddress(state->endpoint,address))return false;
    auto native=::socket(AF_UNIX,SOCK_STREAM,0);if(native<0)return false;
    if(::bind(native,reinterpret_cast<sockaddr*>(&address),sizeof(address))!=0){close(native);return false;}
    if(chmod(socket.c_str(),0600)||listen(native,8)){close(native);unlink(socket.c_str());return false;}
    if(::pipe(state->wakePipe)==0){
        fcntl(state->wakePipe[0],F_SETFL,O_NONBLOCK);
        fcntl(state->wakePipe[1],F_SETFL,O_NONBLOCK);
    }
#endif
    auto discovery=directory/"gate.json";
    if(fs::exists(discovery,ec)||fs::is_symlink(discovery,ec))discovery=directory/("gate-"+std::to_string(processID())+".json");
    state->discovery=discovery;
    Json info;info["name"]="Safarium AI gate";info["version"]=1;info["endpoint"]=state->endpoint;info["socket"]=state->endpoint;
    info["cli"]=pathText(aiClientExecutable());info["pid"]=int64_t(processID());info["scope"]="approved tab metadata";
    if(!Json::saveFile(pathText(discovery),info)){
#ifdef _WIN32
        CloseHandle(native);
#else
        close(native);unlink(state->endpoint.c_str());
#endif
        return false;
    }
#ifndef _WIN32
    chmod(discovery.c_str(),0600);
#endif
    state->running=true;state_=state;
    worker_=std::thread([state,native]{
#ifdef _WIN32
        Channel channel{native};
        while(state->running){
            bool connected=ConnectNamedPipe(channel.handle,nullptr)||GetLastError()==ERROR_PIPE_CONNECTED;
            if(!connected){std::this_thread::sleep_for(25ms);continue;}
            ULONG pid=0;auto peer=GetNamedPipeClientProcessId(channel.handle,&pid)?peerFor(pid):std::nullopt;
            auto data=readChannel(channel.handle,state->running,maxHeader,true,30);
            if(peer&&data)sendChannel(channel.handle,httpResponse(state->dispatch(std::move(*data),std::move(*peer))));
            else sendChannel(channel.handle,httpResponse({403,"Local client identity could not be verified."}));
            // The client acknowledges after reading the bounded response; closing
            // a pipe early can discard buffered bytes on Windows.
            (void)readChannel(channel.handle,state->running,8,true,1);
            DisconnectNamedPipe(channel.handle);
        }
#else
        Channel listener{native};
        while(state->running){
            pollfd events[2]{{listener.fd,POLLIN,0},{state->wakePipe[0],POLLIN,0}};
            const nfds_t nfds=state->wakePipe[0]>=0?2:1;
            const int timeoutMs=state->wakePipe[0]>=0?-1:250;
            if(poll(events,nfds,timeoutMs)<=0)continue;
            if(nfds==2&&(events[1].revents&POLLIN)){
                char drain[16];while(read(state->wakePipe[0],drain,sizeof(drain))>0){}
                if(!state->running)break;
            }
            if(!(events[0].revents&POLLIN))continue;
            Channel channel{accept(listener.fd,nullptr,nullptr)};if(channel.fd<0)continue;
            auto peer=socketPeer(channel.fd);
            if(!peer){sendChannel(channel.fd,httpResponse({403,"Local client identity could not be verified."}));continue;}
            auto data=readChannel(channel.fd,state->running,maxHeader,true,30);
            if(data)sendChannel(channel.fd,httpResponse(state->dispatch(std::move(*data),std::move(*peer))));
        }
#endif
    });
    return true;
}
void AIGateServer::stop(){
    auto state=state_;if(!state)return;state->running=false;
#ifndef _WIN32
    if(state->wakePipe[1]>=0){char b=1;(void)write(state->wakePipe[1],&b,1);}
#endif
    if(auto pending=take())pending->reply({403,"AI access is off."});
    if(worker_.joinable())worker_.join();
    std::error_code ec;
#ifndef _WIN32
    fs::remove(fs::path(state->endpoint),ec);
#endif
    fs::remove(state->discovery,ec);state_.reset();
}
std::optional<AIGateResponse> aiLocalRequest(const std::string& endpoint,const std::string& command,const std::string& name,const std::string& token,bool json){
    // The native client supports only the same metadata commands as the server.
    if(command!="help"&&command!="connect"&&command!="whoami"&&command!="tabs"&&command!="windows"&&command!="disconnect")return {};
    std::string path="/v1/"+command;
    if(command=="connect")path+="?name="+encode(name);
    if(json)path+=(command=="connect"?"&":"?")+std::string("format=json");
    std::string request="GET "+path+" HTTP/1.1\r\nHost: safarium\r\nX-Safarium-AI: 1\r\n";
    if(!token.empty())request+="Authorization: Bearer "+token+"\r\n";request+="\r\n";
    std::atomic_bool active{true};
#ifdef _WIN32
    if(!endpoint.starts_with("\\\\.\\pipe\\SafariumAI-"))return {};
    const auto pathW=wide(endpoint);
    // A nonblocking pipe can be openable before WaitNamedPipe reports it
    // ready. Try the open first, then wait only while the previous call drains.
    Channel channel;
    const auto deadline=Clock::now()+std::chrono::seconds(3);
    do {
        channel.handle=CreateFileW(pathW.c_str(),GENERIC_READ|GENERIC_WRITE,0,nullptr,OPEN_EXISTING,0,nullptr);
        if(channel.handle!=INVALID_HANDLE_VALUE)break;
        if(GetLastError()!=ERROR_PIPE_BUSY)return {};
        if(!WaitNamedPipeW(pathW.c_str(),50)&&GetLastError()!=ERROR_SEM_TIMEOUT)return {};
    } while(Clock::now()<deadline);
    ULONG serverPID=0;
    if(channel.handle==INVALID_HANDLE_VALUE||!GetNamedPipeServerProcessId(channel.handle,&serverPID)||!peerFor(serverPID)||!sendChannel(channel.handle,request))return {};
    auto raw=readChannel(channel.handle,active,maxResponse,false,125);
    if(raw)sendChannel(channel.handle,"\r\n\r\n");
#else
    if(endpoint.empty()||!fs::path(endpoint).is_absolute())return {};
    sockaddr_un address{};if(!socketAddress(endpoint,address))return {};
    Channel channel{socket(AF_UNIX,SOCK_STREAM,0)};
    if(channel.fd<0||connect(channel.fd,reinterpret_cast<sockaddr*>(&address),sizeof(address))||
       !socketPeer(channel.fd)||!sendChannel(channel.fd,request))return {};
    auto raw=readChannel(channel.fd,active,maxResponse,false,125);
#endif
    return raw?parseResponse(*raw):std::nullopt;
}
} // namespace safarium
