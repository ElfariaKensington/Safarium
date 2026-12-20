#include "cli_provider.hpp"
#include <algorithm>
#include <chrono>
#include <cerrno>
#include <cstdlib>
#include <fstream>
#include <random>
#include <set>
#include <stdexcept>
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
    std::vector<fs::path> dirs;
#ifdef _WIN32
    constexpr char separator=';';
    const char* home=std::getenv("USERPROFILE");
#else
    constexpr char separator=':';
    const char* home=std::getenv("HOME");
    for(const auto* path:{"/opt/homebrew/bin","/usr/local/bin","/usr/bin","/bin"})dirs.emplace_back(path);
#endif
    if(home&&*home){
        fs::path base(home);
        for(const auto* suffix:{".local/bin",".npm-global/bin",".bun/bin",".volta/bin",".cargo/bin"})dirs.push_back(base/suffix);
#ifdef _WIN32
        dirs.push_back(base/"AppData/Roaming/npm");
#endif
    }
#ifdef __APPLE__
    dirs.emplace_back("/Applications/Antigravity.app/Contents/Resources/app/bin");
#endif
    if(const auto* path=std::getenv("PATH")){
        std::string value(path);size_t i=0;
        while(i<value.size()){
            auto end=value.find(separator,i);
            auto part=value.substr(i,end-i);if(!part.empty())dirs.emplace_back(part);
            if(end==std::string::npos)break;i=end+1;
        }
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
    pid_t pid;
    if(posix_spawn(&pid,exe.c_str(),&actions,&attributes,argv.data(),environ))throw std::runtime_error("Could not start the provider.");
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
std::vector<std::string> arguments(const AIProviderConfiguration& config,std::string input,std::string instructions,const RunFiles& files) {
    std::vector<std::string> args;
    auto combined=instructions+"\n\nTask data JSON:\n"+input+"\n\nReturn only the single JSON object with no extra text.";
    if(config.provider==AIProvider::ClaudeCode) {
        args={"-p",std::move(input),"--output-format","text","--tools","","--no-session-persistence",
              "--setting-sources","","--system-prompt",std::move(instructions)};
        if(!config.thinking.empty())args.insert(args.end(),{"--effort",config.thinking});
    } else if(config.provider==AIProvider::Codex) {
        args={"exec","--skip-git-repo-check","--sandbox","read-only","--color","never",
              "--ignore-user-config","-c","approval_policy=\"never\"","-c","web_search=\"disabled\"",
              "--disable","shell_tool","--disable","apps","--disable","plugins",
              "--output-last-message",pathText(files.last)};
        if(!config.thinking.empty())args.insert(args.end(),{"-c","model_reasoning_effort=\""+config.thinking+"\""});
    } else {
        // Source notification setup already uses these text-only provider permissions.
        args={"--mode","plan","--sandbox","--settings",R"DENY({"permissions":{"deny":["read_file(*)","write_file(*)","read_url(*)","execute_url(*)","command(*)","mcp(*)"]}})DENY",
              "--output-format","text","--disable-slash-commands","--print",std::move(combined)};
    }
    if(!config.model.empty()){
        // Insert before the prompt token for print-based providers.
        auto model=config.model;
        if(config.provider==AIProvider::Codex)args.insert(args.end(),{"--model",model});
        else args.insert(args.begin(),{"--model",model});
    }
    std::ofstream stdinFile(files.input,std::ios::binary);
    if(config.provider==AIProvider::Codex){stdinFile<<combined;args.push_back("-");}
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
std::vector<CLIModelOption> cliModels(AIProvider provider) {
    std::vector<CLIModelOption> result{{"","Automatic (default)",{}}};
    if(provider==AIProvider::ClaudeCode){
        const std::vector<std::string> levels={"low","medium","high","xhigh","max"};result[0].thinkingLevels=levels;
        for(const auto& [id,title]:std::vector<std::pair<std::string,std::string>>{{"sonnet","Claude Sonnet (latest)"},{"opus","Claude Opus (latest)"},{"haiku","Claude Haiku (latest)"},{"fable","Claude Fable (latest)"}})
            result.push_back({id,title,levels});
    }else if(provider==AIProvider::Antigravity){
        for(const auto& [id,title]:std::vector<std::pair<std::string,std::string>>{{"gemini-4-hydrogen-high","Gemini 4 Hydrogen (High)"},{"gemini-4-neon-high","Gemini 4 Neon (High)"},{"gemini-4-carbon-high","Gemini 4 Carbon (High)"},{"claude-sonnet-5-5-high","Claude Sonnet 5.5 (High)"},{"claude-opus-5-5-high","Claude Opus 5.5 (High)"}})
            result.push_back({id,title,{}});
    }else if(provider==AIProvider::Codex){
        result[0].thinkingLevels={"low","medium","high","xhigh"};
        const auto* home=std::getenv(
#ifdef _WIN32
            "USERPROFILE"
#else
            "HOME"
#endif
        );
        Json cache;
        if(home&&Json::parse(readBounded(fs::path(home)/".codex/models_cache.json",4*1024*1024),cache)){
            std::set<std::string> seen{""};
            for(const auto& model:cache.get("models").aval){
                auto id=model.get("slug").asString();
                if(id.empty()||model.get("visibility").asString()=="hide"||!seen.insert(id).second)continue;
                CLIModelOption option{id,model.get("display_name").asString(id),{}};
                for(const auto& level:model.get("supported_reasoning_levels").aval){
                    auto effort=level.get("effort").asString();
                    if(!effort.empty())option.thinkingLevels.push_back(effort);
                }
                result.push_back(std::move(option));
            }
        }
    }
    return result;
}
CLIExecution::CLIExecution(AIProviderConfiguration config,std::string input,std::string instructions,int seconds,Done done)
    :cancelled_(std::make_shared<std::atomic_bool>(false)){
    worker_=std::thread([config=std::move(config),input=std::move(input),instructions=std::move(instructions),seconds,
                         done=std::move(done),cancelled=cancelled_]{
        std::string value,error;
        try{
            auto executable=cliExecutable(config.provider);
            if(executable.empty())throw std::runtime_error("The selected CLI is not installed.");
            RunFiles files;
            auto args=arguments(config,std::move(input),std::move(instructions),files);
            auto status=execute(executable,args,files,*cancelled,seconds);
            if(status!=0&&!(*cancelled))throw std::runtime_error("The provider could not complete the request. Make sure you are signed in and try again.");
            if(!(*cancelled)){
                if(config.provider==AIProvider::Codex)value=readBounded(files.last);
                if(value.empty())value=readBounded(files.output);
                if(value.empty())error="The provider returned no result.";
            }
        }catch(const std::exception& e){error=e.what();}
        if(!(*cancelled))done(std::move(value),std::move(error));
    });
}
CLIExecution::~CLIExecution(){cancel();}
void CLIExecution::cancel(){*cancelled_=true;if(worker_.joinable())worker_.join();}
} // namespace safarium
