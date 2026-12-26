#include "cli_provider.hpp"
#include <algorithm>
#include <cctype>
#include <chrono>
#include <cerrno>
#include <cstdlib>
#include <fstream>
#include <mutex>
#include <random>
#include <set>
#include <stdexcept>
#include <unordered_map>
#if defined(_WIN32)
#include <windows.h>
#else
#include <fcntl.h>
#include <spawn.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>
extern char** environ;
#endif
namespace safarium {
namespace fs=std::filesystem;
namespace {
std::vector<fs::path> searchDirectories() {
    std::vector<fs::path> raw;
#ifdef _WIN32
    constexpr char separator=';';
    const char* home=std::getenv("USERPROFILE");
#else
    constexpr char separator=':';
    const char* home=std::getenv("HOME");
#endif
    if(home&&*home){
        fs::path base(home);
        raw.push_back(base/".local/bin");
#ifndef _WIN32
        raw.emplace_back("/opt/homebrew/bin");
        raw.emplace_back("/usr/local/bin");
#endif
        for(const auto* suffix:{".npm-global/bin",".bun/bin",".volta/bin",".cargo/bin"})raw.push_back(base/suffix);
#ifdef _WIN32
        raw.push_back(base/"AppData/Roaming/npm");
#else
        raw.emplace_back("/opt/homebrew/opt/node/bin");
#endif
#ifdef __APPLE__
        raw.emplace_back("/Applications/Antigravity.app/Contents/Resources/app/bin");
#endif
        // Support nvm-managed Node CLIs (e.g., codex installed via npm under nvm).
        std::error_code ec;
        auto nvmRoot=base/".nvm/versions/node";
        if(fs::is_directory(nvmRoot,ec)){
            std::vector<std::string> versions;
            for(const auto& entry:fs::directory_iterator(nvmRoot,ec)){
                if(ec)break;
                if(entry.is_directory(ec))versions.push_back(entry.path().filename().string());
            }
            std::sort(versions.begin(),versions.end(),std::greater<>());
            for(const auto& ver:versions)raw.push_back(nvmRoot/ver/"bin");
        }
    }else{
#ifndef _WIN32
        raw.emplace_back("/opt/homebrew/bin");
        raw.emplace_back("/usr/local/bin");
        raw.emplace_back("/opt/homebrew/opt/node/bin");
#endif
#ifdef __APPLE__
        raw.emplace_back("/Applications/Antigravity.app/Contents/Resources/app/bin");
#endif
    }
    if(const auto* path=std::getenv("PATH")){
        std::string value(path);size_t i=0;
        while(i<value.size()){
            auto end=value.find(separator,i);
            auto part=value.substr(i,end-i);if(!part.empty())raw.emplace_back(part);
            if(end==std::string::npos)break;i=end+1;
        }
    }
#ifndef _WIN32
    for(const auto* path:{"/usr/bin","/bin","/usr/sbin","/sbin"})raw.emplace_back(path);
#endif
    std::vector<fs::path> dirs;
    std::set<std::string> seen;
    for(auto& d:raw){
        auto key=d.string();
        if(!key.empty()&&seen.insert(key).second)dirs.push_back(std::move(d));
    }
    return dirs;
}
std::string readBounded(const fs::path& path,size_t limit=512000) {
    std::error_code ec;
    auto size=fs::file_size(path,ec);if(ec||size>limit)return {};
    std::ifstream file(path,std::ios::binary);
    return {std::istreambuf_iterator<char>(file),std::istreambuf_iterator<char>()};
}
struct RunFiles {
    fs::path directory, input, output,error,last;
    RunFiles(){
        directory=fs::temp_directory_path()/("safarium-completion-"+std::to_string(std::random_device{}())+"-"+std::to_string(std::random_device{}()));
        if(!fs::create_directory(directory))throw std::runtime_error("Could not prepare the provider request.");
#ifndef _WIN32
        fs::permissions(directory,fs::perms::owner_all,fs::perm_options::replace);
#endif
        input=directory/"input";output=directory/"output";error=directory/"error";last=directory/"last";
    }
    ~RunFiles(){std::error_code ec;fs::remove_all(directory,ec);}
};
bool tooLarge(const RunFiles& files) {
    for(auto& file:{files.output,files.error,files.last}) {
        std::error_code ec;auto size=fs::file_size(file,ec);
        if(!ec&&size>512000)return true;
    }
    return false;
}
std::string pathText(const fs::path& path){auto data=path.u8string();return {data.begin(),data.end()};}
#ifdef _WIN32
std::wstring wide(std::string_view text) {
    if(text.empty())return {};
    int count=MultiByteToWideChar(CP_UTF8,MB_ERR_INVALID_CHARS,text.data(),int(text.size()),nullptr,0);
    if(!count)throw std::runtime_error("Invalid text for the provider request.");
    std::wstring result(count,L'\0');
    MultiByteToWideChar(CP_UTF8,MB_ERR_INVALID_CHARS,text.data(),int(text.size()),result.data(),count);
    return result;
}
std::wstring quote(const std::wstring& value) {
    std::wstring result=L"\"";size_t slash=0;
    for(wchar_t ch:value){
        if(ch==L'\\'){++slash;continue;}
        result.append(ch==L'"'?2*slash+1:slash,L'\\');slash=0;result+=ch;
    }
    result.append(slash*2,L'\\');result+=L'"';return result;
}
int execute(const fs::path& exe,const std::vector<std::string>& args,const RunFiles& files,
            const std::atomic_bool& cancelled,int seconds) {
    struct Handle {
        HANDLE value=INVALID_HANDLE_VALUE;
        ~Handle(){if(value&&value!=INVALID_HANDLE_VALUE)CloseHandle(value);}
        explicit operator bool()const{return value&&value!=INVALID_HANDLE_VALUE;}
    };
    SECURITY_ATTRIBUTES attributes{sizeof(attributes),nullptr,TRUE};
    Handle input{CreateFileW(files.input.c_str(),GENERIC_READ,FILE_SHARE_READ,&attributes,OPEN_EXISTING,FILE_ATTRIBUTE_NORMAL,nullptr)};
    Handle output{CreateFileW(files.output.c_str(),GENERIC_WRITE,FILE_SHARE_READ,&attributes,CREATE_ALWAYS,FILE_ATTRIBUTE_NORMAL,nullptr)};
    Handle error{CreateFileW(files.error.c_str(),GENERIC_WRITE,FILE_SHARE_READ,&attributes,CREATE_ALWAYS,FILE_ATTRIBUTE_NORMAL,nullptr)};
    Handle job{CreateJobObjectW(nullptr,nullptr)};
    if(!input||!output||!error||!job)throw std::runtime_error("Could not prepare the provider process.");
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};limits.BasicLimitInformation.LimitFlags=JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if(!SetInformationJobObject(job.value,JobObjectExtendedLimitInformation,&limits,sizeof(limits)))
        throw std::runtime_error("Could not prepare the provider process.");
    auto command=quote(exe.wstring());for(const auto& arg:args)command+=L" "+quote(wide(arg));
    STARTUPINFOEXW startup{};startup.StartupInfo.cb=sizeof(startup);startup.StartupInfo.dwFlags=STARTF_USESTDHANDLES;
    startup.StartupInfo.hStdInput=input.value;startup.StartupInfo.hStdOutput=output.value;startup.StartupInfo.hStdError=error.value;
    SIZE_T bytes=0;InitializeProcThreadAttributeList(nullptr,1,0,&bytes);
    std::vector<unsigned char> buffer(bytes);
    startup.lpAttributeList=reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(buffer.data());
    if(!InitializeProcThreadAttributeList(startup.lpAttributeList,1,0,&bytes))throw std::runtime_error("Could not prepare provider handles.");
    struct Attributes { LPPROC_THREAD_ATTRIBUTE_LIST p;~Attributes(){DeleteProcThreadAttributeList(p);} } guard{startup.lpAttributeList};
    HANDLE inherited[]={input.value,output.value,error.value};
    if(!UpdateProcThreadAttribute(startup.lpAttributeList,0,PROC_THREAD_ATTRIBUTE_HANDLE_LIST,inherited,sizeof(inherited),nullptr,nullptr))
        throw std::runtime_error("Could not prepare provider handles.");
    PROCESS_INFORMATION process{};
    if(!CreateProcessW(exe.c_str(),command.data(),nullptr,nullptr,TRUE,CREATE_NO_WINDOW|CREATE_SUSPENDED|EXTENDED_STARTUPINFO_PRESENT,
                       nullptr,files.directory.c_str(),&startup.StartupInfo,&process))throw std::runtime_error("Could not start the provider.");
    Handle proc{process.hProcess},thread{process.hThread};
    if(!AssignProcessToJobObject(job.value,proc.value)){TerminateProcess(proc.value,1);throw std::runtime_error("Could not isolate provider lifetime.");}
    ResumeThread(thread.value);
    const auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(seconds);
    while(WaitForSingleObject(proc.value,25)==WAIT_TIMEOUT){
        if(cancelled||std::chrono::steady_clock::now()>=deadline||tooLarge(files)){
            TerminateJobObject(job.value,1);WaitForSingleObject(proc.value,1000);
            if(cancelled)return -1;
            throw std::runtime_error(tooLarge(files)?"The provider response was too large.":"The provider timed out.");
        }
    }
    DWORD status=1;GetExitCodeProcess(proc.value,&status);return int(status);
}
#else
int execute(const fs::path& exe,const std::vector<std::string>& args,const RunFiles& files,
            const std::atomic_bool& cancelled,int seconds) {
    posix_spawn_file_actions_t actions;posix_spawn_file_actions_init(&actions);
    posix_spawnattr_t attributes;posix_spawnattr_init(&attributes);
    struct Cleanup {
        posix_spawn_file_actions_t* actions;posix_spawnattr_t* attrs;
        ~Cleanup(){posix_spawn_file_actions_destroy(actions);posix_spawnattr_destroy(attrs);}
    } cleanup{&actions,&attributes};
    if(posix_spawn_file_actions_addopen(&actions,STDIN_FILENO,files.input.c_str(),O_RDONLY,0)||
       posix_spawn_file_actions_addopen(&actions,STDOUT_FILENO,files.output.c_str(),O_WRONLY|O_CREAT|O_TRUNC,0600)||
       posix_spawn_file_actions_addopen(&actions,STDERR_FILENO,files.error.c_str(),O_WRONLY|O_CREAT|O_TRUNC,0600)||
       posix_spawn_file_actions_addchdir_np(&actions,files.directory.c_str())||
       posix_spawnattr_setflags(&attributes,POSIX_SPAWN_SETPGROUP)||posix_spawnattr_setpgroup(&attributes,0))
        throw std::runtime_error("Could not prepare the provider process.");
    std::vector<std::string> values{pathText(exe)};values.insert(values.end(),args.begin(),args.end());
    std::vector<char*> argv;for(auto& v:values)argv.push_back(v.data());argv.push_back(nullptr);
    // GUI-launched macOS apps receive a minimal PATH (/usr/bin:/bin); enrich child PATH so
    // Node/Homebrew/nvm-based CLIs (codex, claude, agy) resolve #!/usr/bin/env node reliably.
    std::vector<std::string> envStrings;
    if(environ){
        for(char** p=environ;*p;++p){
            std::string_view entry(*p);
            if(entry.starts_with("PATH=")||entry.starts_with("TERM=")||entry.starts_with("NO_COLOR="))continue;
            envStrings.emplace_back(entry);
        }
    }
    std::string joinedPath="PATH=";
    bool firstDir=true;
    for(const auto& d:searchDirectories()){
        auto t=pathText(d);
        if(t.empty())continue;
        if(!firstDir)joinedPath+=':';
        joinedPath+=t;
        firstDir=false;
    }
    envStrings.push_back(std::move(joinedPath));
    envStrings.emplace_back("TERM=xterm-256color");
    envStrings.emplace_back("NO_COLOR=1");
    std::vector<char*> envp;envp.reserve(envStrings.size()+1);
    for(auto& e:envStrings)envp.push_back(e.data());
    envp.push_back(nullptr);
    pid_t pid;
    if(posix_spawn(&pid,exe.c_str(),&actions,&attributes,argv.data(),envp.data()))throw std::runtime_error("Could not start the provider.");
    const auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(seconds);
    int status=0;
    for(;;){
        auto ret=waitpid(pid,&status,WNOHANG);
        if(ret==pid)break;
        if(ret<0){if(errno==EINTR)continue;kill(-pid,SIGKILL);throw std::runtime_error("Could not read provider process status.");}
        if(cancelled||std::chrono::steady_clock::now()>=deadline||tooLarge(files)){
            kill(-pid,SIGKILL);while(waitpid(pid,&status,0)<0&&errno==EINTR){}
            if(cancelled)return -1;
            throw std::runtime_error(tooLarge(files)?"The provider response was too large.":"The provider timed out.");
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(25));
    }
    return WIFEXITED(status)?WEXITSTATUS(status):1;
}
#endif
std::vector<std::string> buildCLIArguments(const AIProviderConfiguration& config,std::string input,std::string instructions,
                                           bool notificationSetup,const std::string& codexOutputPath,std::string& stdinText) {
    std::vector<std::string> args;
    stdinText.clear();
    auto combined=instructions+"\n\nTask data JSON:\n"+input+"\n\nReturn only the single JSON object with no extra text.";
    if(config.provider==AIProvider::ClaudeCode) {
        args={"-p",std::move(input),"--output-format","text","--tools","","--no-session-persistence",
              "--setting-sources","","--system-prompt",std::move(instructions)};
        if(!config.model.empty())args.insert(args.end(),{"--model",config.model});
        if(!config.thinking.empty())args.insert(args.end(),{"--effort",config.thinking});
    } else if(config.provider==AIProvider::Codex) {
        args={"exec","--skip-git-repo-check","--sandbox","read-only","--color","never"};
        if(!config.model.empty())args.insert(args.end(),{"--model",config.model});
        if(!config.thinking.empty())args.insert(args.end(),{"-c","model_reasoning_effort=\""+config.thinking+"\""});
        if(notificationSetup){
            args.insert(args.end(),{"--ignore-user-config","-c","approval_policy=\"never\"","-c","web_search=\"disabled\"",
                                    "--disable","shell_tool","--disable","apps","--disable","plugins"});
        }
        if(!codexOutputPath.empty())args.insert(args.end(),{"--output-last-message",codexOutputPath});
        args.push_back("-");
        stdinText=std::move(combined);
    } else {
        if(!config.model.empty())args.insert(args.end(),{"--model",config.model});
        if(notificationSetup){
            args.insert(args.end(),{"--mode","plan","--sandbox","--settings",
                R"DENY({"permissions":{"deny":["read_file(*)","write_file(*)","read_url(*)","execute_url(*)","command(*)","mcp(*)"]}})DENY"});
        }
        args.insert(args.end(),{"--output-format","text","--disable-slash-commands","--print",std::move(combined)});
    }
    return args;
}
std::vector<std::string> arguments(const AIProviderConfiguration& config,std::string input,std::string instructions,
                                   const RunFiles& files,bool notificationSetup) {
    std::string stdinText;
    auto args=buildCLIArguments(config,std::move(input),std::move(instructions),notificationSetup,pathText(files.last),stdinText);
    std::ofstream stdinFile(files.input,std::ios::binary);
    if(!stdinText.empty())stdinFile<<stdinText;
    stdinFile.close();
    if(!stdinFile)throw std::runtime_error("Could not prepare provider input.");
    return args;
}
}
fs::path cliExecutable(AIProvider provider) {
    if(!providerInfo(provider).isCLI)return {};
    const char* name=provider==AIProvider::Antigravity?"agy":provider==AIProvider::ClaudeCode?"claude":"codex";
    for(const auto& dir:searchDirectories()){
        if(!dir.is_absolute())continue;
#ifdef _WIN32
        auto candidate=dir/(std::string(name)+".exe");
#else
        auto candidate=dir/name;
#endif
        std::error_code ec;
        if(!fs::is_regular_file(candidate,ec))continue;
#ifndef _WIN32
        if(access(candidate.c_str(),X_OK)!=0)continue;
#endif
        return candidate;
    }
    return {};
}
namespace {
const std::vector<std::string>& thinkingOrder() {
    static const std::vector<std::string> order = {"none","minimal","low","medium","high","xhigh","max","ultra"};
    return order;
}

int thinkingRank(const std::string& level) {
    const auto& order = thinkingOrder();
    auto it = std::find(order.begin(), order.end(), level);
    return it == order.end() ? 99 : int(it - order.begin());
}

std::string trimAscii(std::string_view s) {
    size_t a = 0, b = s.size();
    while (a < b && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
    while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
    return std::string(s.substr(a, b - a));
}

std::string readCodexDefaultModel(const fs::path& path) {
    std::ifstream in(path);
    if (!in) return {};
    std::string line;
    while (std::getline(in, line)) {
        std::string trimmed = trimAscii(line);
        if (trimmed.rfind("model", 0) != 0 || trimmed.rfind("model_", 0) == 0) continue;
        auto eq = trimmed.find('=');
        if (eq == std::string::npos) continue;
        if (trimAscii(std::string_view(trimmed).substr(0, eq)) != "model") continue;
        std::string val = trimAscii(std::string_view(trimmed).substr(eq + 1));
        while (!val.empty() && (val.front() == '"' || val.front() == '\'')) val.erase(val.begin());
        while (!val.empty() && (val.back() == '"' || val.back() == '\'')) val.pop_back();
        if (!val.empty()) return val;
    }
    return {};
}

std::vector<CLIModelOption> loadCodexCachedModels() {
    const auto* home = std::getenv(
#ifdef _WIN32
        "USERPROFILE"
#else
        "HOME"
#endif
    );
    const std::string configModel = home ? readCodexDefaultModel(fs::path(home) / ".codex/config.toml") : std::string();
    const std::string defaultTitle = configModel.empty() ? "Automatic (default)" : ("Automatic (" + configModel + ")");
    std::vector<CLIModelOption> options{{"", defaultTitle, {}, ""}};
    std::set<std::string> seen{""};
    const std::vector<std::string> codexCommon = {"low","medium","high","xhigh"};

    Json cache;
    if (home && Json::parse(readBounded(fs::path(home) / ".codex/models_cache.json", 4 * 1024 * 1024), cache)) {
        for (const auto& model : cache.get("models").aval) {
            auto id = model.get("slug").asString();
            if (id.empty() || model.get("visibility").asString() == "hide" || !seen.insert(id).second) continue;
            auto display = model.get("display_name").asString();
            if (display.empty()) display = id;
            CLIModelOption option{id, display, {}, model.get("default_reasoning_level").asString()};
            for (const auto& level : model.get("supported_reasoning_levels").aval) {
                auto effort = level.get("effort").asString();
                if (!effort.empty()) option.thinkingLevels.push_back(effort);
            }
            options.push_back(std::move(option));
        }
    }
    if (!configModel.empty() && seen.insert(configModel).second) {
        options.push_back({configModel, configModel, codexCommon, ""});
    }
    bool setAuto = false;
    if (!configModel.empty()) {
        for (size_t i = 1; i < options.size(); ++i) {
            if (options[i].id == configModel && !options[i].thinkingLevels.empty()) {
                options[0].thinkingLevels = options[i].thinkingLevels;
                options[0].defaultThinking = options[i].defaultThinking;
                setAuto = true;
                break;
            }
        }
    }
    if (!setAuto) {
        std::vector<std::vector<std::string>> listed;
        for (size_t i = 1; i < options.size(); ++i) {
            if (!options[i].thinkingLevels.empty()) listed.push_back(options[i].thinkingLevels);
        }
        if (!listed.empty()) {
            std::vector<std::string> common;
            for (const auto& lvl : listed.front()) {
                bool allHave = true;
                for (size_t j = 1; j < listed.size(); ++j) {
                    if (std::find(listed[j].begin(), listed[j].end(), lvl) == listed[j].end()) {
                        allHave = false;
                        break;
                    }
                }
                if (allHave) common.push_back(lvl);
            }
            options[0].thinkingLevels = common.empty() ? codexCommon : common;
        } else {
            options[0].thinkingLevels = codexCommon;
        }
    }
    return options;
}

std::vector<CLIModelOption> fallbackCLIModels(AIProvider provider) {
    if (provider == AIProvider::ClaudeCode) {
        const std::vector<std::string> levels = {"low","medium","high","xhigh","max"};
        std::vector<CLIModelOption> result{{"", "Automatic (default)", levels, ""}};
        for (const auto& [id, title] : std::vector<std::pair<std::string,std::string>>{
                {"sonnet","Claude Sonnet (latest)"},
                {"opus","Claude Opus (latest)"},
                {"haiku","Claude Haiku (latest)"},
                {"fable","Claude Fable (latest)"}}) {
            result.push_back({id, title, levels, ""});
        }
        return result;
    }
    if (provider == AIProvider::Antigravity) {
        return groupCLIThinkingVariants({
            {"", "Automatic (default)", {}, ""},
            {"gemini-4-hydrogen-low", "Gemini 4 Hydrogen (Low)", {}, ""},
            {"gemini-4-hydrogen-medium", "Gemini 4 Hydrogen (Medium)", {}, ""},
            {"gemini-4-hydrogen-high", "Gemini 4 Hydrogen (High)", {}, ""},
            {"gemini-4-hydrogen-xhigh", "Gemini 4 Hydrogen (XHigh)", {}, ""},
            {"gemini-4-neon-low", "Gemini 4 Neon (Low)", {}, ""},
            {"gemini-4-neon-medium", "Gemini 4 Neon (Medium)", {}, ""},
            {"gemini-4-neon-high", "Gemini 4 Neon (High)", {}, ""},
            {"gemini-4-neon-xhigh", "Gemini 4 Neon (XHigh)", {}, ""},
            {"gemini-4-carbon-low", "Gemini 4 Carbon (Low)", {}, ""},
            {"gemini-4-carbon-medium", "Gemini 4 Carbon (Medium)", {}, ""},
            {"gemini-4-carbon-high", "Gemini 4 Carbon (High)", {}, ""},
            {"gemini-helium-low", "Gemini Helium (Low)", {}, ""},
            {"gemini-helium-medium", "Gemini Helium (Medium)", {}, ""},
            {"gemini-helium-high", "Gemini Helium (High)", {}, ""},
            {"gemini-helium-xhigh", "Gemini Helium (XHigh)", {}, ""},
            {"claude-sonnet-5-5-low", "Claude Sonnet 5.5 (Low)", {}, ""},
            {"claude-sonnet-5-5-medium", "Claude Sonnet 5.5 (Medium)", {}, ""},
            {"claude-sonnet-5-5-high", "Claude Sonnet 5.5 (High)", {}, ""},
            {"claude-opus-5-5-low", "Claude Opus 5.5 (Low)", {}, ""},
            {"claude-opus-5-5-medium", "Claude Opus 5.5 (Medium)", {}, ""},
            {"claude-opus-5-5-high", "Claude Opus 5.5 (High)", {}, ""},
        });
    }
    if (provider == AIProvider::Codex) {
        auto cached = loadCodexCachedModels();
        if (!cached.empty()) return cached;
        return {{"", "Automatic (default)", {"low","medium","high","xhigh"}, ""}};
    }
    return {};
}

std::vector<CLIModelOption> fetchAntigravityModelsSync() {
    auto exe = cliExecutable(AIProvider::Antigravity);
    if (exe.empty()) return {};
    try {
        RunFiles files;
        std::ofstream(files.input, std::ios::binary).close();
        std::atomic_bool cancelled{false};
        int status = execute(exe, {"models"}, files, cancelled, 8);
        if (status != 0) return {};
        auto out = readBounded(files.output, 256 * 1024);
        auto parsed = parseAntigravityModelsOutput(out);
        if (parsed.empty()) return {};
        return groupCLIThinkingVariants(parsed);
    } catch (...) {
        return {};
    }
}

struct CachedModelList {
    std::vector<CLIModelOption> models;
    std::chrono::steady_clock::time_point fetchedAt{};
};

std::mutex& modelCacheMutex() {
    static std::mutex m;
    return m;
}
std::unordered_map<int, CachedModelList>& modelCacheMap() {
    static std::unordered_map<int, CachedModelList> map;
    return map;
}
constexpr auto kModelCacheTTL = std::chrono::minutes(5);
} // namespace

bool cliUsesThinkingFlag(AIProvider provider) {
    return provider == AIProvider::Codex || provider == AIProvider::ClaudeCode;
}

std::string cliThinkingTitle(const std::string& level) {
    if (level == "none") return "None";
    if (level == "minimal") return "Minimal";
    if (level == "low") return "Low";
    if (level == "medium") return "Medium";
    if (level == "high") return "High";
    if (level == "xhigh") return "Extra High";
    if (level == "max") return "Max";
    if (level == "ultra") return "Ultra";
    std::string out = level;
    if (!out.empty()) out[0] = char(std::toupper(static_cast<unsigned char>(out[0])));
    return out;
}

bool splitCLIThinkingSuffix(const std::string& id, std::string& base, std::string& level) {
    auto dash = id.rfind('-');
    if (dash == std::string::npos || dash == 0 || dash + 1 >= id.size()) return false;
    std::string tail = id.substr(dash + 1);
    const auto& order = thinkingOrder();
    if (std::find(order.begin(), order.end(), tail) == order.end()) return false;
    base = id.substr(0, dash);
    level = std::move(tail);
    return true;
}

std::vector<CLIModelOption> groupCLIThinkingVariants(const std::vector<CLIModelOption>& options) {
    std::vector<CLIModelOption> result;
    std::unordered_map<std::string, size_t> indexByBase;
    for (const auto& option : options) {
        std::string base, level;
        if (!splitCLIThinkingSuffix(option.id, base, level)) {
            result.push_back(option);
            continue;
        }
        auto it = indexByBase.find(base);
        if (it != indexByBase.end()) {
            auto& levels = result[it->second].thinkingLevels;
            if (std::find(levels.begin(), levels.end(), level) == levels.end())
                levels.push_back(level);
        } else {
            std::string title = option.title;
            auto open = title.rfind(" (");
            if (open != std::string::npos && !title.empty() && title.back() == ')') {
                title = title.substr(0, open);
            }
            indexByBase[base] = result.size();
            result.push_back({base, title, {level}, ""});
        }
    }
    for (auto& opt : result) {
        if (opt.thinkingLevels.empty()) continue;
        std::sort(opt.thinkingLevels.begin(), opt.thinkingLevels.end(),
                  [](const std::string& a, const std::string& b) { return thinkingRank(a) < thinkingRank(b); });
        bool hasHigh = std::find(opt.thinkingLevels.begin(), opt.thinkingLevels.end(), "high") != opt.thinkingLevels.end();
        opt.defaultThinking = hasHigh ? "high" : opt.thinkingLevels.back();
    }
    return result;
}

std::vector<CLIModelOption> parseAntigravityModelsOutput(const std::string& text) {
    std::vector<CLIModelOption> options{{"", "Automatic (default)", {}, ""}};
    std::set<std::string> seen{""};
    size_t pos = 0;
    while (pos < text.size()) {
        size_t end = text.find('\n', pos);
        if (end == std::string::npos) end = text.size();
        std::string_view line(text.data() + pos, end - pos);
        pos = end + 1;
        std::string id, title;
        auto tab = line.find('\t');
        if (tab != std::string_view::npos) {
            id = trimAscii(line.substr(0, tab));
            title = trimAscii(line.substr(tab + 1));
        } else {
            // Handle space-aligned output as a fallback (2+ spaces separating ID and display name).
            auto trimmed = trimAscii(line);
            auto sep = trimmed.find("  ");
            if (sep != std::string::npos) {
                id = trimAscii(std::string_view(trimmed).substr(0, sep));
                title = trimAscii(std::string_view(trimmed).substr(sep + 2));
            }
        }
        if (id.empty() || title.empty() || !seen.insert(id).second) continue;
        options.push_back({std::move(id), std::move(title), {}, ""});
    }
    return options.size() > 1 ? options : std::vector<CLIModelOption>{};
}

bool isValidCLIModelSelection(AIProvider provider, const std::string& model, const std::string& thinking,
                              const std::vector<CLIModelOption>& options) {
    if (cliUsesThinkingFlag(provider)) {
        auto it = std::find_if(options.begin(), options.end(),
                               [&](const auto& opt) { return opt.id == model; });
        if (it == options.end()) return false;
        if (!thinking.empty() &&
            std::find(it->thinkingLevels.begin(), it->thinkingLevels.end(), thinking) == it->thinkingLevels.end())
            return false;
        return true;
    }
    // Antigravity encodes thinking level into the model ID; thinking flag must be empty.
    if (!thinking.empty()) return false;
    for (const auto& opt : options) {
        if (opt.id == model && opt.thinkingLevels.empty()) return true;
        if (!opt.thinkingLevels.empty()) {
            std::string base, level;
            if (splitCLIThinkingSuffix(model, base, level) && base == opt.id &&
                std::find(opt.thinkingLevels.begin(), opt.thinkingLevels.end(), level) != opt.thinkingLevels.end()) {
                return true;
            }
        }
    }
    return false;
}

void invalidateCLIModelCache(AIProvider provider) {
    std::lock_guard<std::mutex> lock(modelCacheMutex());
    modelCacheMap().erase(static_cast<int>(provider));
}

std::vector<CLIModelOption> cliModels(AIProvider provider, bool refresh) {
    const int key = static_cast<int>(provider);
    if (!refresh) {
        std::lock_guard<std::mutex> lock(modelCacheMutex());
        auto it = modelCacheMap().find(key);
        if (it != modelCacheMap().end() && !it->second.models.empty() &&
            (std::chrono::steady_clock::now() - it->second.fetchedAt) < kModelCacheTTL) {
            return it->second.models;
        }
        if (provider == AIProvider::Antigravity) {
            return fallbackCLIModels(provider);
        }
    }
    std::vector<CLIModelOption> discovered;
    if (provider == AIProvider::Antigravity) {
        discovered = fetchAntigravityModelsSync();
    } else if (provider == AIProvider::Codex) {
        discovered = loadCodexCachedModels();
    } else if (provider == AIProvider::ClaudeCode) {
        discovered = fallbackCLIModels(AIProvider::ClaudeCode);
    }
    if (discovered.empty()) discovered = fallbackCLIModels(provider);
    if (!discovered.empty()) {
        std::lock_guard<std::mutex> lock(modelCacheMutex());
        modelCacheMap()[key] = {discovered, std::chrono::steady_clock::now()};
    }
    return discovered;
}

void fetchCLIModelsAsync(AIProvider provider, std::function<void(std::vector<CLIModelOption>)> done) {
    if (!done) return;
    std::thread([provider, done = std::move(done)]() mutable {
        auto models = cliModels(provider, true);
        done(std::move(models));
    }).detach();
}
std::vector<std::string> cliArgumentsFor(const AIProviderConfiguration& config,std::string input,std::string instructions,
                                         bool notificationSetup,const std::string& codexOutputPath) {
    std::string stdinText;
    return buildCLIArguments(config,std::move(input),std::move(instructions),notificationSetup,codexOutputPath,stdinText);
}

std::string formatCLIError(AIProvider provider,const std::string& stderrText,const std::string& stdoutText,int exitCode) {
    const std::string title(providerInfo(provider).title);
    std::string combined=stderrText+"\n"+stdoutText;
    for(char& ch:combined)ch=char(std::tolower(static_cast<unsigned char>(ch)));
    if(combined.find("not logged in")!=std::string::npos||combined.find("login")!=std::string::npos||
       combined.find("sign in")!=std::string::npos||combined.find("authenticate")!=std::string::npos||
       combined.find("unauthorized")!=std::string::npos){
        return "Sign in to "+title+" first, then try again.";
    }
    if(combined.find("rate limit")!=std::string::npos||combined.find("usage limit")!=std::string::npos||
       combined.find("quota")!=std::string::npos||combined.find("429")!=std::string::npos){
        return title+" reached a rate or quota limit. Try again later or switch providers in Settings → AI.";
    }
    size_t pos=0;
    while(pos<stderrText.size()){
        size_t end=stderrText.find('\n',pos);
        if(end==std::string::npos)end=stderrText.size();
        std::string line=trimAscii(std::string_view(stderrText).substr(pos,end-pos));
        pos=end+1;
        if(line.empty())continue;
        std::string low=line;
        for(char& ch:low)ch=char(std::tolower(static_cast<unsigned char>(ch)));
        if(low.rfind("warning:",0)==0)continue;
        if(line.size()<=180)return title+" failed: "+line;
        break;
    }
    return title+" could not complete the request (exit "+std::to_string(exitCode)+"). Make sure you are signed in and try again.";
}

CLIExecution::CLIExecution(AIProviderConfiguration config,std::string input,std::string instructions,int seconds,Done done,
                           bool notificationSetup)
    :cancelled_(std::make_shared<std::atomic_bool>(false)){
    worker_=std::thread([config=std::move(config),input=std::move(input),instructions=std::move(instructions),seconds,
                         done=std::move(done),cancelled=cancelled_,notificationSetup]{
        std::string value,error;
        const std::string title(providerInfo(config.provider).title);
        try{
            auto executable=cliExecutable(config.provider);
            if(executable.empty())throw std::runtime_error(title+" is not installed. Choose another provider in Settings → AI.");
            RunFiles files;
            auto args=arguments(config,std::move(input),std::move(instructions),files,notificationSetup);
            auto status=execute(executable,args,files,*cancelled,seconds);
            if(status!=0&&!(*cancelled)){
                auto stderrText=readBounded(files.error,128*1024);
                auto stdoutText=readBounded(files.output,128*1024);
                throw std::runtime_error(formatCLIError(config.provider,stderrText,stdoutText,status));
            }
            if(!(*cancelled)){
                if(config.provider==AIProvider::Codex)value=trimAscii(readBounded(files.last));
                if(value.empty())value=trimAscii(readBounded(files.output));
                if(value.empty())error=title+" returned no result. Make sure you are signed in and try again.";
            }
        }catch(const std::exception& e){error=e.what();}
        if(!(*cancelled))done(std::move(value),std::move(error));
    });
}
CLIExecution::~CLIExecution(){cancel();}
void CLIExecution::cancel(){*cancelled_=true;if(worker_.joinable())worker_.join();}
} // namespace safarium
