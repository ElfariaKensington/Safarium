#include "page_translate.hpp"

#include "include/cef_request.h"
#include "include/cef_task.h"
#include "include/cef_urlrequest.h"

#include <atomic>
#include <deque>
#include <mutex>
#include <unordered_map>

namespace safarium {
namespace {

constexpr size_t kMaxCacheEntries = 4096;
constexpr size_t kMaxResponseBytes = 512 * 1024;

class TranslateTask final : public CefTask {
public:
    explicit TranslateTask(std::function<void()> fn) : fn_(std::move(fn)) {}
    void Execute() override {
        if (fn_) fn_();
    }

private:
    std::function<void()> fn_;
    IMPLEMENT_REFCOUNTING(TranslateTask);
};

class TranslateURLClient final : public CefURLRequestClient {
public:
    using Done = std::function<void(bool ok, int httpStatus, std::string body)>;

    explicit TranslateURLClient(Done done) : done_(std::move(done)) {}

    void OnRequestComplete(CefRefPtr<CefURLRequest> request) override {
        if (finished_) return;
        finished_ = true;
        int status = 0;
        if (request && request->GetResponse()) {
            status = request->GetResponse()->GetStatus();
        }
        const bool ok = request && request->GetRequestStatus() == UR_SUCCESS &&
                        status >= 200 && status < 300;
        auto cb = std::move(done_);
        done_ = {};
        if (cb) cb(ok, status, std::move(body_));
    }

    void OnUploadProgress(CefRefPtr<CefURLRequest>, int64_t, int64_t) override {}
    void OnDownloadProgress(CefRefPtr<CefURLRequest>, int64_t, int64_t) override {}

    void OnDownloadData(CefRefPtr<CefURLRequest> request, const void* data, size_t dataLength) override {
        if (!data || dataLength == 0 || finished_) return;
        if (body_.size() + dataLength > kMaxResponseBytes) {
            if (request) request->Cancel();
            return;
        }
        body_.append(static_cast<const char*>(data), dataLength);
    }

    bool GetAuthCredentials(bool, const CefString&, int, const CefString&, const CefString&,
                            CefRefPtr<CefAuthCallback>) override {
        return false;
    }

private:
    Done done_;
    std::string body_;
    bool finished_ = false;
    IMPLEMENT_REFCOUNTING(TranslateURLClient);
};

std::string cacheKey(const std::string& src, const std::string& dst, const std::string& text) {
    std::string k;
    k.reserve(src.size() + dst.size() + text.size() + 2);
    k.append(src);
    k.push_back('\x1F');
    k.append(dst);
    k.push_back('\x1F');
    k.append(text);
    return k;
}

} // namespace

struct PageTranslator::Impl {
    std::mutex mu;
    std::atomic<uint64_t> generation{1};
    std::unordered_map<std::string, std::string> cache;
    std::deque<std::string> cacheOrder;
    std::vector<CefRefPtr<CefURLRequest>> inflight;

    void putCacheLocked(const std::string& key, const std::string& value) {
        auto it = cache.find(key);
        if (it != cache.end()) {
            it->second = value;
            return;
        }
        if (cache.size() >= kMaxCacheEntries && !cacheOrder.empty()) {
            cache.erase(cacheOrder.front());
            cacheOrder.pop_front();
        }
        cache.emplace(key, value);
        cacheOrder.push_back(key);
    }
};

PageTranslator::PageTranslator() : impl_(std::make_shared<Impl>()) {}

PageTranslator::~PageTranslator() {
    cancelAll();
}

void PageTranslator::clearCache(const std::string& targetLang) {
    if (!impl_) return;
    std::lock_guard<std::mutex> lk(impl_->mu);
    if (targetLang.empty()) {
        impl_->cache.clear();
        impl_->cacheOrder.clear();
        return;
    }
    const std::string target = normalizeTranslateLanguageCode(targetLang) + '\x1F';
    // Remove the eviction entry with its value. Only match the language
    // field, since page text can contain the same separator sequence.
    std::erase_if(impl_->cacheOrder, [&](const std::string& key) {
        const auto sep = key.find('\x1F');
        if (sep == std::string::npos || key.compare(sep + 1, target.size(), target) != 0) return false;
        impl_->cache.erase(key);
        return true;
    });
}

void PageTranslator::cancelAll() {
    if (!impl_) return;
    impl_->generation.fetch_add(1, std::memory_order_acq_rel);
    std::vector<CefRefPtr<CefURLRequest>> toCancel;
    {
        std::lock_guard<std::mutex> lk(impl_->mu);
        toCancel.swap(impl_->inflight);
    }
    if (!toCancel.empty()) {
        auto cancelFn = [reqs = std::move(toCancel)]() mutable {
            for (auto& r : reqs) {
                if (r) r->Cancel();
            }
        };
        if (CefCurrentlyOn(TID_UI)) cancelFn();
        else CefPostTask(TID_UI, new TranslateTask(std::move(cancelFn)));
    }
}

void PageTranslator::translateBatch(const std::string& sourceLang,
                                    const std::string& targetLang,
                                    std::vector<std::string> texts,
                                    std::function<void(TranslateBatchResult)> onDone) {
    if (!impl_ || !onDone) return;
    const std::string normTarget = normalizeTranslateLanguageCode(targetLang);
    const std::string normSource = sourceLang.empty() || sourceLang == "auto"
        ? std::string("auto")
        : normalizeTranslateLanguageCode(sourceLang);
    const std::string effSource = normSource.empty() ? std::string("auto") : normSource;

    if (normTarget.empty() || texts.empty()) {
        TranslateBatchResult res;
        res.ok = !normTarget.empty();
        res.translations = std::move(texts);
        onDone(std::move(res));
        return;
    }

    // Serve cached entries immediately and only send uncached items over the network.
    std::vector<std::string> merged(texts.size());
    std::vector<size_t> missingIdx;
    std::vector<std::string> missingTexts;
    {
        std::lock_guard<std::mutex> lk(impl_->mu);
        for (size_t i = 0; i < texts.size(); ++i) {
            const std::string key = cacheKey(effSource, normTarget, texts[i]);
            auto it = impl_->cache.find(key);
            if (it != impl_->cache.end()) {
                merged[i] = it->second;
            } else {
                missingIdx.push_back(i);
                missingTexts.push_back(texts[i]);
            }
        }
    }

    if (missingTexts.empty()) {
        TranslateBatchResult res;
        res.ok = true;
        res.translations = std::move(merged);
        if (effSource != "auto") res.detectedSourceLang = effSource;
        onDone(std::move(res));
        return;
    }

    const uint64_t gen = impl_->generation.load(std::memory_order_acquire);
    auto weakImpl = std::weak_ptr<Impl>(impl_);

    auto startOnUI = [weakImpl, gen, effSource, normTarget,
                      merged = std::move(merged),
                      missingIdx = std::move(missingIdx),
                      missingTexts = std::move(missingTexts),
                      onDone = std::move(onDone)]() mutable {
        auto strong = weakImpl.lock();
        if (!strong || strong->generation.load(std::memory_order_acquire) != gen) return;

        const std::string url =
            "https://translate.googleapis.com/translate_a/t?client=gtx&sl=" +
            effSource + "&tl=" + normTarget;
        const std::string body = encodeGoogleTranslateBatchBody(missingTexts);

        CefRefPtr<CefRequest> req = CefRequest::Create();
        req->SetURL(url);
        req->SetMethod("POST");
        req->SetFlags(UR_FLAG_SKIP_CACHE); // Zero stored cookies / credentials
        CefRequest::HeaderMap headers;
        headers.emplace("Content-Type", "application/x-www-form-urlencoded; charset=UTF-8");
        headers.emplace("Accept", "application/json");
        headers.emplace("User-Agent", "Mozilla/5.0 (Macintosh; Intel Mac OS X 10_15_7) AppleWebKit/605.1.15 (KHTML, like Gecko) Version/26.0 Safari/605.1.15");
        req->SetHeaderMap(headers);

        CefRefPtr<CefPostData> postData = CefPostData::Create();
        CefRefPtr<CefPostDataElement> elem = CefPostDataElement::Create();
        elem->SetToBytes(body.size(), body.data());
        postData->AddElement(elem);
        req->SetPostData(postData);

        auto reqSlot = std::make_shared<CefRefPtr<CefURLRequest>>();
        // Keep the caller's callback alive here too in case Create fails.
        CefRefPtr<TranslateURLClient> client = new TranslateURLClient(
            [weakImpl, gen, reqSlot, effSource, normTarget,
             merged = std::move(merged),
             missingIdx = std::move(missingIdx),
             missingTexts = std::move(missingTexts),
             onDone](bool ok, int httpStatus, std::string respBody) mutable {
                auto strongDone = weakImpl.lock();
                if (!strongDone) return;
                {
                    std::lock_guard<std::mutex> lk(strongDone->mu);
                    auto& vec = strongDone->inflight;
                    vec.erase(std::remove(vec.begin(), vec.end(), *reqSlot), vec.end());
                }
                if (strongDone->generation.load(std::memory_order_acquire) != gen) return;

                TranslateBatchResult out;
                if (!ok) {
                    out.ok = false;
                    out.error = httpStatus == 429 ? "Translation service rate limited" : "Translation request failed";
                    onDone(std::move(out));
                    return;
                }

                std::vector<std::string> parsed;
                std::string detected;
                if (!parseGoogleTranslateBatchResponse(respBody, missingTexts.size(), parsed, detected)) {
                    out.ok = false;
                    out.error = "Invalid translation response";
                    onDone(std::move(out));
                    return;
                }

                {
                    std::lock_guard<std::mutex> lk(strongDone->mu);
                    for (size_t k = 0; k < missingIdx.size() && k < parsed.size(); ++k) {
                        merged[missingIdx[k]] = parsed[k];
                        strongDone->putCacheLocked(cacheKey(effSource, normTarget, missingTexts[k]), parsed[k]);
                        if (!detected.empty() && detected != effSource) {
                            strongDone->putCacheLocked(cacheKey(detected, normTarget, missingTexts[k]), parsed[k]);
                        }
                    }
                }

                out.ok = true;
                out.translations = std::move(merged);
                out.detectedSourceLang = !detected.empty() ? detected : (effSource == "auto" ? "" : effSource);
                onDone(std::move(out));
            });

        CefRefPtr<CefURLRequest> urlReq = CefURLRequest::Create(req, client, nullptr);
        if (!urlReq) {
            TranslateBatchResult out;
            out.ok = false;
            out.error = "Could not start translation request";
            onDone(std::move(out));
            return;
        }
        *reqSlot = urlReq;
        std::lock_guard<std::mutex> lk(strong->mu);
        strong->inflight.push_back(urlReq);
    };

    if (CefCurrentlyOn(TID_UI)) startOnUI();
    else CefPostTask(TID_UI, new TranslateTask(std::move(startOnUI)));
}

} // namespace safarium
