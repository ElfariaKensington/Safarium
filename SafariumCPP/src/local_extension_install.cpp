#include "local_extension_install.hpp"
#include "browser_settings.hpp"
#include "described_extension.hpp"
#include "json_lite.hpp"
#include "include/cef_parser.h"
#include "include/cef_zip_reader.h"
#include "include/cef_stream.h"
#include <algorithm>
#include <array>
#include <chrono>
#include <cctype>
#include <fstream>
#include <random>
#include <span>
#include <stdexcept>
#include <thread>
#include <unordered_set>
#if defined(_WIN32)
#include <windows.h>
#include <bcrypt.h>
#elif defined(__APPLE__)
#include <CommonCrypto/CommonDigest.h>
#include "extension_runtime_mac.hpp"
#else
#include <openssl/sha.h>
#endif

namespace safarium {
namespace fs = std::filesystem;
namespace {
using Bytes=std::vector<uint8_t>;
std::string pathText(const fs::path& path) {
    auto s=path.u8string(); return {s.begin(),s.end()};
}
fs::path extensionRoot() {
    auto base=BrowserSettingsStore::appSupportDir();
    return fs::path(std::u8string(base.begin(),base.end()))/"Profile/SafariumExtensions";
}
bool validID(const std::string& id) {
    return id.size()==32 && std::all_of(id.begin(),id.end(),[](char c){return c>='a'&&c<='p';});
}
std::string chromiumID(std::span<const uint8_t> bytes) {
    std::array<uint8_t,32> digest{};
#ifdef _WIN32
    BCRYPT_ALG_HANDLE algorithm=nullptr;
    if(BCryptOpenAlgorithmProvider(&algorithm,BCRYPT_SHA256_ALGORITHM,nullptr,0)<0)
        throw std::runtime_error("Could not calculate extension ID.");
    auto result=BCryptHash(algorithm,nullptr,0,const_cast<PUCHAR>(bytes.data()),ULONG(bytes.size()),
                           digest.data(),ULONG(digest.size()));
    BCryptCloseAlgorithmProvider(algorithm,0);
    if(result<0) throw std::runtime_error("Could not calculate extension ID.");
#elif defined(__APPLE__)
    CC_SHA256(bytes.data(),static_cast<CC_LONG>(bytes.size()),digest.data());
#else
    SHA256(bytes.data(),bytes.size(),digest.data());
#endif
    std::string id;
    for(size_t i=0;i<16;++i){id+='a'+(digest[i]>>4);id+='a'+(digest[i]&15);}
    return id;
}
Bytes readBytes(const fs::path& path) {
    std::ifstream stream(path,std::ios::binary|std::ios::ate);
    auto size=stream.tellg();
    if(!stream||size<=0||size>std::streamoff(512)*1024*1024)
        throw std::runtime_error("Could not read extension archive.");
    Bytes data(static_cast<size_t>(size));
    if(!stream.seekg(0).read(reinterpret_cast<char*>(data.data()),size))
        throw std::runtime_error("Could not read extension archive.");
    return data;
}
#ifndef __APPLE__
uint32_t little32(std::span<const uint8_t> data,size_t at) {
    if(at>data.size()||data.size()-at<4) throw std::runtime_error("Invalid CRX header.");
    return uint32_t(data[at])|(uint32_t(data[at+1])<<8)|(uint32_t(data[at+2])<<16)|(uint32_t(data[at+3])<<24);
}
bool varint(std::span<const uint8_t> data,size_t& p,uint64_t& n) {
    n=0;
    for(unsigned shift=0;shift<64&&p<data.size();shift+=7) {
        uint8_t b=data[p++];
        if(shift==63&&(b&0xfe))return false;
        n|=uint64_t(b&127)<<shift;
        if(!(b&128))return true;
    }
    return false;
}
std::span<const uint8_t> fieldBytes(std::span<const uint8_t> data,size_t& p) {
    uint64_t size=0;
    if(!varint(data,p,size)||size>data.size()-p)throw std::runtime_error("Invalid CRX3 field.");
    auto result=data.subspan(p,static_cast<size_t>(size));p+=static_cast<size_t>(size);return result;
}
Bytes readCRX3Key(std::span<const uint8_t> header) {
    size_t pos=0;
    while(pos<header.size()) {
        uint64_t tag=0;
        if(!varint(header,pos,tag)) break;
        if((tag&7)==2) {
            auto sub=fieldBytes(header,pos);
            if((tag>>3)!=2&&(tag>>3)!=3)continue;
            size_t at=0;
            while(at<sub.size()) {
                uint64_t part=0;
                if(!varint(sub,at,part))break;
                if((part&7)==2) {
                    auto key=fieldBytes(sub,at);
                    if((part>>3)==1&&key.size()>32)return {key.begin(),key.end()};
                } else if((part&7)==0) {uint64_t skip;if(!varint(sub,at,skip))break;}
                else break;
            }
        } else if((tag&7)==0) {uint64_t skip;if(!varint(header,pos,skip))break;}
        else if((tag&7)==1||(tag&7)==5) {
            size_t count=(tag&7)==1?8:4;
            if(count>header.size()-pos)break;
            pos+=count;
        } else break;
    }
    return {};
}
struct Archive {std::span<uint8_t> zip;Bytes key;};
Archive readArchive(Bytes& bytes) {
    if(bytes.size()<4)throw std::runtime_error("CRX/ZIP payload too short.");
    std::span<uint8_t> data(bytes);
    if(data[0]==0x50&&data[1]==0x4b&&data[2]==3&&data[3]==4)return {data,{}};
    if(data[0]!='C'||data[1]!='r'||data[2]!='2'||data[3]!='4')throw std::runtime_error("Unrecognized CRX/ZIP archive format.");
    uint32_t version=little32(data,4);
    size_t offset=0;
    Bytes key;
    if(version==2) {
        uint32_t keyLen=little32(data,8), sigLen=little32(data,12);
        if(keyLen>data.size()-16||sigLen>data.size()-16-keyLen)throw std::runtime_error("Invalid CRX2 header.");
        offset=16+size_t(keyLen)+sigLen;
        key.assign(data.begin()+16,data.begin()+16+keyLen);
    } else if(version==3) {
        auto headerLen=little32(data,8);
        if(headerLen>data.size()-12)throw std::runtime_error("Invalid CRX3 header.");
        key=readCRX3Key(data.subspan(12,headerLen));
        offset=12+size_t(headerLen);
    } else throw std::runtime_error("Unsupported CRX version.");
    if(offset>=data.size())throw std::runtime_error("Missing extension ZIP payload.");
    return {data.subspan(offset),std::move(key)};
}
#endif
fs::path safeEntry(std::string name) {
    std::replace(name.begin(),name.end(),'\\','/');
    if(name.empty()||name.front()=='/'||name.find(':')!=std::string::npos||name.find('\0')!=std::string::npos)
        throw std::runtime_error("Invalid archive file path.");
    fs::path path(std::u8string(name.begin(),name.end()));
    if(path.is_absolute()||path.has_root_path())throw std::runtime_error("Invalid archive file path.");
    for(const auto& part:path) if(part==".."||part==".")throw std::runtime_error("Invalid archive file path.");
    return path;
}
void unpack(std::span<uint8_t> data,const fs::path& root) {
    auto zip=CefZipReader::Create(CefStreamReader::CreateForData(data.data(),data.size()));
    if(!zip)throw std::runtime_error("Could not read ZIP archive.");
    struct Close { CefRefPtr<CefZipReader> reader; ~Close(){reader->Close();} } close{zip};
    uint64_t total=0;size_t count=0;std::unordered_set<std::string> paths;
    if(!zip->MoveToFirstFile())throw std::runtime_error("Extension ZIP is empty.");
    do {
        auto name=zip->GetFileName().ToString();
        auto relative=safeEntry(name);
        auto target=root/relative;
        std::string identity=pathText(relative);
#ifdef _WIN32
        std::transform(identity.begin(),identity.end(),identity.begin(),[](unsigned char c){return std::tolower(c);});
#endif
        if(++count>50000||!paths.insert(identity).second)throw std::runtime_error("Invalid extension archive entries.");
        if(!name.empty()&&(name.back()=='/'||name.back()=='\\')) {if (!root.empty()) fs::create_directories(target);continue;}
        auto size=zip->GetFileSize();
        if(size<0||uint64_t(size)>1024ull*1024*1024-total)throw std::runtime_error("Extension archive is too large.");
        total+=uint64_t(size);
        if (root.empty()) continue; // Preflight before BrowserCore extracts each ZIP.
        fs::create_directories(target.parent_path());
        if(!zip->OpenFile({}))throw std::runtime_error("Could not open ZIP entry.");
        std::ofstream file(target,std::ios::binary);
        std::array<char,64*1024> buffer{};
        uint64_t written=0;
        int n=0;
        while((n=zip->ReadFile(buffer.data(),buffer.size()))>0) {
            if(written+uint64_t(n)>uint64_t(size)){zip->CloseFile();throw std::runtime_error("Invalid ZIP file size.");}
            file.write(buffer.data(),n);written+=n;
            if(!file){zip->CloseFile();throw std::runtime_error("Could not write extension ZIP entry.");}
        }
        bool closed=zip->CloseFile();
        file.close();
        if(n<0||!closed||!file||written!=uint64_t(size))throw std::runtime_error("Could not extract extension ZIP entry.");
    }while(zip->MoveToNextFile());
}
Json manifest(const fs::path& path) {
    Json data;
    if(!fs::is_regular_file(path/"manifest.json"))
        throw std::runtime_error("Selected folder does not contain manifest.json.");
    if(!Json::loadFile(pathText(path/"manifest.json"),data)||!data.isObject())
        throw std::runtime_error("Could not parse the extension manifest.json.");
    return data;
}
Bytes manifestKey(const Json& manifest) {
    auto raw=manifest.get("key").asString();
    if(raw.empty())return {};
    auto key=CefBase64Decode(raw);
    if(!key||!key->IsValid())return {};
    Bytes bytes(key->GetSize());
    if(key->GetData(bytes.data(),bytes.size(),0)!=bytes.size())return {};
    return bytes;
}
}

bool managedExtensionDirectory(const fs::path& path) {
    std::error_code ec;
    auto actual=fs::weakly_canonical(path,ec);
    if(ec)return false;
    auto root=fs::weakly_canonical(extensionRoot(),ec);
    return !ec&&actual.parent_path()==root&&actual!=root;
}

struct LocalExtensionInstall::Prepared {
    fs::path temporary;
    ImportedExtensionCandidate candidate;
    ~Prepared(){if(!temporary.empty()){std::error_code ec;fs::remove_all(temporary,ec);}}
};

std::shared_ptr<LocalExtensionInstall::Prepared> LocalExtensionInstall::prepare(const fs::path& source,
    const std::vector<InstalledExtension>& installed) {
    auto result=std::make_shared<Prepared>();
    auto& candidate=result->candidate;
    fs::path package=fs::canonical(source);
    const bool archive = fs::is_regular_file(package);
    Bytes key;
    if(archive) {
        auto bytes=readBytes(package);
        auto root=extensionRoot();fs::create_directories(root);
        result->temporary=root/(".archive-"+std::to_string(std::random_device{}())+"-"+std::to_string(std::random_device{}()));
        if(!fs::create_directory(result->temporary))throw std::runtime_error("Could not stage extension archive.");
        package=result->temporary/"package";
#ifdef __APPLE__
        candidate.id=extensions::unpackLocalArchive(bytes,pathText(package),key,[](const uint8_t* data,size_t size) {
            unpack({const_cast<uint8_t*>(data),size},{});
        });
#else
        auto data=readArchive(bytes);
        key=std::move(data.key);
        fs::create_directory(package);
        unpack(data.zip,package);
        for(int depth=0;depth<3&&!fs::is_regular_file(package/"manifest.json");++depth) {
            std::vector<fs::path> entries;
            for(const auto& entry:fs::directory_iterator(package)) {
                auto name=pathText(entry.path().filename());
                if(!name.starts_with(".")&&name!="__MACOSX")entries.push_back(entry.path());
            }
            if(entries.size()!=1)break;
            if(fs::is_directory(entries.front()))package=entries.front();
            else if(entries.front().extension()==".zip"||entries.front().extension()==".crx") {
                auto nested=readBytes(entries.front());auto payload=readArchive(nested);
                auto directory=result->temporary/("nested-"+std::to_string(depth));
                fs::create_directory(directory);unpack(payload.zip,directory);package=directory;
                if(key.empty())key=std::move(payload.key);
            } else break;
        }
        candidate.id=chromiumID(key.empty()?std::span<const uint8_t>(data.zip.first(std::min<size_t>(4096,data.zip.size()))):std::span<const uint8_t>(key));
#endif
        candidate.packagePrefix="crx-";
    } else {
        if(!fs::is_directory(package))throw std::runtime_error("Select a .crx, .zip, or unpacked extension folder.");
        auto text=pathText(package);
        candidate.id=chromiumID({reinterpret_cast<const uint8_t*>(text.data()),text.size()});
    }
    auto data=manifest(package);
    auto provided=manifestKey(data);
    if(archive&&!key.empty()&&provided.empty()) {
        data["key"]=Json(CefBase64Encode(key.data(),key.size()).ToString());
        if(!Json::saveFile(pathText(package/"manifest.json"),data,2))throw std::runtime_error("Could not preserve extension identity.");
        provided=key;
    }
    candidate.localDirectory=package;
    candidate.manifestVersion=data.get("manifest_version").asInt();
    candidate.name=data.get("name").asString();
    candidate.version=data.get("version").asString();
    candidate.manualInstall=true;
    // Use the same compatibility gate and staging conversion as profile imports.
    candidate.compatibility=ExtensionCompatibilityConverter::analyze(package,false);
    if (!candidate.compatibility.isImportable()) throw std::runtime_error(candidate.compatibility.detailTooltip());
    auto signedID=provided.empty()?std::string{}:chromiumID(provided);
    for(const auto& old:installed) {
        fs::path directory(std::u8string(old.path.begin(),old.path.end()));
        if(!managedExtensionDirectory(directory)||fs::is_regular_file(directory/DescribedExtensionDraft::metadataFilename))continue;
        Bytes existingKey;
        try{existingKey=manifestKey(manifest(directory));}catch(const std::exception&){}
        if(!signedID.empty()&&old.id==signedID) {candidate.replaceDirectory=directory;break;}
        if(!candidate.name.empty()&&old.name==candidate.name&&
           (provided.empty()||existingKey.empty()||provided==existingKey)) candidate.replaceDirectory=directory;
    }
    return result;
}

LocalExtensionInstall::LocalExtensionInstall(fs::path source,std::shared_ptr<ExtensionRegistryStore> registry,std::function<void()> changed):
    registry_(std::move(registry)),changed_(std::move(changed)) {
    std::packaged_task<std::shared_ptr<Prepared>()> task([source=std::move(source),installed=registry_->extensions()] {
        return prepare(source,installed);
    });
    preparing_=task.get_future();std::thread(std::move(task)).detach();
}
void LocalExtensionInstall::advance() {
    if(finished_)return;
    if(!job_) {
        if(preparing_.wait_for(std::chrono::seconds(0))!=std::future_status::ready)return;
        try {prepared_=preparing_.get();}
        catch(const std::exception& e){error_=e.what();finished_=true;return;}
        job_=std::make_shared<ExtensionImportJob>(std::vector{prepared_->candidate},registry_,changed_);
    }
    job_->advance();
    if(job_->finished()){if(job_->failures())error_=job_->status();prepared_.reset();finished_=true;}
}

bool removeLocalExtensionStorage(const std::string& id) {
    if(!validID(id))return false;
    auto base=BrowserSettingsStore::appSupportDir();
    fs::path profile=fs::path(std::u8string(base.begin(),base.end()))/"ProfileCPP";
    std::error_code ec;
    auto root=fs::weakly_canonical(profile,ec);
    if(ec)return false;
    bool removed=true;
    for(const auto& directory:{profile,profile/"Default"}) {
        for(const auto& relative:{fs::path("Local Extension Settings")/id,fs::path("Sync Extension Settings")/id,
            fs::path("Managed Extension Settings")/id,
            fs::path("IndexedDB")/("chrome-extension_"+id+"_0.indexeddb.leveldb"),
            fs::path("IndexedDB")/("chrome-extension_"+id+"_0.indexeddb.blob")}) {
            auto target=directory/relative;
            auto parent=fs::weakly_canonical(target.parent_path(),ec);
            if(ec){removed=false;ec.clear();continue;}
            auto check=parent.lexically_relative(root);
            if(check.empty()||check.is_absolute()||*check.begin()==".."){removed=false;continue;}
            fs::remove_all(target,ec);
            if(ec){removed=false;ec.clear();}
        }
    }
    return removed;
}
} // namespace safarium
