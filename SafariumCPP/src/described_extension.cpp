#include "described_extension.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <random>

namespace safarium {
namespace {
constexpr const char* invalidFormat = "The AI did not return the expected extension format. Try again or choose another model.";
constexpr const char* invalidName = "The AI returned an invalid extension name or summary.";
constexpr const char* invalidSites = "The AI returned invalid target websites for the extension.";
constexpr const char* invalidFiles = "The AI did not return a valid extension file set.";
constexpr const char* invalidPath = "The AI returned an invalid file path in the extension package.";
constexpr const char* tooLarge = "The generated extension package is too large.";
constexpr const char* invalidManifest = "The AI did not return a valid Manifest V3 manifest.json.";
constexpr const char* invalidPopup = "The AI did not include a popup page (action.default_popup) for the extension.";
constexpr const char* invalidDraft = "The extension has invalid permissions or has reached its update limit.";

std::string asciiLower(std::string text) {
    for (auto& c : text) if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
    return text;
}
bool hexDigit(char c) { return (c>='0' && c<='9') || (c>='a' && c<='f') || (c>='A' && c<='F'); }
bool digit(char c) { return c >= '0' && c <= '9'; }

bool nextScalar(const std::string& text, size_t& offset, uint32_t& value) {
    if (offset >= text.size()) return false;
    const auto first = uint8_t(text[offset++]);
    if (first < 128) { value = first; return true; }
    int count = 0;
    uint32_t minimum = 0;
    if (first >= 0xc2 && first <= 0xdf) { count = 1; minimum = 0x80; value = first & 31; }
    else if (first >= 0xe0 && first <= 0xef) { count = 2; minimum = 0x800; value = first & 15; }
    else if (first >= 0xf0 && first <= 0xf4) { count = 3; minimum = 0x10000; value = first & 7; }
    else return false;
    if (offset + count > text.size()) return false;
    for (int i = 0; i < count; ++i) {
        const auto next = uint8_t(text[offset++]);
        if ((next & 0xc0) != 0x80) return false;
        value = (value << 6) | (next & 63);
    }
    return value >= minimum && value <= 0x10ffff && !(value >= 0xd800 && value <= 0xdfff);
}
bool whitespace(uint32_t c) {
    return (c >= 9 && c <= 13) || c == 32 || c == 0x85 || c == 0xa0 || c == 0x1680 ||
           (c >= 0x2000 && c <= 0x200a) || c == 0x2028 || c == 0x2029 || c == 0x202f || c == 0x205f || c == 0x3000;
}
bool control(uint32_t c) {
    // The Unicode Cc and common Cf controls recognized by the source's plain-text check.
    return c < 32 || (c >= 0x7f && c <= 0x9f) || c == 0xad || c == 0x61c || c == 0x6dd || c == 0x70f || c == 0x890 || c == 0x891 ||
        c == 0x8e2 || c == 0x180e || (c >= 0x200b && c <= 0x200f) || (c >= 0x202a && c <= 0x202e) ||
        (c >= 0x2060 && c <= 0x206f) || c == 0xfeff || (c >= 0xfff9 && c <= 0xfffb) || (c >= 0xe0000 && c <= 0xe007f);
}
bool validUtf8(const std::string& text, bool plain = false) {
    for (size_t offset = 0; offset < text.size();) {
        uint32_t cp;
        if (!nextScalar(text, offset, cp) || (plain && control(cp))) return false;
    }
    return true;
}
std::string trim(const std::string& text) {
    size_t first = text.size(), last = 0;
    for (size_t i = 0; i < text.size();) {
        const auto start = i;
        uint32_t cp;
        if (!nextScalar(text,i,cp)) return text;
        if (!whitespace(cp)) { first = std::min(first,start); last = i; }
    }
    return first == text.size() ? "" : text.substr(first,last-first);
}
bool plainText(const std::string& text, size_t limit) {
    return text.size() <= limit && validUtf8(text,true) && !trim(text).empty();
}

// json_lite exposes a parser cursor. Require it to consume a complete JSON
// value, and validate its number tokens to match JSONSerialization syntax.
bool parseJson(const std::string& text, Json& result) {
    if (!validUtf8(text)) return false;
    for (size_t i = 0; i < text.size();) {
        const char c = text[i];
        if (c == '"') {
            Json::Parser parser{text, i};
            std::string value;
            if (!parser.parseString(value)) return false;
            i = parser.i;
        } else if (c == '-' || digit(c)) {
            if (c == '-') ++i;
            if (i == text.size() || !digit(text[i])) return false;
            if (text[i] == '0') ++i;
            else while (i < text.size() && digit(text[i])) ++i;
            if (i < text.size() && text[i] == '.') {
                if (++i == text.size() || !digit(text[i])) return false;
                while (i < text.size() && digit(text[i])) ++i;
            }
            if (i < text.size() && (text[i] == 'e' || text[i] == 'E')) {
                ++i;
                if (i < text.size() && (text[i] == '+' || text[i] == '-')) ++i;
                if (i == text.size() || !digit(text[i])) return false;
                while (i < text.size() && digit(text[i])) ++i;
            }
            if (i < text.size() && std::string(" \t\r\n,]}").find(text[i]) == std::string::npos) return false;
        } else ++i;
    }
    Json::Parser parser{text,0};
    if (!parser.parseValue(result)) return false;
    parser.skipWs();
    return parser.i == text.size();
}
std::string extractObject(const std::string& response) {
    const auto source = trim(response);
    if (source.starts_with("{") && source.ends_with("}")) return source;
    const auto first = source.find('{'), last = source.rfind('}');
    if (first != std::string::npos && last != std::string::npos && first < last) return source.substr(first,last-first+1);
    return source;
}

template<class T> std::optional<T> fail(std::string* error, const std::string& message) {
    if (error) *error = message;
    return std::nullopt;
}
Json stringArray(const std::vector<std::string>& values) {
    Json array = Json::array();
    for (const auto& value : values) array.push(value);
    return array;
}
std::optional<std::vector<std::string>> strings(const Json& value) {
    if (!value.isArray()) return std::nullopt;
    std::vector<std::string> result;
    for (const auto& item : value.aval) {
        if (!item.isString()) return std::nullopt;
        result.push_back(item.sval);
    }
    return result;
}
bool objects(const Json& value) {
    return value.isArray() && std::all_of(value.aval.begin(),value.aval.end(),[](const auto& item) { return item.isObject(); });
}
std::vector<std::string> referencedFiles(const Json& manifest) {
    std::vector<std::string> paths;
    auto add = [&](const Json& value) { if (value.isString() && !value.sval.empty()) paths.push_back(value.sval); };
    const auto& scripts = manifest.get("content_scripts");
    if (objects(scripts)) for (const auto& script : scripts.aval) {
        for (const auto* key : {"js","css"}) if (auto entries = strings(script.get(key))) paths.insert(paths.end(),entries->begin(),entries->end());
    }
    add(manifest.get("action").get("default_popup"));
    add(manifest.get("background").get("service_worker"));
    add(manifest.get("options_page"));
    add(manifest.get("options_ui").get("page"));
    return paths;
}

std::string uuid() {
    std::random_device random;
    std::array<uint8_t,16> bytes{};
    for (auto& byte : bytes) byte = uint8_t(random());
    bytes[6] = (bytes[6]&15)|0x40;
    bytes[8] = (bytes[8]&63)|0x80;
    std::string out;
    constexpr char digits[] = "0123456789ABCDEF";
    for (size_t i=0;i<bytes.size();++i) {
        if (i==4 || i==6 || i==8 || i==10) out+='-';
        out+=digits[bytes[i]>>4]; out+=digits[bytes[i]&15];
    }
    return out;
}
bool validUuid(const std::string& id) {
    if (id.size()!=36) return false;
    for (size_t i=0;i<id.size();++i) if ((i==8 || i==13 || i==18 || i==23) ? id[i]!='-' : !hexDigit(id[i])) return false;
    return true;
}
} // namespace

std::optional<std::string> DescribedExtension::host(const std::string& url) {
    const auto sep=url.find("://");
    if (sep==std::string::npos) return std::nullopt;
    const auto scheme=asciiLower(url.substr(0,sep));
    if (scheme!="http" && scheme!="https") return std::nullopt;
    const auto first=sep+3;
    auto authority=url.substr(first,url.find_first_of("/?#",first)-first);
    if (auto at=authority.rfind('@'); at!=std::string::npos) authority.erase(0,at+1);
    if (auto colon=authority.find(':'); colon!=std::string::npos) {
        const auto port=authority.substr(colon+1);
        if (!std::all_of(port.begin(),port.end(),digit)) return std::nullopt;
        authority.erase(colon);
    }
    auto value=asciiLower(authority);
    return isValidHost(value) ? std::optional<std::string>(value) : std::nullopt;
}
bool DescribedExtension::isValidHost(const std::string& host) {
    if (host.empty() || host.size()>253) return false;
    auto alnum=[](char c) {return digit(c)||(c>='a'&&c<='z');};
    for (size_t start=0;;) {
        auto end=host.find('.',start);
        auto label=host.substr(start,end-start);
        if (label.empty() || label.size()>63 || !alnum(label.front()) || !alnum(label.back()) ||
            !std::all_of(label.begin(),label.end(),[&](char c){return alnum(c)||c=='-';})) return false;
        if (end==std::string::npos) break;
        start=end+1;
    }
    return true;
}
bool DescribedExtension::isValidSite(const std::string& site) { return site==allWebsitesToken || isValidHost(site); }
std::string DescribedExtension::displayLabel(const std::string& site) { return site==allWebsitesToken ? "All websites" : site; }

bool DescribedExtension::isValidRelativePath(const std::string& path) {
    if (path.empty() || path.size()>200 || !validUtf8(path,true) || path.starts_with('/') ||
        path.find_first_of("\\:<>\"|?*")!=std::string::npos) return false;
    // Relative paths must also be portable across Windows' file naming rules.
    // Reject aliases which could overwrite the package's reserved metadata file.
    for (size_t start=0;;) {
        const auto end=path.find('/',start);
        auto part=path.substr(start,end-start);
        if (part.empty() || part=="." || part==".." || part.ends_with('.') || part.ends_with(' ')) return false;
        part=asciiLower(part);
        if (start==0 && part==DescribedExtensionDraft::metadataFilename) return false;
        const auto stem=part.substr(0,part.find('.'));
        if (stem=="con"||stem=="prn"||stem=="aux"||stem=="nul"||stem=="conin$"||stem=="conout$"||
            (stem.size()==4&&(stem.starts_with("com")||stem.starts_with("lpt"))&&stem[3]>='1'&&stem[3]<='9')) return false;
        if (end==std::string::npos) break;
        start=end+1;
    }
    return true;
}

std::optional<std::string> DescribedExtension::validationError() const {
    if (!plainText(name,60)||!plainText(summary,180)) return invalidName;
    if (sites.empty()||sites.size()>12||std::set<std::string>(sites.begin(),sites.end()).size()!=sites.size()||
        !std::all_of(sites.begin(),sites.end(),isValidSite)) return invalidSites;
    if (files.empty()||files.size()>maxFileCount) return invalidFiles;
    size_t total=0;
    std::map<std::string,std::string> casePaths;
    for (const auto& [path,content]:files) {
        if (!isValidRelativePath(path)) return invalidPath;
        auto folded=asciiLower(path);
        if (!casePaths.emplace(folded,path).second) return invalidPath;
        // A literal filename cannot also be a parent directory of another file.
        if (path.size()>maxTotalBytes-total) return tooLarge;
        total+=path.size();
        if (content.size()>maxTotalBytes-total) return tooLarge;
        total+=content.size();
        if (!validUtf8(content)) return invalidFiles;
    }
    for (const auto& [folded,path]:casePaths) {
        for (size_t pos=folded.find('/');pos!=std::string::npos;pos=folded.find('/',pos+1))
            if (casePaths.contains(folded.substr(0,pos))) return invalidPath;
    }
    // Also reject differently-cased directory aliases (folder/A and Folder/B).
    std::map<std::string,std::string> dirs;
    for (const auto& [folded,path]:casePaths) {
        for (size_t pos=path.find('/');pos!=std::string::npos;pos=path.find('/',pos+1)) {
            auto prefix=path.substr(0,pos);
            auto [it,inserted]=dirs.emplace(asciiLower(prefix),prefix);
            if (!inserted&&it->second!=prefix) return invalidPath;
        }
    }
    auto manifestText=files.find("manifest.json");
    Json manifest;
    if (manifestText==files.end()||!parseJson(manifestText->second,manifest)||!manifest.isObject()||
        !manifest.get("manifest_version").isNumber()||manifest.get("manifest_version").nval!=3) return invalidManifest;
    const auto& popup=manifest.get("action").get("default_popup");
    if (!popup.isString()||!isValidRelativePath(popup.sval)||!files.contains(popup.sval)) return invalidPopup;
    for (const auto& ref:referencedFiles(manifest)) if (!isValidRelativePath(ref)||!files.contains(ref))
        return "The generated manifest references missing file “"+ref+"”.";
    return std::nullopt;
}
bool DescribedExtension::validate(std::string* error) const {
    auto reason=validationError();
    if (error) *error=reason.value_or("");
    return !reason;
}
Json DescribedExtension::toJson() const {
    Json value=Json::object();
    value["name"]=name;
    value["summary"]=summary;
    value["sites"]=stringArray(sites);
    Json entries=Json::object();
    for (const auto& [path,content]:files) entries[path]=content;
    value["files"]=std::move(entries);
    return value;
}

std::optional<DescribedExtension> DescribedExtension::fromJson(const Json& value,std::string* error) {
    if (!value.isObject()||!value.get("name").isString()||!value.get("summary").isString()||!value.get("files").isObject())
        return fail<DescribedExtension>(error,invalidFormat);
    auto sites=strings(value.get("sites"));
    if (!sites) return fail<DescribedExtension>(error,invalidFormat);
    DescribedExtension result{value.get("name").sval,value.get("summary").sval,std::move(*sites),{}};
    for (const auto& [path,content]:value.get("files").oval) {
        if (!content.isString()) return fail<DescribedExtension>(error,invalidFormat);
        result.files.emplace(path,content.sval);
    }
    if (!result.validate(error)) return std::nullopt;
    return result;
}

std::optional<DescribedExtension> DescribedExtension::parse(const std::string& response,std::optional<std::string> defaultHost,std::string* error) {
    auto objectText=extractObject(response);
    Json object;
    if (objectText.size()>maxTotalBytes||!parseJson(objectText,object)||!object.isObject()||
        !object.get("name").isString()||!object.get("summary").isString()||!object.get("files").isObject())
        return fail<DescribedExtension>(error,invalidFormat);
    DescribedExtension result{trim(object.get("name").sval),trim(object.get("summary").sval),{}, {}};
    for (const auto& [raw,content]:object.get("files").oval) {
        if (!content.isString()) return fail<DescribedExtension>(error,invalidFormat);
        auto path=raw.starts_with("./")?raw.substr(2):raw;
        if (!result.files.emplace(path,content.sval).second) return fail<DescribedExtension>(error,invalidPath);
    }
    std::set<std::string> seen;
    const auto sites=strings(object.get("sites"));
    if (object.has("sites") && !sites) return fail<DescribedExtension>(error,invalidSites);
    if (sites) for (auto site:*sites) {
        site=asciiLower(trim(site));
        if (site.empty()) continue;
        if (site=="<all_urls>"||site=="*://*/*"||site=="all") site=allWebsitesToken;
        if (seen.insert(site).second) result.sites.push_back(site);
    }
    if (seen.contains(allWebsitesToken)) result.sites={allWebsitesToken};
    else if (result.sites.empty()) result.sites={defaultHost.value_or(allWebsitesToken)};
    if (!result.validate(error)) return std::nullopt;
    return result;
}

DescribedExtensionDraft::DescribedExtensionDraft(DescribedExtension proposed,const DescribedExtensionDraft* prior)
    : id(prior?prior->id:uuid()),revision(prior?prior->revision:1),plan(std::move(proposed)) {
    if (prior) for (const auto& site:plan.sites) if (prior->allowedSites.contains(site)) allowedSites.insert(site);
    // The source uses the proposed sites as the initial review selection when
    // there is no intersection with a prior draft; this is not installation.
    if (!prior || allowedSites.empty()) allowedSites.insert(plan.sites.begin(),plan.sites.end());
}
std::vector<std::string> DescribedExtensionDraft::matchPatterns(const std::set<std::string>& allowed) {
    if (allowed.contains(DescribedExtension::allWebsitesToken)) return {"<all_urls>"};
    std::vector<std::string> patterns;
    for (const auto& host:allowed) {
        if (!DescribedExtension::isValidHost(host)) return {};
        patterns.push_back("https://"+host+"/*");
        patterns.push_back("http://"+host+"/*");
        patterns.push_back("https://*."+host+"/*");
        patterns.push_back("http://*."+host+"/*");
    }
    return patterns;
}
std::optional<std::string> DescribedExtensionDraft::validationError() const {
    if (auto reason=plan.validationError()) return reason;
    if (!validUuid(id)||revision<1||revision>65535||
        !std::all_of(allowedSites.begin(),allowedSites.end(),[&](const auto& site) {
            return std::find(plan.sites.begin(),plan.sites.end(),site)!=plan.sites.end();
        })) return invalidDraft;
    return std::nullopt;
}
bool DescribedExtensionDraft::validate(std::string* error) const {
    auto reason=validationError();
    if (error) *error=reason.value_or("");
    return !reason;
}
Json DescribedExtensionDraft::toJson() const {
    Json value=Json::object();
    value["id"]=id;
    value["revision"]=revision;
    value["plan"]=plan.toJson();
    value["allowedSites"]=stringArray(std::vector<std::string>(allowedSites.begin(),allowedSites.end()));
    return value;
}
std::optional<DescribedExtensionDraft> DescribedExtensionDraft::fromJson(const Json& value,std::string* error) {
    const auto& id=value.get("id");
    const auto& revision=value.get("revision");
    auto sites=strings(value.get("allowedSites"));
    if (!value.isObject()||!id.isString()||!validUuid(id.sval)||!revision.isNumber()||
        revision.nval<1||revision.nval>65535||std::floor(revision.nval)!=revision.nval||!sites)
        return fail<DescribedExtensionDraft>(error,invalidDraft);
    auto plan=DescribedExtension::fromJson(value.get("plan"),error);
    if (!plan) return std::nullopt;
    DescribedExtensionDraft result;
    result.id=id.sval;
    result.revision=int(revision.nval);
    result.plan=std::move(*plan);
    result.allowedSites.insert(sites->begin(),sites->end());
    if (!result.validate(error)) return std::nullopt;
    return result;
}
std::optional<DescribedExtensionDraft> DescribedExtensionDraft::parse(const std::string& metadata,std::string* error) {
    Json value;
    if (metadata.size()>maxMetadataBytes||!parseJson(metadata,value)) return fail<DescribedExtensionDraft>(error,invalidDraft);
    return fromJson(value,error);
}

std::optional<DescribedExtension::Files> DescribedExtensionDraft::packageFiles(std::string* error) const {
    if (!validate(error)) return std::nullopt;
    Json manifest;
    if (!parseJson(plan.files.at("manifest.json"),manifest)) return fail<DescribedExtension::Files>(error,invalidManifest);
    auto patterns=matchPatterns(allowedSites);
    manifest["manifest_version"]=3;
    manifest["name"]=plan.name;
    manifest["version"]="1."+std::to_string(revision);
    manifest["description"]=plan.summary;
    manifest["incognito"]="spanning";
    if (objects(manifest.get("content_scripts"))) {
        if (patterns.empty()) manifest.oval.erase("content_scripts");
        else for (auto& script:manifest["content_scripts"].aval) script["matches"]=stringArray(patterns);
    }
    if (manifest.has("host_permissions")) {
        if (patterns.empty()) manifest.oval.erase("host_permissions");
        else manifest["host_permissions"]=stringArray(patterns);
    }
    auto result=plan.files;
    result["manifest.json"]=manifest.dump(2);
    result[metadataFilename]=toJson().dump(-1);
    return result;
}

} // namespace safarium
