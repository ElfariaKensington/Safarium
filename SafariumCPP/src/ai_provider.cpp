#include "ai_provider.hpp"
#include "cli_provider.hpp"
#include "browser_settings.hpp"
#include "include/cef_parser.h"
#include "include/cef_urlrequest.h"
#include "include/cef_request_context.h"
#include "include/cef_request_context_handler.h"
#include "include/cef_task.h"
#include <algorithm>
#include <array>
#include <cstdlib>
#include <cctype>
#include <filesystem>
#include <random>
#if defined(__APPLE__)
#include <Security/Security.h>
#elif defined(_WIN32)
#include <windows.h>
#include <wincred.h>
#elif defined(SAFARIUM_HAVE_LIBSECRET)
#include <libsecret/secret.h>
#endif

namespace safarium {
namespace {
constexpr std::array<AIProviderInfo,8> providers{{
    {"antigravity","Antigravity","",true,false,false},
    {"claudeCode","Claude Code","",true,false,false},
    {"codex","Codex","",true,false,false},
    {"openAI","ChatGPT (OpenAI API)","https://api.openai.com/v1/chat/completions",false,false,true},
    {"claude","Claude (API)","https://api.anthropic.com/v1/messages",false,false,true},
    {"gemini","Gemini (API)","https://generativelanguage.googleapis.com/v1beta/openai/chat/completions",false,false,true},
    {"compatible","OpenAI-compatible API","",false,true,false},
    {"local","Local model","http://127.0.0.1:11434/v1/chat/completions",false,true,false}
}};
const char* featureName(AIFeature feature) {
    // Reader uses the primary AI settings and credential. Only Notify Me
    // has an optional, independently configured provider.
    return feature==AIFeature::NotifyMe?"NotifyMe":"DescribedExtension";
}
std::string trim(std::string value) {
    auto first=value.find_first_not_of(" \t\r\n");
    return first==std::string::npos?std::string{}:value.substr(first,value.find_last_not_of(" \t\r\n")-first+1);
}
std::string service(AIFeature feature) {
    std::string id=std::string("Safarium.")+featureName(feature);
    if (const auto* path=std::getenv("SAFARIUM_PROFILE_DIR");path&&*path) {
        // Profile overrides are isolated from the default profile's credentials.
        uint64_t hash=1469598103934665603ull;
        for(unsigned char ch:std::string_view(path)){hash^=ch;hash*=1099511628211ull;}
        id+="."+std::to_string(hash);
    }
    return id;
}
#if defined(__APPLE__)
CFMutableDictionaryRef query(AIFeature feature,AIProvider provider) {
    auto dict=CFDictionaryCreateMutable(kCFAllocatorDefault,0,&kCFTypeDictionaryKeyCallBacks,&kCFTypeDictionaryValueCallBacks);
    auto svc=CFStringCreateWithCString(nullptr,service(feature).c_str(),kCFStringEncodingUTF8);
    auto account=CFStringCreateWithCString(nullptr,providerInfo(provider).id,kCFStringEncodingUTF8);
    CFDictionarySetValue(dict,kSecClass,kSecClassGenericPassword);
    CFDictionarySetValue(dict,kSecAttrService,svc);
    CFDictionarySetValue(dict,kSecAttrAccount,account);
    CFRelease(svc);CFRelease(account);
    return dict;
}
#elif defined(_WIN32)
std::wstring credentialTarget(AIFeature feature,AIProvider provider) {
    const auto name=service(feature)+"/"+providerInfo(provider).id;
    return {name.begin(),name.end()};
}
#elif defined(SAFARIUM_HAVE_LIBSECRET)
const SecretSchema schema={"com.safarium.provider",SECRET_SCHEMA_NONE,
    {{"service",SECRET_SCHEMA_ATTRIBUTE_STRING},{"account",SECRET_SCHEMA_ATTRIBUTE_STRING},{nullptr,SECRET_SCHEMA_ATTRIBUTE_STRING}}};
#endif
std::optional<std::string> readCredential(AIFeature feature,AIProvider provider) {
#if defined(__APPLE__)
    auto dict=query(feature,provider);
    CFDictionarySetValue(dict,kSecReturnData,kCFBooleanTrue);
    CFTypeRef raw=nullptr;
    auto result=SecItemCopyMatching(dict,&raw);
    CFRelease(dict);
    if(result==errSecItemNotFound)return std::string{};
    if(result!=errSecSuccess||!raw)return {};
    const auto data=static_cast<CFDataRef>(raw);
    std::string key(reinterpret_cast<const char*>(CFDataGetBytePtr(data)),CFDataGetLength(data));
    CFRelease(raw);
    return key;
#elif defined(_WIN32)
    PCREDENTIALW data=nullptr;
    if(!CredReadW(credentialTarget(feature,provider).c_str(),CRED_TYPE_GENERIC,0,&data))
        return GetLastError()==ERROR_NOT_FOUND?std::optional<std::string>(std::string{}):std::nullopt;
    std::string key(reinterpret_cast<const char*>(data->CredentialBlob),data->CredentialBlobSize);
    CredFree(data);return key;
#elif defined(SAFARIUM_HAVE_LIBSECRET)
    GError* error=nullptr;
    char* secret=secret_password_lookup_sync(&schema,nullptr,&error,"service",service(feature).c_str(),
                                             "account",providerInfo(provider).id,nullptr);
    if(error){g_error_free(error);return {};}
    std::string key=secret?secret:"";if(secret)secret_password_free(secret);return key;
#else
    return {};
#endif
}
bool writeCredential(AIFeature feature,AIProvider provider,const std::string& key) {
#if defined(__APPLE__)
    auto dict=query(feature,provider);
    OSStatus status;
    if(key.empty())status=SecItemDelete(dict);
    else {
        auto bytes=CFDataCreate(nullptr,reinterpret_cast<const UInt8*>(key.data()),key.size());
        auto attributes=CFDictionaryCreateMutable(nullptr,0,&kCFTypeDictionaryKeyCallBacks,&kCFTypeDictionaryValueCallBacks);
        CFDictionarySetValue(attributes,kSecValueData,bytes);
        status=SecItemUpdate(dict,attributes);
        if(status==errSecItemNotFound){CFDictionarySetValue(dict,kSecValueData,bytes);status=SecItemAdd(dict,nullptr);}
        CFRelease(attributes);CFRelease(bytes);
    }
    CFRelease(dict);
    return status==errSecSuccess||(key.empty()&&status==errSecItemNotFound);
#elif defined(_WIN32)
    auto target=credentialTarget(feature,provider);
    if(key.empty())return CredDeleteW(target.c_str(),CRED_TYPE_GENERIC,0)||GetLastError()==ERROR_NOT_FOUND;
    CREDENTIALW record{};
    record.Type=CRED_TYPE_GENERIC;record.TargetName=target.data();
    record.CredentialBlobSize=static_cast<DWORD>(key.size());
    record.CredentialBlob=reinterpret_cast<LPBYTE>(const_cast<char*>(key.data()));
    record.Persist=CRED_PERSIST_LOCAL_MACHINE;
    return CredWriteW(&record,0)!=0;
#elif defined(SAFARIUM_HAVE_LIBSECRET)
    GError* error=nullptr;
    gboolean ok=key.empty()?secret_password_clear_sync(&schema,nullptr,&error,"service",service(feature).c_str(),
                "account",providerInfo(provider).id,nullptr):
        secret_password_store_sync(&schema,SECRET_COLLECTION_DEFAULT,"Safarium AI Provider",key.c_str(),nullptr,&error,
                                   "service",service(feature).c_str(),"account",providerInfo(provider).id,nullptr);
    if(error){g_error_free(error);return false;}return ok||key.empty();
#else
    return key.empty();
#endif
}
AIProvider decode(const std::string& id) {
    for(size_t i=0;i<providers.size();++i)if(id==providers[i].id)return static_cast<AIProvider>(i);
    return AIProvider::OpenAI;
}
}
const AIProviderInfo& providerInfo(AIProvider provider) {return providers.at(static_cast<size_t>(provider));}
AIProviderStore::AIProviderStore():path_(BrowserSettingsStore::appSupportDir()+"/AIProviders.json") {
    if(!Json::loadFile(path_,values_)||!values_.isObject())values_=Json::object();
}
bool AIProviderStore::sharesSettings() const {return !values_.get("NotifyMe").has("Provider");}
AIProviderConfiguration AIProviderStore::configuration(AIFeature feature) const {
    if(feature==AIFeature::NotifyMe&&sharesSettings())feature=AIFeature::DescribedExtension;
    const auto stored=values_.get(featureName(feature)).get("Provider").asString();
    if(stored.empty())for(auto provider:{AIProvider::Antigravity,AIProvider::ClaudeCode,AIProvider::Codex})
        if(!cliExecutable(provider).empty())return configuration(feature,provider);
    return configuration(feature,decode(stored));
}
AIProviderConfiguration AIProviderStore::configuration(AIFeature feature,AIProvider provider) const {
    const auto& info=providerInfo(provider);
    const auto& obj=values_.get(featureName(feature)).get(info.id);
    return {provider,obj.get("Model").asString(),info.editableEndpoint?obj.get("Endpoint").asString(info.endpoint):info.endpoint,obj.get("Thinking").asString()};
}
std::optional<std::string> AIProviderStore::credential(AIFeature feature,AIProvider provider,std::string& error) const {
    auto key=readCredential(feature,provider);
    if(!key && providerInfo(provider).requiresKey)error="Safarium could not read the provider’s key from secure storage.";
    return key;
}
bool AIProviderStore::validateEndpoint(AIProvider provider,const std::string& endpoint) {
    // The settings panel must validate URLs even when Chromium could not start.
    // Reject credentials, redirects to embedded URLs, query/fragment and ambiguous
    // authority syntax before the HTTP backend receives the configured endpoint.
    if(endpoint.empty()||endpoint.find_first_of("?#\\")!=std::string::npos||
       std::any_of(endpoint.begin(),endpoint.end(),[](unsigned char ch){return ch<=32||ch==127;}))return false;
    auto delimiter=endpoint.find("://");if(delimiter==std::string::npos)return false;
    auto scheme=endpoint.substr(0,delimiter);
    for(auto& ch:scheme)ch=static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    auto authority=endpoint.substr(delimiter+3,endpoint.find('/',delimiter+3)-(delimiter+3));
    if(authority.empty()||authority.find('@')!=std::string::npos)return false;
    std::string host,port;
    if(authority.front()=='['){
        auto close=authority.find(']');if(close==std::string::npos)return false;
        host=authority.substr(0,close+1);
        if(close+1<authority.size()){if(authority[close+1]!=':')return false;port=authority.substr(close+2);}
    }else{
        auto colon=authority.find(':');
        host=authority.substr(0,colon);
        if(colon!=std::string::npos)port=authority.substr(colon+1);
        if(host.empty()||host.find_first_of("[]")!=std::string::npos)return false;
    }
    if(authority.back()==':')return false;
    if(!port.empty()){
        if(port.size()>5||!std::all_of(port.begin(),port.end(),[](unsigned char ch){return ch>='0'&&ch<='9';}))return false;
        int number=std::stoi(port);if(number<1||number>65535)return false;
    }
    for(auto& ch:host)ch=static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    if(provider==AIProvider::Local)return (scheme=="http"||scheme=="https")&&
        (host=="localhost"||host=="127.0.0.1"||host=="[::1]");
    return scheme=="https";
}

bool AIProviderStore::persist(Json next,std::string& error) {
    namespace fs=std::filesystem;
    fs::path path(std::u8string(path_.begin(),path_.end()));
    std::error_code ec;fs::create_directories(path.parent_path(),ec);
    auto temp=path;temp+=".tmp-"+std::to_string(std::random_device{}());
    const auto bytes=temp.u8string();
    if(ec||!Json::saveFile(std::string(bytes.begin(),bytes.end()),next)){error="Could not save AI settings.";return false;}
    fs::rename(temp,path,ec);
    if(ec){fs::remove(temp,ec);error="Could not save AI settings.";return false;}
    values_=std::move(next);return true;
}
bool AIProviderStore::useSharedSettings(std::string& error) {
    auto next=values_;next["NotifyMe"].oval.erase("Provider");
    return persist(std::move(next),error);
}
bool AIProviderStore::save(AIFeature feature,AIProviderConfiguration config,const std::string& rawKey,std::string& error) {
    const auto& info=providerInfo(config.provider);
    if(info.isCLI){
        if(cliExecutable(config.provider).empty()){error=std::string(info.title)+" is not installed.";return false;}
        config.model=trim(config.model);config.thinking=cliUsesThinkingFlag(config.provider)?trim(config.thinking):std::string();
        auto models=cliModels(config.provider,false);
        if(!isValidCLIModelSelection(config.provider,config.model,config.thinking,models))
            models=cliModels(config.provider,true);
        if(!isValidCLIModelSelection(config.provider,config.model,config.thinking,models)){
            error="Choose a valid CLI model and thinking level.";return false;
        }
        auto next=values_;auto& group=next[featureName(feature)];group["Provider"]=info.id;
        auto& preferences=group[info.id];preferences["Model"]=config.model;preferences["Thinking"]=config.thinking;
        return persist(std::move(next),error);
    }
    config.model=trim(config.model);config.endpoint=info.editableEndpoint?trim(config.endpoint):info.endpoint;
    const auto key=trim(rawKey);
    if(!validateEndpoint(config.provider,config.endpoint)){error="Enter a valid HTTPS provider endpoint (localhost for a local model).";return false;}
    if(config.model.empty()||config.model.size()>200){error="Enter the provider’s model ID.";return false;}
    if(info.requiresKey&&key.empty()){error="Enter an API key for "+std::string(info.title)+".";return false;}
    if(key.size()>2048||std::any_of(key.begin(),key.end(),[](unsigned char ch){return ch<32||ch==127;})){
        error="Enter a valid API key.";return false;}
    auto old=readCredential(feature,config.provider);
    if((old ? *old!=key : !key.empty()) && !writeCredential(feature,config.provider,key)){
        error="Safarium could not update the provider’s key in secure storage.";return false;
    }
    auto next=values_;auto& group=next[featureName(feature)];group["Provider"]=info.id;
    auto& preferences=group[info.id];preferences["Model"]=config.model;
    if(info.editableEndpoint)preferences["Endpoint"]=config.endpoint;
    if(persist(std::move(next),error))return true;
    if(old)writeCredential(feature,config.provider,*old);
    return false;
}

struct AICompletion::State {
    Callback callback;
    CefRefPtr<CefURLRequest> request;
    CefRefPtr<CefRequestContext> context;
    std::unique_ptr<CLIExecution> cli;
    AIProvider provider;
    bool finished=false;
    void finish(std::string result,std::string error) {
        if(finished)return;finished=true;
        auto done=std::move(callback);request=nullptr;context=nullptr;cli.reset();
        if(done)done(std::move(result),std::move(error));
    }
    void stop(bool timeout) {
        if(finished)return;
        auto active=request;
        finish({},timeout?"The AI provider timed out. Try again or choose a faster model.":"");
        if(active)active->Cancel();
    }
};
namespace {
class AIRequestClient final:public CefURLRequestClient {
public:
    using Done=std::function<void(int,bool,bool,std::string)>;
    AIRequestClient(Done callback):callback_(std::move(callback)){}
    void OnRequestComplete(CefRefPtr<CefURLRequest> request) override {
        auto callback=std::move(callback_);
        auto response=request->GetResponse();
        if(callback)callback(response?response->GetStatus():0,request->GetRequestStatus()==UR_SUCCESS,overflow_,std::move(body_));
    }
    void OnUploadProgress(CefRefPtr<CefURLRequest>,int64_t,int64_t) override {}
    void OnDownloadProgress(CefRefPtr<CefURLRequest> request,int64_t,int64_t total) override {
        if(total>512000){overflow_=true;request->Cancel();}
    }
    void OnDownloadData(CefRefPtr<CefURLRequest> request,const void* data,size_t count) override {
        if(overflow_||!data)return;
        if(count>512000-body_.size()){overflow_=true;request->Cancel();return;}
        body_.append(static_cast<const char*>(data),count);
    }
    bool GetAuthCredentials(bool,const CefString&,int,const CefString&,const CefString&,CefRefPtr<CefAuthCallback>) override{return false;}
private:
    Done callback_;std::string body_;bool overflow_=false;
    IMPLEMENT_REFCOUNTING(AIRequestClient);
};
class Deadline final:public CefTask {
public:
    explicit Deadline(std::function<void()> callback):callback_(std::move(callback)){}
    void Execute() override{if(callback_)callback_();}
private:
    std::function<void()> callback_;
    IMPLEMENT_REFCOUNTING(Deadline);
};
Json message(const char* role,std::string contents) {
    auto obj=Json::object();obj["role"]=role;obj["content"]=std::move(contents);return obj;
}
}
std::shared_ptr<AICompletion> AICompletion::start(const AIProviderStore& store,AIFeature feature,std::string input,
                                                 std::string instructions,Callback callback,int timeout) {
    auto state=std::make_shared<State>();state->callback=std::move(callback);
    auto result=std::shared_ptr<AICompletion>(new AICompletion(state));
    const auto config=store.configuration(feature);state->provider=config.provider;
    const auto& info=providerInfo(config.provider);
    if(info.isCLI){
        if(cliExecutable(config.provider).empty()){
            state->finish({},std::string(info.title)+" is not installed. Choose another provider in Settings → AI.");
            return result;
        }
        AIProviderConfiguration runConfig=config;
        runConfig.model=trim(runConfig.model);
        runConfig.thinking=cliUsesThinkingFlag(config.provider)?trim(runConfig.thinking):std::string();
        auto hasControl=[](const std::string& s){
            return std::any_of(s.begin(),s.end(),[](unsigned char ch){return ch<32||ch==127;});
        };
        if(hasControl(runConfig.model)||hasControl(runConfig.thinking)){
            state->finish({},"Choose a valid CLI model and thinking level in Settings → AI.");
            return result;
        }
        std::weak_ptr<State> weak=state;
        state->cli=std::make_unique<CLIExecution>(std::move(runConfig),std::move(input),std::move(instructions),timeout,
            [weak](std::string answer,std::string error){
                CefPostTask(TID_UI,new Deadline([weak,answer=std::move(answer),error=std::move(error)]()mutable{
                    if(auto state=weak.lock())state->finish(std::move(answer),std::move(error));
                }));
            },feature!=AIFeature::DescribedExtension);
        return result;
    }
    if(config.model.empty()||!AIProviderStore::validateEndpoint(config.provider,config.endpoint)){
        state->finish({},"Choose a provider and save its model in Settings → AI.");return result;}
    auto credentialFeature=(feature==AIFeature::NotifyMe&&store.sharesSettings())?AIFeature::DescribedExtension:feature;
    std::string error;auto key=store.credential(credentialFeature,config.provider,error);
    if(info.requiresKey&&(!key||key->empty())){
        state->finish({},"Save an API key for "+std::string(info.title)+" in Settings → AI.");return result;}
    Json body=Json::object();body["model"]=config.model;
    Json messages=Json::array();
    auto request=CefRequest::Create();request->SetURL(config.endpoint);request->SetMethod("POST");
    request->SetFlags(UR_FLAG_STOP_ON_REDIRECT|UR_FLAG_SKIP_CACHE|UR_FLAG_NO_RETRY_ON_5XX);
    request->SetReferrer("",REFERRER_POLICY_NO_REFERRER);
    request->SetHeaderByName("Content-Type","application/json",true);
    if(config.provider==AIProvider::Claude){
        body["system"]=std::move(instructions);body["max_tokens"]=timeout<30?1024:8192;
        request->SetHeaderByName("x-api-key",key.value_or(""),true);
        request->SetHeaderByName("anthropic-version","2023-06-01",true);
    }else{
        messages.push(message("system",std::move(instructions)));
        if(key&&!key->empty())request->SetHeaderByName("Authorization","Bearer "+*key,true);
    }
    messages.push(message("user",std::move(input)));body["messages"]=std::move(messages);
    auto serialized=body.dump(-1);
    auto post=CefPostData::Create();auto element=CefPostDataElement::Create();
    element->SetToBytes(serialized.size(),serialized.data());post->AddElement(element);request->SetPostData(post);
    CefRequestContextSettings settings;state->context=CefRequestContext::CreateContext(settings,nullptr);
    std::weak_ptr<State> weak=state;
    auto client=new AIRequestClient([weak](int status,bool success,bool overflow,std::string response){
        auto state=weak.lock();if(!state||state->finished)return;
        const std::string title(providerInfo(state->provider).title);
        if(overflow){state->finish({},"The AI returned a response that was too large.");return;}
        if(status==401||status==403){state->finish({},title+" rejected the API key or model access. Check Settings → AI.");return;}
        if(status==404){state->finish({},title+" could not find the model or endpoint. Check Settings → AI.");return;}
        if(status==429){state->finish({},title+" reached a rate or quota limit. Check your account or try again later.");return;}
        if(status>=500&&status<=599){state->finish({},title+" is temporarily unavailable (HTTP "+std::to_string(status)+").");return;}
        if(status<200||status>=300||!success){state->finish({},"Could not reach "+title+". Check the connection and the endpoint in Settings → AI.");return;}
        Json envelope;
        if(!Json::parse(response,envelope)){state->finish({},"The AI provider returned an invalid response.");return;}
        std::string answer;
        if(state->provider==AIProvider::Claude){
            if(envelope.get("stop_reason").asString()=="max_tokens"){state->finish({},"The AI stopped before completing the result.");return;}
            for(auto& block:envelope.get("content").aval)if(block.get("type").asString()=="text"){
                if(!answer.empty())answer+='\n';answer+=block.get("text").asString();}
        }else if(!envelope.get("choices").aval.empty()){
            const auto& choice=envelope.get("choices").aval.front();
            if(choice.get("finish_reason").asString()=="length"){state->finish({},"The AI stopped before completing the result.");return;}
            answer=choice.get("message").get("content").asString();
        }
        if(answer.empty())state->finish({},"The AI returned no text result.");
        else state->finish(std::move(answer),{});
    });
    state->request=CefURLRequest::Create(request,client,state->context);
    if(!state->request){state->finish({},"Could not reach the AI provider.");return result;}
    CefPostDelayedTask(TID_UI,new Deadline([weak]{if(auto state=weak.lock())state->stop(true);}),timeout*1000);
    return result;
}
AICompletion::~AICompletion(){cancel();}
void AICompletion::cancel(){
    if(state_&&!state_->finished){state_->callback={};state_->stop(false);}
}
std::string describedExtensionInput(std::string description,std::optional<std::string> host,
                                    const std::optional<DescribedExtension>& previous){
    Json input=Json::object();input["description"]=std::move(description);
    if(host)input["currentHost"]=*host;
    if(previous)input["previousExtension"]=previous->toJson();
    return input.dump(-1);
}

std::string_view describedExtensionInstructions(){
    return R"SAFARIUM_PROMPT(You build real, working Chrome Manifest V3 browser extensions for Safarium.
Return ONLY ONE valid JSON object with no markdown fences and no surrounding prose.

Required JSON schema:
{
  "name": "Short Extension Name",
  "summary": "Brief one-sentence description of what the extension does.",
  "sites": ["*"],
  "files": {
    "manifest.json": "{\"manifest_version\":3,\"name\":\"Short Extension Name\",\"version\":\"1.0\",\"description\":\"...\",\"action\":{\"default_title\":\"Short Extension Name\",\"default_popup\":\"popup.html\"},\"content_scripts\":[{\"matches\":[\"<all_urls>\"],\"css\":[\"style.css\"],\"run_at\":\"document_start\"}]}",
    "popup.html": "<!doctype html><html><head><meta charset=\"utf-8\"><style>body{margin:0;padding:14px;width:240px;font:13px -apple-system,sans-serif;}</style></head><body>...</body></html>",
    "style.css": "html, body { background-color: red !important; }"
  }
}

Rules:
- Implement the user's request directly using real Manifest V3 files (manifest.json, popup.html, popup.js, CSS, JS, background.js as needed).
- ALWAYS include "action": {"default_title": "...", "default_popup": "popup.html"} in manifest.json AND provide a real, clean, self-contained popup.html (with popup.js if interactive, such as an on/off toggle, controls, or live status relevant to the extension) so clicking the toolbar icon always opens a real extension popup.
- Every file path referenced in manifest.json (content_scripts js/css, action.default_popup, background.service_worker, options_page) MUST be included as a key in "files".
- All paths in "files" must be clean relative paths (no leading "/", no "..").
- Make extensions self-contained with inline/local code only (no external CDN scripts or remote URLs; remember MV3 CSP forbids inline <script> in popup.html so put popup scripts in popup.js).
- For "sites": use ["*"] when the request applies generally to web pages, or exact lowercase hostnames like ["reddit.com"] when targeting specific sites, or [] to target currentHost.
- Use a plain "name" (max 60 bytes) and plain "summary" (max 180 bytes).
- When "previousExtension" is provided, return the complete updated JSON object with all files needed for the revised extension.)SAFARIUM_PROMPT";
}
} // namespace safarium
