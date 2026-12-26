#pragma once
#include "described_extension.hpp"
#include <stdexcept>

inline void runDescribedExtensionTests() {
    using namespace safarium;
    auto check=[](bool ok,const char* reason){if(!ok) throw std::runtime_error(reason);};
    auto fixture=[] {
        return DescribedExtension{"Red Background","Changes page background color.",{"example.com","example.org"},{
            {"manifest.json",R"({"manifest_version":3,"name":"Original","version":"1.0","action":{"default_popup":"popup.html"},"host_permissions":["<all_urls>"],"content_scripts":[{"matches":["<all_urls>"],"css":["assets/style.css"]}]})"},
            {"popup.html","<!doctype html><title>Color preference</title>"},
            {"assets/style.css","body { background-color: #b91c1c; }"}
        }};
    };
    auto example=fixture();
    check(example.validate() && DescribedExtension::fromJson(example.toJson())==example,"Extension model JSON round-trip");
    auto raw=example.toJson();
    raw["name"]="  Red Background  "; raw["sites"]=Json::array();
    auto fenced=DescribedExtension::parse("```json\n"+raw.dump(0)+"\n```","example.com");
    auto global=DescribedExtension::parse(raw.dump(0));
    check(fenced&&fenced->name=="Red Background"&&fenced->sites==std::vector<std::string>{"example.com"}&&
          global&&global->sites==std::vector<std::string>{"*"},"Fenced extension response and default host fallback");
    raw["sites"].push(" EXAMPLE.COM "); raw["sites"].push("example.com");
    raw["files"]["./popup.html"]=raw["files"].get("popup.html"); raw["files"].oval.erase("popup.html");
    auto normalized=DescribedExtension::parse("Here is the extension:\n"+raw.dump(0));
    check(normalized&&normalized->sites==std::vector<std::string>{"example.com"}&&normalized->files.contains("popup.html"),"AI response normalizes host, duplicate site, and dot-slash path");
    raw["sites"].push("<all_urls>");
    auto all=DescribedExtension::parse(raw.dump(0));
    check(all&&all->sites==std::vector<std::string>{"*"},"Global scope alias wins over host-specific entries");
    check(DescribedExtension::host("https://WWW.Example.com:8080/page")=="www.example.com"&&
          !DescribedExtension::host("file:///tmp/example.html")&&!DescribedExtension::isValidHost("https://example.com")&&
          !DescribedExtension::isValidHost("*.example.com")&&!DescribedExtension::isValidHost("-example.com")&&
          DescribedExtension::displayLabel("*")=="All websites", "Host and scope validation");
    for (const auto* path : {"../escape.js","/absolute","\\absolute","C:/file","C:stream","folder//file","folder/../file","file:stream","NUL.txt","folder/CON","file. ","SAFARIUM-DESCRIBED-EXTENSION.JSON","safarium-described-extension.json/file"})
        check(!DescribedExtension::isValidRelativePath(path),"Unsafe or nonportable extension path accepted");
    check(DescribedExtension::isValidRelativePath("assets/style.css"),"Nested relative path accepted");
    auto missing=example; missing.files.erase("manifest.json");
    auto mv2=example; mv2.files["manifest.json"]=R"({"manifest_version":2,"action":{"default_popup":"popup.html"}})";
    auto noPopup=example; noPopup.files.erase("popup.html");
    auto noCss=example; noCss.files.erase("assets/style.css");
    auto unsafe=example; unsafe.files["../escape.js"]="unused";
    auto collision=example; collision.files["assets"]="file";
    auto caseCollision=example; caseCollision.files["Assets/extra.css"]="body {}";
    auto large=example; large.files["large.txt"]=std::string(DescribedExtension::maxTotalBytes,'x');
    auto control=example; control.name="Invalid\nname";
    auto other=example; other.sites={"example.com","example.com"};
    check(!missing.validate()&&!mv2.validate()&&!noPopup.validate()&&!noCss.validate()&&!unsafe.validate()&&
          !collision.validate()&&!caseCollision.validate()&&!large.validate()&&!control.validate()&&!other.validate()&&
          !DescribedExtension::parse("Here is your extension")&&!DescribedExtension::parse(R"({"unsupported":"Not supported"})"),
          "Malformed plans, invalid MV3 packages, path conflicts, and size limits rejected");

    auto malformed=example.toJson();
    malformed["sites"]="example.com";
    check(!DescribedExtension::parse(malformed.dump(0)), "Malformed scope must not become all websites");
    malformed["sites"]=Json::array();
    malformed["sites"].push("example.com");
    malformed["sites"].push(42);
    check(!DescribedExtension::parse(malformed.dump(0),"example.org"), "Mixed site types cannot use fallback scope");
    malformed.oval.erase("sites");
    auto inherited=DescribedExtension::parse(malformed.dump(0),"example.org");
    check(inherited && inherited->sites==std::vector<std::string>{"example.org"}, "Omitted sites inherit current website");
    malformed["files"]["./popup.html"]="second popup";
    check(!DescribedExtension::parse(malformed.dump(0)), "Duplicate paths after normalization");

    auto limits=fixture();
    limits.name.assign(60,'n');
    limits.summary.assign(180,'s');
    while (limits.sites.size()<12) limits.sites.push_back("site"+std::to_string(limits.sites.size())+".test");
    while (limits.files.size()<DescribedExtension::maxFileCount)
        limits.files["file"+std::to_string(limits.files.size())+".css"]="body {}";
    check(limits.validate(),"Maximum name, summary, site and file counts accepted");
    auto excessive=limits; excessive.name+='n';
    check(!excessive.validate(),"Name too long");
    excessive=limits; excessive.summary+='s';
    check(!excessive.validate(),"Summary too long");
    excessive=limits; excessive.sites.push_back("extra.test");
    check(!excessive.validate(),"Too many websites");
    excessive=limits; excessive.files["extra.css"]="body {}";
    check(!excessive.validate(),"Too many files");
    for (const auto* ref : {R"("background":{"service_worker":"worker.js"})", R"("options_ui":{"page":"options.html"})"}) {
        auto incomplete=example;
        incomplete.files["manifest.json"]=std::string(R"({"manifest_version":3,"action":{"default_popup":"popup.html"},)")+ref+"}";
        check(!incomplete.validate(),"Missing referenced file accepted");
        incomplete.files["worker.js"]="void 0";
        incomplete.files["options.html"]="<title>Options</title>";
        check(incomplete.validate(),"Valid referenced file rejected");
    }
    DescribedExtensionDraft draft(example); draft.allowedSites={"example.com"};
    auto bad=draft.toJson(); bad["revision"]=1.5;
    check(!DescribedExtensionDraft::fromJson(bad),"Fractional draft revision");
    bad=draft.toJson(); bad["id"]="invalid";
    check(!DescribedExtensionDraft::fromJson(bad),"Invalid draft identifier");
    bad=draft.toJson(); bad["allowedSites"].push("*");
    check(!DescribedExtensionDraft::fromJson(bad),"Metadata cannot expand site approval");
    auto revision=fixture(); revision.name="Updated Red"; revision.sites.push_back("example.net");
    DescribedExtensionDraft next(revision,&draft);
    next.revision=2;
    check(next.id==draft.id&&next.allowedSites==std::set<std::string>{"example.com"}&&next.validate(),"Draft revision retains identity and overlapping allowed sites");
    auto files=next.packageFiles();
    check(files&&files->contains("manifest.json")&&files->contains("assets/style.css")&&
          files->contains(DescribedExtensionDraft::metadataFilename),"In-memory package includes manifest, contents, and metadata");
    Json manifest;
    check(Json::parse(files->at("manifest.json"),manifest)&&manifest.get("manifest_version").nval==3&&manifest.get("name").sval=="Updated Red"&&
          manifest.get("version").sval=="1.2"&&manifest.get("incognito").sval=="spanning", "Prepared manifest metadata is normalized");
    const auto expected=DescribedExtensionDraft::matchPatterns({"example.com"});
    const std::vector<std::string> patterns={"https://example.com/*","http://example.com/*","https://*.example.com/*","http://*.example.com/*"};
    std::vector<std::string> actual;
    for (const auto& item:manifest.get("content_scripts").aval.front().get("matches").aval) actual.push_back(item.sval);
    check(expected==patterns&&actual==patterns&&manifest.get("host_permissions").aval.size()==4&&
          DescribedExtensionDraft::parse(files->at(DescribedExtensionDraft::metadataFilename))==next,"Scope rewrite and draft metadata round-trip");
    next.allowedSites.clear();
    files=next.packageFiles(); manifest={};
    check(files&&Json::parse(files->at("manifest.json"),manifest)&&!manifest.has("content_scripts")&&!manifest.has("host_permissions")&&manifest.has("action"),
          "Denied site list removes content scripts and host permissions");
    check(DescribedExtensionDraft::matchPatterns({"*"})==std::vector<std::string>{"<all_urls>"}&&
          DescribedExtensionDraft::matchPatterns({}).empty(),"Global and empty match scope");
    next.allowedSites={"unknown.example"};
    check(!next.packageFiles(),"Draft cannot use a host outside its proposed plan");
    next.allowedSites.clear(); next.revision=65536;
    check(!next.validate()&&!DescribedExtensionDraft::fromJson(next.toJson()),"Draft revision range enforced");
}
