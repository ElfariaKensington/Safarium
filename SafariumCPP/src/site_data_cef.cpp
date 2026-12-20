#include "site_data_cef.hpp"
#include "site_storage.hpp"
#include "browser_settings.hpp"
#include "web_engine.hpp"
#include "include/cef_cookie.h"
#include "include/cef_request_context.h"
#include "include/cef_task.h"
#include <algorithm>
#include <map>

namespace safarium {
namespace {
using Completion = std::function<void(bool)>;
using Records = std::vector<WebsiteDataRecord>;
using Fetch = std::function<void(Records)>;

CefRefPtr<CefCookieManager> globalManager() {
    if (!WebEngine::shared().isAvailable()) return nullptr;
    auto context = CefRequestContext::GetGlobalContext();
    return context ? context->GetCookieManager(nullptr) : nullptr;
}

class UiTask final : public CefTask {
    std::function<void()> run_;
public:
    explicit UiTask(std::function<void()> run) : run_(std::move(run)) {}
    void Execute() override { run_(); }
    IMPLEMENT_REFCOUNTING(UiTask);
};

class Flush final : public CefCompletionCallback {
    Completion done_;
public:
    explicit Flush(Completion done) : done_(std::move(done)) {}
    void OnComplete() override { done_(true); }
    IMPLEMENT_REFCOUNTING(Flush);
};

void flush(CefRefPtr<CefCookieManager> manager,Completion done) {
    if (!manager->FlushStore(new Flush(done))) done(false);
}

// Keep only per-domain counts. Like the source bridge, finish from the
// visitor destructor too, so an empty store also completes asynchronously.
class Domains final : public CefCookieVisitor {
    std::map<std::string,int> counts_;
    std::vector<std::string> targets_;
    Fetch fetch_;
    Completion done_;
    CefRefPtr<CefCookieManager> manager_;
public:
    explicit Domains(Fetch fetch) : fetch_(std::move(fetch)) {}
    Domains(std::vector<std::string> targets, Completion done, CefRefPtr<CefCookieManager> manager)
        : targets_(std::move(targets)), done_(std::move(done)), manager_(manager) {}
    bool Visit(const CefCookie& cookie,int,int,bool& remove) override {
        auto host = site_storage::domain(CefString(&cookie.domain).ToString());
        remove = false;
        if (host.empty()) return true;
        if (fetch_) ++counts_[host];
        else remove = std::any_of(targets_.begin(),targets_.end(),
            [&](const auto& target) { return site_storage::matches(host,target); });
        return true;
    }
    void rejected() { manager_ = nullptr; }
    ~Domains() override {
        if (fetch_) {
            Records rows;
            for (auto& [host,count] : counts_) rows.push_back({host,count,true,false});
            CefPostTask(TID_UI,new UiTask([fetch=std::move(fetch_),rows=std::move(rows)]() mutable {
                fetch(std::move(rows));
            }));
        } else {
            CefPostTask(TID_UI,new UiTask([done=std::move(done_),manager=manager_] {
                if (manager) flush(manager,done);
                else done(false);
            }));
        }
    }
    IMPLEMENT_REFCOUNTING(Domains);
};

class Cleared final : public CefDeleteCookiesCallback {
    CefRefPtr<CefCookieManager> manager_;
    Completion done_;
public:
    Cleared(CefRefPtr<CefCookieManager> manager,Completion done) : manager_(manager),done_(std::move(done)) {}
    void OnComplete(int deleted) override {
        if (deleted < 0 || !site_storage::schedule(std::filesystem::path(BrowserSettingsStore::appSupportDir())/"ProfileCPP")) {
            done_(false);
            return;
        }
        flush(manager_,done_);
    }
    IMPLEMENT_REFCOUNTING(Cleared);
};
}

void clearWebsiteData(Completion done) {
    auto manager = globalManager();
    if (!manager || !manager->DeleteCookies({}, {}, new Cleared(manager,done))) done(false);
}

void configureWebsiteData(WebsiteDataSheet& sheet) {
    sheet.fetchRecords = [](Fetch fetch) {
        if (auto manager = globalManager()) manager->VisitAllCookies(new Domains(std::move(fetch)));
        else fetch({});
    };
    sheet.removeDomains = [](std::vector<std::string> domains, Completion done) {
        if (domains.empty()) return done(true);
        for (auto& host : domains) host = site_storage::domain(std::move(host));
        auto manager = globalManager();
        if (!manager) return done(false);
        CefRefPtr<Domains> visitor = new Domains(std::move(domains),std::move(done),manager);
        if (!manager->VisitAllCookies(visitor)) visitor->rejected();
    };
    sheet.removeAll = clearWebsiteData;
}
} // namespace safarium
