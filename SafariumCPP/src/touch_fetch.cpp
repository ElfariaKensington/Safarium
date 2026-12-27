#include "touch_fetch.hpp"
#include "touch_discovery.hpp"
#include "touch_artwork.hpp"

#include "include/cef_image.h"
#include "include/cef_parser.h"
#include "include/cef_request_context.h"
#include "include/cef_request_context_handler.h"
#include "include/cef_task.h"
#include "include/cef_urlrequest.h"

#include <algorithm>
#include <chrono>
#include <deque>
#include <set>
#include <span>

namespace safarium {
namespace {
using Bytes = std::vector<uint8_t>;
using Clock = std::chrono::steady_clock;
constexpr size_t kMaxJobs = 4, kMaxQueued = 128;
constexpr size_t kHTMLBytes = 220000, kManifestBytes = 120000, kIconBytes = 1200000, kFaviconBytes = 256000;
constexpr int kRequestTimeoutMs = 6000, kJobTimeoutMs = 30000, kMaxRequests = 32, kMaxRedirects = 5;
constexpr size_t kMaxDimension = 2048;

// CEF's URL parser canonicalizes host names and rejects malformed URLs. Never
// set UR_FLAG_ALLOW_STORED_CREDENTIALS or send URLs containing user information.
bool safeURL(const std::string& url, CefURLParts& parts) {
    if (url.empty() || url.size() > 32768 || !CefParseURL(url, parts)) return false;
    const auto scheme = CefString(&parts.scheme).ToString();
    return (scheme == "https" || scheme == "http") && parts.host.length &&
           !parts.username.length && !parts.password.length;
}
std::string rootURL(const std::string& url, bool forceHTTPS = false) {
    CefURLParts parts;
    if (!safeURL(url, parts)) return {};
    if (forceHTTPS) return "https://" + CefString(&parts.host).ToString() + "/";
    auto origin = CefString(&parts.origin).ToString();
    if (!origin.ends_with('/')) origin += '/';
    return origin;
}

class Task final : public CefTask {
public:
    explicit Task(std::function<void()> work) : work_(std::move(work)) {}
    void Execute() override { if (work_) work_(); }
private:
    std::function<void()> work_;
    IMPLEMENT_REFCOUNTING(Task);
};

struct Response {
    Bytes data;
    std::string finalURL, redirect;
};

class FetchClient final : public CefURLRequestClient {
public:
    FetchClient(size_t cap, bool prefixAllowed, std::function<void(Response)> done)
        : cap_(cap), prefixAllowed_(prefixAllowed), done_(std::move(done)) {}
    void OnRequestComplete(CefRefPtr<CefURLRequest> request) override {
        if (!done_) return;
        Response result;
        if (auto response = request->GetResponse()) {
            result.finalURL = response->GetURL().ToString();
            const int status = response->GetStatus();
            if (status >= 300 && status < 400)
                result.redirect = response->GetHeaderByName("Location").ToString();
            if (status >= 200 && status < 300 &&
                ((!truncated_ && request->GetRequestStatus() == UR_SUCCESS) || (truncated_ && prefixAllowed_)))
                result.data = std::move(data_);
        }
        auto callback = std::move(done_);
        callback(std::move(result));
    }
    void OnUploadProgress(CefRefPtr<CefURLRequest>, int64_t, int64_t) override {}
    void OnDownloadProgress(CefRefPtr<CefURLRequest> request, int64_t, int64_t total) override {
        if (!prefixAllowed_ && total > static_cast<int64_t>(cap_) && !truncated_) {
            truncated_ = true;
            request->Cancel();
        }
    }
    void OnDownloadData(CefRefPtr<CefURLRequest> request, const void* data, size_t length) override {
        if (truncated_ || !data) return;
        size_t allowed = std::min(cap_ - data_.size(), length);
        const auto* src = static_cast<const uint8_t*>(data);
        data_.insert(data_.end(), src, src + allowed);
        if (allowed < length) {
            truncated_ = true;
            request->Cancel();
        }
    }
    bool GetAuthCredentials(bool, const CefString&, int, const CefString&, const CefString&,
                            CefRefPtr<CefAuthCallback>) override { return false; }
private:
    size_t cap_;
    bool prefixAllowed_, truncated_ = false;
    Bytes data_;
    std::function<void(Response)> done_;
    IMPLEMENT_REFCOUNTING(FetchClient);
};

uint32_t le(std::span<const uint8_t> b, size_t offset, size_t count) {
    uint32_t value = 0;
    for (size_t i = 0; i < count; ++i) value |= uint32_t(b[offset + i]) << (8 * i);
    return value;
}
uint32_t be(std::span<const uint8_t> b, size_t offset, size_t count) {
    uint32_t value = 0;
    for (size_t i = 0; i < count; ++i) value = (value << 8) | b[offset + i];
    return value;
}
bool validSize(size_t w, size_t h) { return w > 0 && h > 0 && w <= kMaxDimension && h <= kMaxDimension; }

// Bound decoded dimensions before handing network bytes to the CEF decoder.
CefRefPtr<CefImage> decodeRaster(std::span<const uint8_t> bytes) {
    if (bytes.size() >= 24 && be(bytes, 0, 4) == 0x89504e47 && be(bytes, 4, 4) == 0x0d0a1a0a &&
        be(bytes, 12, 4) == 0x49484452 && validSize(be(bytes, 16, 4), be(bytes, 20, 4))) {
        auto image = CefImage::CreateImage();
        if (image->AddPNG(1, bytes.data(), bytes.size())) return image;
    } else if (bytes.size() >= 4 && be(bytes, 0, 2) == 0xffd8) {
        size_t pos = 2;
        while (pos + 3 < bytes.size()) {
            if (bytes[pos++] != 0xff) break;
            while (pos < bytes.size() && bytes[pos] == 0xff) ++pos;
            if (pos + 2 >= bytes.size()) break;
            const auto marker = bytes[pos++];
            if (marker == 0xda || marker == 0xd9) break;
            const auto length = be(bytes, pos, 2);
            if (length < 2 || length > bytes.size() - pos) break;
            if (marker >= 0xc0 && marker <= 0xcf && marker != 0xc4 && marker != 0xc8 && marker != 0xcc) {
                if (length < 7 || !validSize(be(bytes, pos + 5, 2), be(bytes, pos + 3, 2))) return nullptr;
                auto image = CefImage::CreateImage();
                if (image->AddJPEG(1, bytes.data(), bytes.size())) return image;
                break;
            }
            pos += length;
        }
    }
    return nullptr;
}

// ICO files can carry PNG or uncompressed 24/32-bit DIB representations.
// Choose the largest usable real image without upscaling.
CefRefPtr<CefImage> decodeIcon(const Bytes& data) {
    std::span<const uint8_t> bytes(data);
    if (auto image = decodeRaster(bytes)) return image;
    if (bytes.size() < 6 || le(bytes, 0, 4) != 0x00010000) return nullptr;
    const size_t count = std::min<size_t>(le(bytes, 4, 2), (bytes.size() - 6) / 16);
    CefRefPtr<CefImage> best;
    for (size_t i = 0; i < count; ++i) {
        const size_t entry = 6 + i * 16;
        const size_t length = le(bytes, entry + 8, 4), offset = le(bytes, entry + 12, 4);
        if (offset > bytes.size() || length > bytes.size() - offset) continue;
        auto payload = bytes.subspan(offset, length);
        auto image = decodeRaster(payload);
        if (!image && payload.size() >= 40 && le(payload, 0, 4) == 40 && le(payload, 16, 4) == 0) {
            size_t w = le(payload, 4, 4), h2 = le(payload, 8, 4), h = h2 / 2;
            auto depth = le(payload, 14, 2);
            if (!validSize(w, h) || h2 != h * 2 || (depth != 24 && depth != 32)) continue;
            const size_t stride = ((w * depth + 31) / 32) * 4, maskStride = ((w + 31) / 32) * 4;
            const size_t maskOffset = 40 + stride * h;
            if (maskOffset > payload.size()) continue;
            const bool hasMask = maskStride * h <= payload.size() - maskOffset;
            Bytes pixels(w * h * 4);
            bool hasAlpha = false;
            for (size_t y = 0; y < h; ++y) for (size_t x = 0; x < w; ++x) {
                auto src = payload.data() + 40 + (h - y - 1) * stride + x * (depth / 8);
                auto dst = pixels.data() + (y * w + x) * 4;
                std::copy_n(src, 3, dst);
                dst[3] = depth == 32 ? src[3] : 0;
                hasAlpha |= dst[3] != 0;
            }
            for (size_t y = 0; y < h; ++y) for (size_t x = 0; x < w; ++x) {
                auto& alpha = pixels[(y * w + x) * 4 + 3];
                if (!hasAlpha) alpha = 255;
                if (hasMask && (payload[maskOffset + (h - y - 1) * maskStride + x / 8] & (0x80 >> (x % 8)))) alpha = 0;
            }
            image = CefImage::CreateImage();
            if (!image->AddBitmap(1, int(w), int(h), CEF_COLOR_TYPE_BGRA_8888, CEF_ALPHA_TYPE_POSTMULTIPLIED,
                                  pixels.data(), pixels.size())) image = nullptr;
        }
        if (image && (!best || image->GetWidth() * image->GetHeight() > best->GetWidth() * best->GetHeight())) best = image;
    }
    return best;
}

Bytes encodePNG(CefRefPtr<CefImage> image, bool colorOnly = false) {
    if (!image) return {};
    // A fallback favicon is for color extraction only, even when the ICO has a
    // large representation. Keep its encoded size below the touch threshold.
    if (colorOnly && std::min(image->GetWidth(), image->GetHeight()) >= 72) {
        int w = 0, h = 0;
        auto source = image->GetAsBitmap(1, CEF_COLOR_TYPE_RGBA_8888, CEF_ALPHA_TYPE_POSTMULTIPLIED, w, h);
        if (!source || !validSize(w, h) || source->GetSize() != size_t(w) * h * 4) return {};
        Bytes pixels(source->GetSize());
        if (source->GetData(pixels.data(), pixels.size(), 0) != pixels.size()) return {};
        const int nw = std::max(1, w * 64 / std::max(w, h)), nh = std::max(1, h * 64 / std::max(w, h));
        Bytes scaled(size_t(nw) * nh * 4);
        for (int y = 0; y < nh; ++y) for (int x = 0; x < nw; ++x)
            std::copy_n(pixels.data() + (size_t((2*y+1)*h/(2*nh)) * w + (2*x+1)*w/(2*nw)) * 4,
                        4, scaled.data() + (size_t(y) * nw + x) * 4);
        image = CefImage::CreateImage();
        if (!image->AddBitmap(1, nw, nh, CEF_COLOR_TYPE_RGBA_8888, CEF_ALPHA_TYPE_POSTMULTIPLIED,
                              scaled.data(), scaled.size())) return {};
    }
    int w = 0, h = 0;
    auto raw = image->GetAsPNG(1, true, w, h);
    if (!raw || !raw->GetSize() || raw->GetSize() > 8 * 1024 * 1024) return {};
    Bytes png(raw->GetSize());
    if (raw->GetData(png.data(), png.size(), 0) != png.size()) return {};
    return png;
}

} // namespace

struct TouchFetcher::State : std::enable_shared_from_this<State> {
    struct Job : std::enable_shared_from_this<Job> {
        std::weak_ptr<State> owner;
        std::string root, page, finalRoot, themeColor, manifest, description;
        bool favicon = false, descriptionOnly = false, preview = false, probedRoot = false;
        std::vector<TouchCandidate> pageFallback;
        std::vector<Callback> callbacks;
        std::vector<DescriptionCallback> descCallbacks;
        std::vector<PreviewCallback> previewCallbacks;
        std::vector<TouchCandidate> probes;
        std::set<std::string> seen;
        CefRefPtr<CefURLRequest> request;
        Clock::time_point deadline;
        std::string currentURL;
        size_t nextProbe = 0, smallArea = 0;
        Bytes bestSmall;
        enum class Phase { HTML, Manifest, Icons, Fallback } phase = Phase::HTML;
        int token = 0, attempts = 0, redirects = 0;
        bool stopped = false, strictSquare = false;

        void cancel() {
            stopped = true;
            ++token;
            if (request) { auto active = request; request = nullptr; active->Cancel(); }
            callbacks.clear();
            descCallbacks.clear();
        }
        void begin();
        void fetch(std::string url, bool redirect = false);
        void received(int expected, Response response);
        void next();
        void finish(Bytes png = {});
    };
    std::deque<std::shared_ptr<Job>> pending;
    std::vector<std::shared_ptr<Job>> active;
    CefRefPtr<CefRequestContext> context;
    uint64_t epoch = 0;

    void pump() {
        auto keepAlive = shared_from_this();
        while (active.size() < kMaxJobs && !pending.empty()) {
            auto job = pending.front();
            pending.pop_front();
            active.push_back(job);
            if (!context) {
                CefRequestContextSettings settings;
                context = CefRequestContext::CreateContext(settings, nullptr);
            }
            job->begin();
        }
    }
    void finish(const std::shared_ptr<Job>& job, Bytes png) {
        auto keepAlive = shared_from_this();
        auto found = std::find(active.begin(), active.end(), job);
        if (found == active.end()) return;
        active.erase(found);
        auto callbacks = std::move(job->callbacks);
        auto descCallbacks = std::move(job->descCallbacks);
        auto previewCallbacks = std::move(job->previewCallbacks);
        auto generation = epoch;
        for (auto& callback : callbacks) {
            if (generation != epoch) break;
            if (callback) callback(png, job->themeColor);
        }
        for (auto& callback : descCallbacks) {
            if (generation != epoch) break;
            if (callback) callback(job->description);
        }
        for (auto& callback : previewCallbacks) {
            if (generation != epoch) break;
            if (callback) callback(png, job->description);
        }
        pump();
    }
    void cancelAll() {
        ++epoch;
        pending.clear();
        auto jobs = std::move(active);
        active.clear();
        for (const auto& job : jobs) job->cancel();
        context = nullptr;
    }
};

void TouchFetcher::State::Job::begin() {
    deadline = Clock::now() + std::chrono::milliseconds(kJobTimeoutMs);
    fetch((favicon || descriptionOnly) ? page : root);
}

void TouchFetcher::State::Job::fetch(std::string url, bool redirect) {
    if (stopped) return;
    if (attempts >= kMaxRequests || Clock::now() >= deadline) { finish(); return; }
    if (!redirect) redirects = 0;
    CefURLParts parts;
    if (!safeURL(url, parts)) { received(token, {}); return; }
    auto state = owner.lock();
    if (!state || !state->context) { finish(); return; }
    currentURL = std::move(url);
    ++attempts;
    int expected = ++token;
    const bool html = phase == Phase::HTML;
    const size_t cap = html ? kHTMLBytes : phase == Phase::Manifest ? kManifestBytes :
                       (favicon || phase == Phase::Fallback) ? kFaviconBytes : kIconBytes;
    auto cefRequest = CefRequest::Create();
    cefRequest->SetURL(currentURL);
    cefRequest->SetMethod("GET");
    cefRequest->SetFlags(UR_FLAG_STOP_ON_REDIRECT | UR_FLAG_NO_RETRY_ON_5XX);
    cefRequest->SetReferrer("", REFERRER_POLICY_NO_REFERRER);
    cefRequest->SetHeaderByName("User-Agent", "Mozilla/5.0 (Macintosh; Intel Mac OS X 10_15_7) AppleWebKit/605.1.15 (KHTML, like Gecko) Version/18.0 Safari/605.1.15", true);
    cefRequest->SetHeaderByName("Accept", html ? "text/html,application/xhtml+xml,application/xml;q=0.9,*/*;q=0.8" :
        phase == Phase::Manifest ? "application/manifest+json,application/json,*/*;q=0.5" :
                                   "image/png,image/webp,image/jpeg,image/*;q=0.8,*/*;q=0.5", true);
    if (html) cefRequest->SetHeaderByName("Accept-Language", "en-US,en;q=0.9", true);
    const auto weak = weak_from_this();
    CefRefPtr<FetchClient> client = new FetchClient(cap, html, [weak, expected](Response response) {
        if (auto job = weak.lock()) job->received(expected, std::move(response));
    });
    auto created = CefURLRequest::Create(cefRequest, client, state->context);
    if (stopped || token != expected) return;
    request = std::move(created);
    if (!request) { received(expected, {}); return; }
    const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now()).count();
    CefPostDelayedTask(TID_UI, new Task([weak, expected] {
        if (auto job = weak.lock(); job && !job->stopped && job->token == expected) {
            // Invalidate first: a Cancel-triggered completion must not advance twice.
            auto active = job->request;
            job->request = nullptr;
            ++job->token;
            if (active) active->Cancel();
            job->received(job->token, {});
        }
    }), std::max<int64_t>(1, std::min<int64_t>(kRequestTimeoutMs, remaining)));
}

void TouchFetcher::State::Job::received(int expected, Response response) {
    if (stopped || expected != token) return;
    ++token;
    request = nullptr;
    if (!response.redirect.empty() && redirects < kMaxRedirects) {
        CefString resolved;
        CefURLParts parts;
        if (CefResolveURL(currentURL, response.redirect, resolved) && safeURL(resolved.ToString(), parts)) {
            ++redirects;
            fetch(resolved.ToString(), true);
            return;
        }
    }
    const std::string finalURL = response.finalURL.empty() ? currentURL : response.finalURL;
    if (phase == Phase::HTML) {
        finalRoot = rootURL(finalURL);
        if (descriptionOnly) {
            description = discoverPageDescription(std::string(response.data.begin(), response.data.end()));
            finish();
            return;
        }
        if (preview) {
            const std::string htmlStr(response.data.begin(), response.data.end());
            description = discoverPageDescription(htmlStr);
            probes = discoverPagePreviewImages(htmlStr, finalURL);
            if (probes.empty()) { finish(); return; }
            phase = Phase::Icons;
            next();
            return;
        }
        if (favicon) {
            bool hasDeclared = false;
            probes = discoverTabFavicons(std::string(response.data.begin(), response.data.end()), finalURL, root, &hasDeclared);
            if (!hasDeclared && !probedRoot && page != root && finalURL != root) {
                pageFallback = std::move(probes);
                probedRoot = true;
                fetch(root);
                return;
            }
            for (auto& fallback : pageFallback)
                if (std::none_of(probes.begin(), probes.end(), [&](const auto& p) { return p.url == fallback.url; }))
                    probes.push_back(std::move(fallback));
            phase = Phase::Icons;
            next();
            return;
        }
        auto discovery = discoverTouchIcons(std::string(response.data.begin(), response.data.end()), finalURL, root);
        themeColor = std::move(discovery.themeColorHex);
        manifest = std::move(discovery.manifestURL);
        for (auto& probe : discovery.probes)
            if (seen.insert(probe.url).second) probes.push_back(std::move(probe));
        phase = Phase::Icons;
    } else if (phase == Phase::Manifest) {
        for (auto& probe : manifestTouchIcons(std::string(response.data.begin(), response.data.end()), finalURL))
            if (seen.insert(probe.url).second) probes.push_back(std::move(probe));
        phase = Phase::Icons;
    } else if (auto image = decodeIcon(response.data)) {
        const size_t w = image->GetWidth(), h = image->GetHeight();
        if (w >= 16 && h >= 16) {
            if (preview) {
                if (w >= 32 && h >= 32) {
                    auto png = encodePNG(image);
                    if (!png.empty()) { finish(std::move(png)); return; }
                }
            } else if (favicon) {
                if (isFaviconArtworkSize(int(w), int(h))) {
                    auto png = encodePNG(image);
                    if (!png.empty()) { finish(std::move(png)); return; }
                }
            } else if (phase == Phase::Fallback) {
                auto png = encodePNG(image, true);
                if (!png.empty()) { finish(std::move(png)); return; }
            } else {
                const double ratio = double(w) / double(h);
                if (ratio >= (strictSquare ? .88 : .78) && ratio <= (strictSquare ? 1.14 : 1.28)) {
                    if (std::min(w, h) >= 72) {
                        auto png = encodePNG(image);
                        if (!png.empty()) { finish(std::move(png)); return; }
                    } else if (w * h > smallArea) {
                        auto png = encodePNG(image);
                        if (!png.empty()) { smallArea = w * h; bestSmall = std::move(png); }
                    }
                }
            }
        }
    }
    next();
}

void TouchFetcher::State::Job::next() {
    if (stopped) return;
    if (attempts >= kMaxRequests || Clock::now() >= deadline) { finish(); return; }
    if (phase == Phase::Icons && nextProbe < probes.size()) {
        strictSquare = probes[nextProbe].strictSquare;
        fetch(probes[nextProbe++].url);
        return;
    }
    if (favicon) { finish(); return; }
    if (phase == Phase::Icons && !manifest.empty()) {
        phase = Phase::Manifest;
        auto url = std::move(manifest);
        manifest.clear();
        fetch(std::move(url));
        return;
    }
    if (phase == Phase::Icons) {
        if (!bestSmall.empty()) { finish(); return; }
        phase = Phase::Fallback;
        for (const auto& origin : {finalRoot, root}) {
            if (origin.empty()) continue;
            auto url = origin + "favicon.ico";
            if (seen.insert(url).second) probes.push_back({std::move(url), false});
        }
    }
    if (nextProbe < probes.size()) { fetch(probes[nextProbe++].url); return; }
    finish();
}

void TouchFetcher::State::Job::finish(Bytes png) {
    if (stopped) return;
    stopped = true;
    ++token;
    request = nullptr;
    if (png.empty()) png = std::move(bestSmall);
    if (auto state = owner.lock()) state->finish(shared_from_this(), std::move(png));
}

TouchFetcher::TouchFetcher() : state_(std::make_shared<State>()) {}
TouchFetcher::~TouchFetcher() { cancelAll(); }

void TouchFetcher::request(std::string pageURL, Callback callback, bool favicon) {
    if (!callback || !CefCurrentlyOn(TID_UI)) return;
    auto root = rootURL(pageURL, true);
    if (root.empty() || state_->pending.size() >= kMaxQueued) {
        const auto weak = std::weak_ptr<State>(state_);
        const auto generation = state_->epoch;
        CefPostTask(TID_UI, new Task([weak, generation, cb = std::move(callback)] {
            if (auto state = weak.lock(); state && state->epoch == generation) cb({}, {});
        }));
        return;
    }
    for (const auto& job : state_->active) {
        if (!job->descriptionOnly && !job->preview && job->root == root && job->favicon == favicon) { job->callbacks.push_back(std::move(callback)); return; }
    }
    for (const auto& job : state_->pending) {
        if (!job->descriptionOnly && !job->preview && job->root == root && job->favicon == favicon) { job->callbacks.push_back(std::move(callback)); return; }
    }
    auto job = std::make_shared<State::Job>();
    job->owner = state_;
    job->root = std::move(root);
    job->page = std::move(pageURL);
    job->favicon = favicon;
    job->callbacks.push_back(std::move(callback));
    state_->pending.push_back(std::move(job));
    state_->pump();
}

void TouchFetcher::requestDescription(std::string pageURL, DescriptionCallback callback) {
    if (!callback || !CefCurrentlyOn(TID_UI)) return;
    CefURLParts parts;
    if (!safeURL(pageURL, parts) || state_->pending.size() >= kMaxQueued) {
        const auto weak = std::weak_ptr<State>(state_);
        const auto generation = state_->epoch;
        CefPostTask(TID_UI, new Task([weak, generation, cb = std::move(callback)] {
            if (auto state = weak.lock(); state && state->epoch == generation) cb({});
        }));
        return;
    }
    for (const auto& job : state_->active) {
        if (job->descriptionOnly && job->page == pageURL) { job->descCallbacks.push_back(std::move(callback)); return; }
    }
    for (const auto& job : state_->pending) {
        if (job->descriptionOnly && job->page == pageURL) { job->descCallbacks.push_back(std::move(callback)); return; }
    }
    auto job = std::make_shared<State::Job>();
    job->owner = state_;
    job->root = rootURL(pageURL, true);
    job->page = std::move(pageURL);
    job->descriptionOnly = true;
    job->descCallbacks.push_back(std::move(callback));
    state_->pending.push_back(std::move(job));
    state_->pump();
}

void TouchFetcher::requestPagePreview(std::string pageURL, PreviewCallback callback) {
    if (!callback || !CefCurrentlyOn(TID_UI)) return;
    CefURLParts parts;
    if (!safeURL(pageURL, parts) || state_->pending.size() >= kMaxQueued) {
        const auto weak = std::weak_ptr<State>(state_);
        const auto generation = state_->epoch;
        CefPostTask(TID_UI, new Task([weak, generation, cb = std::move(callback)] {
            if (auto state = weak.lock(); state && state->epoch == generation) cb({}, {});
        }));
        return;
    }
    for (const auto& job : state_->active) {
        if (job->preview && job->page == pageURL) { job->previewCallbacks.push_back(std::move(callback)); return; }
    }
    for (const auto& job : state_->pending) {
        if (job->preview && job->page == pageURL) { job->previewCallbacks.push_back(std::move(callback)); return; }
    }
    auto job = std::make_shared<State::Job>();
    job->owner = state_;
    job->root = rootURL(pageURL, true);
    job->page = std::move(pageURL);
    job->preview = true;
    job->previewCallbacks.push_back(std::move(callback));
    state_->pending.push_back(std::move(job));
    state_->pump();
}

void TouchFetcher::cancelAll() { if (state_) state_->cancelAll(); }

} // namespace safarium
