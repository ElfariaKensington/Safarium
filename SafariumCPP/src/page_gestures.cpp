#include "safarium_app.hpp"
#include "json_lite.hpp"
#include "scroll_units.hpp"
#ifdef __APPLE__
#include "cef_surface_mac.hpp"
#include "web_scroller_mac.hpp"
#endif
#include <algorithm>
#include <array>
#include <chrono>

namespace safarium {
using namespace lg;
namespace {
double gestureTime() {
    return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

// Compare broad regions, ignoring small repaints such as a progress strip,
// spinner or scrollbar. A new paint can still be the departing SPA view.
bool stillShowsSource(const Image& live, const Image& source, const Image& destination) {
    if (!live || !source || !destination) return false;
    const auto a = source.pixels(), b = destination.pixels(), current = live.pixels();
    if (a.empty() || b.empty() || current.empty()) return false;
    constexpr int columns = 32, rows = 24, samples = 5;
    auto region = [&](const Image& image, std::span<const uint8_t> pixels, int x, int y) {
        std::array<int, 3> sum{};
        for (int j = 0; j < samples; ++j) {
            const int sy = ((y * samples + j) * 2 + 1) * image.height() / (2 * rows * samples);
            for (int i = 0; i < samples; ++i) {
                const int sx = ((x * samples + i) * 2 + 1) * image.width() / (2 * columns * samples);
                const auto offset = (size_t(sy) * image.width() + sx) * 4;
                for (int c = 0; c < 3; ++c) sum[c] += pixels[offset + c];
            }
        }
        return sum;
    };
    // Compare only areas that distinguish the two pages. Require a clear
    // preference for the old view so dynamic or identical pages can resume.
    int fromSource = 0, fromDestination = 0, changedRegions = 0;
    for (int y = 1; y < rows; ++y) {
        for (int x = 0; x < columns; ++x) {
            const auto old = region(source, a, x, y);
            const auto target = region(destination, b, x, y);
            const auto now = region(live, current, x, y);
            bool changed = false;
            for (int c = 0; c < 3; ++c) {
                if (std::abs(old[c] - target[c]) < 5 * samples * samples) continue;
                changed = true;
                fromSource += std::abs(now[c] - old[c]);
                fromDestination += std::abs(now[c] - target[c]);
            }
            if (changed) ++changedRegions;
        }
    }
    return changedRegions >= 8 && fromSource * 3 < fromDestination * 2;
}

}

void SafariumApp::updatePageMetrics(WebTabSlot& slot) {
    if (!slot.tab || slot.metricsRequestInFlight) return;
    slot.metricsRequestInFlight = true;
    slot.tab->requestPageInfo("Page.getLayoutMetrics", {}, [this,id=slot.slotId,request=++slot.metricsRequest,
                                                           rev=slot.navigationRevision](Json response) {
        int index = findTabIndexBySlotId(id);
        if (index < 0) return;
        auto& current = webTabs_[index];
        if (request != current.metricsRequest || rev != current.navigationRevision) return;
        current.metricsRequestInFlight = false;
        const auto& view = response.get("cssVisualViewport");
        const auto& content = response.get("cssContentSize");
        if (!view.isObject() || !content.isObject() || view.get("clientWidth").asDouble() <= 0) return;
        if (!current.viewport.hasInnerMetrics) {
            const float scale = float(view.get("scale").asDouble(1));
            current.viewportScale = scale <= 1.001f ? 1.f : scale;
            current.scrollX = view.get("pageX").asDouble();
            auto& v = current.viewport;
            v.x = current.scrollX;
            v.y = view.get("pageY").asDouble();
            v.height = response.get("cssLayoutViewport").get("clientHeight").asDouble(
                view.get("clientHeight").asDouble() * current.viewportScale);
            v.contentHeight = content.get("height").asDouble();
            v.scale = current.viewportScale;
            if (index == bar_.selected) syncPageScroll(current,true);
        }
        current.maxScrollX = std::max(0.,content.get("width").asDouble() - view.get("clientWidth").asDouble());
    });
}

void SafariumApp::updateNavigationEntries(WebTabSlot& slot) {
    if (!slot.tab) return;
    // Use the browser-side CEF visitor shared with the history menu.
    // It works even when the DevTools session is unavailable.
    slot.tab->requestPageInfo("Safarium.getNavigationHistory", {}, [this,id=slot.slotId,rev=slot.navigationRevision](Json response) {
        int index = findTabIndexBySlotId(id);
        if (index < 0 || webTabs_[index].navigationRevision != rev) return;
        auto& current = webTabs_[index];
        int pos = response.get("currentIndex").asInt(-1);
        auto& entries = response.get("entries").aval;
        if (pos < 0 || pos >= int(entries.size())) return;
        const std::string posUrl = entries[pos].get("url").sval;
        const bool mockStep = current.pendingLiveHistoryStep && !WebEngine::shared().isAvailable();
        if (posUrl != current.url && !mockStep) return;

        const int prevPos = current.navigationIndex;
        current.navigationEntries.clear();
        current.navigationEntries.reserve(entries.size());
        for (const auto& item : entries) {
            current.navigationEntries.push_back({item.get("index").asInt(), item.get("url").sval, item.get("title").sval});
        }
        current.navigationIndex = pos;
        if (current.minLiveNavigationIndex < 0 || current.minLiveNavigationIndex > pos)
            current.minLiveNavigationIndex = pos;
        if (current.pendingRestoredNavigation) {
            current.minLiveNavigationIndex = pos;
            current.pendingRestoredNavigation = false;
        } else if (prevPos >= 0 && pos > prevPos && pos > current.minLiveNavigationIndex &&
                   !current.pendingLiveHistoryStep && pos == int(entries.size()) - 1 &&
                   index < int(histories_.size())) {
            histories_[index].restoredForward.clear();
            histories_[index].previews.forward.clear();
        }
        if (!current.isLoading) current.pendingLiveHistoryStep = false;

        if (mockStep && posUrl != current.url) {
            current.url = posUrl;
            if (index < int(bar_.tabs.size())) {
                auto& tab = bar_.tabs[index];
                if (!tab.address.empty() && !tab.address.starts_with("safarium://")) {
                    tab.address = posUrl;
                    const std::string title = entries[pos].get("title").sval;
                    tab.title = title.empty() ? extractDomain(posUrl) : title;
                    current.pageTitle = tab.title;
                    tab.favicon = makeDomainArtwork(extractDomain(posUrl));
                }
            }
            if (index < int(histories_.size())) {
                auto& h = histories_[index];
                if (h.cursor >= 0 && h.cursor < int(h.stack.size()) &&
                    !h.stack[h.cursor].empty() && !h.stack[h.cursor].starts_with("safarium://")) {
                    h.stack[h.cursor] = posUrl;
                }
            }
        }

        // Reserve zero for missing entries. Discard snapshots from a
        // truncated forward branch or a reused history index.
        auto entry = [&](int i) { return i >= 0 && i < int(entries.size()) ? i + 1 : 0; };
        std::erase_if(snapshots_, [&](const auto& snap) {
            return snap.slot == id && (snap.entry <= 0 || snap.entry > int(entries.size()) ||
                entries[snap.entry-1].get("url").sval != snap.url);
        });
        current.entryId = entry(pos);
        current.backEntryId = pos > current.minLiveNavigationIndex ? entry(pos-1) : 0;
        current.forwardEntryId = entry(pos+1);
        // A restored URL gets a Chromium entry only after navigation. Bind
        // the preview to that entry before accepting a paint for the reveal.
        if (swipe_.isHoldingCommittedSnapshot() && swipeDestination_.slot == id &&
            !swipeDestination_.entry && !swipeDestination_.url.empty() && swipeDestination_.url == posUrl)
            swipeDestination_.entry = current.entryId;

        // Address commits update history before the final loading callback.
        // Start the toolbar glide now, and enforce minLiveNavigationIndex bounds.
        if (current.isLoading || current.minLiveNavigationIndex > 0 || mockStep) {
            current.canGoBack = current.backEntryId != 0;
            current.canGoForward = current.forwardEntryId != 0;
            if (index == bar_.selected) syncNavState();
        }
    });
}

void SafariumApp::rememberFrame(WebTabSlot& slot) {
    if (!slot.entryId || !slot.frame || slot.failure.error()) return;
    // CEF may rehydrate the displayed frame and reuse its backing storage
    // on the next paint. Freeze the pixels before leaving the entry.
    const auto& frame = slot.frame;
    const bool bgra = frame.hasNativeBGRAStorage();
    auto image = Image::fromPixels(frame.width(), frame.height(), bgra ? frame.bgraPixels() : frame.pixels(),
                                   bgra ? PixelFormat::PremultipliedBGRA8 : PixelFormat::PremultipliedRGBA8);
    const int entry = std::exchange(slot.entryId, 0);
    if (!image) return;
    const bool meaningful = isMeaningfulThumbnailFrame(image);
    if (meaningful) slot.thumbnail = image;
    const float scale = slot.lastResizeScale > 0 ? slot.lastResizeScale : webDeviceScale();
    std::erase_if(snapshots_, [&](auto& s) { return s.slot == slot.slotId && s.entry == entry; });
    snapshots_.push_back({slot.slotId,entry,std::move(image),{frame.width()/scale,frame.height()/scale},slot.pageBackground,slot.url});
    if (meaningful && fitsHistoryPane(frame) && frame.revision() != slot.departingPaintRev)
        snapshots_.back().previewKey = HistoryPreviewKeys::newKey();
#ifdef __APPLE__
    if (auto surface = frame.nativeSurface())
        snapshots_.back().encoded = macNavigationData(*surface);
#endif
    // Retain older full-resolution captures in their original encoded form
    // before evicting entries. Count both representations against the budget.
    constexpr size_t budget = 64 * 1024 * 1024;
    if (snapshots_.size() > 6) snapshots_.erase(snapshots_.begin());
    auto decodedBytes = [](const PageSnapshot& s) { return size_t(s.image.width()) * s.image.height() * 4; };
    size_t bytes = 0;
    for (const auto& s : snapshots_) bytes += decodedBytes(s) + (s.encoded ? s.encoded->size() : 0);
    for (auto& s : snapshots_) {
        if (bytes <= budget || &s == &snapshots_.back()) break;
        if (!s.encoded || !s.image) continue;
        bytes -= decodedBytes(s);
        s.image = {};
    }
    while (bytes > budget && snapshots_.size() > 1) {
        const auto& s = snapshots_.front();
        bytes -= decodedBytes(s) + (s.encoded ? s.encoded->size() : 0);
        snapshots_.erase(snapshots_.begin());
    }
    if (bytes > budget) snapshots_.back().encoded.reset();
}

// A load completion and a compositor paint can arrive in either order.
// Never swap a real history preview for Chromium's initial empty surface.
// The controller's timeout still handles genuinely solid-color documents.
void SafariumApp::revealSwipeIfReady(const WebTabSlot& slot) {
    if (!swipe_.isHoldingCommittedSnapshot() || slot.slotId != swipeDestination_.slot ||
        !slot.entryId || slot.entryId != swipeDestination_.entry || slot.isLoading || !slot.frame) return;
    if (slot.frame.revision() == slot.departingPaintRev || !isMeaningfulThumbnailFrame(slot.frame)) return;
    for (const auto& source : snapshots_) {
        if (source.slot == slot.slotId && source.entry == swipeSourceEntry_ &&
            stillShowsSource(slot.frame, source.image, swipeDestination_.image)) return;
    }
    swipe_.revealCommittedSnapshot();
}

void SafariumApp::syncPageScroll(const WebTabSlot& slot, bool fresh) {
    if (activeTabIsStartPage() || activeTabIsHistoryPage()) return;
    if (slot.failure.error()) {
        // The browser paints a one-screen error page. A previous document
        // can still supply scroll position, zoom and inner scroller metrics.
        const float height = webBounds().h;
        elastic_.updateMetrics({.contentHeight = height, .viewportHeight = height,
                                .synchronousPosition = true}, true, gestureTime());
        return;
    }
    const auto& v = slot.viewport;
    if (fresh) pullRefresh_.notifyScrollY(v.y);
    const float zoom = std::max(.25f,zoomPercent_*.01f);
    elastic_.updateMetrics({v.y,v.contentHeight,v.height>1 ? v.height : webBounds().h/zoom,
        v.innerUp,v.innerDown,v.scale <= 1.01f,slot.isLoading,v.scale,zoom},fresh,gestureTime());
}

void SafariumApp::loadingChanged(bool loading) {
    // A navigation that wins the race with a pending capture owns the tab.
    if (loading && refreshRequest_) {
        refreshRequest_.reset();
        pullRefresh_.notifyRefreshTerminated();
    }
    pullRefresh_.notifyPageLoadingStateChanged(loading, gestureTime());
}

void SafariumApp::cancelPendingPull() {
    refreshScroll_.reset();
    refreshRequest_.reset();
    pullRefresh_.notifyRefreshTerminated();
    pullRefresh_.cancelPendingPull(gestureTime());
}

void SafariumApp::deliverNativeWheel(Vec2 delta, ScrollPhase phase) {
    const auto& wheel = nativeWheel_;
    auto event = InputEvent::signal(InputEvent::Scroll);
    event.precise = true;
    event.phase = phase;
    event.x = wheel.x; event.y = wheel.y;
    event.dx = delta.x; event.dy = delta.y;
    if (wheel.startPage) {
        if (activeTabIsStartPage()) startPageScroll(event);
        return;
    }
    const int index = findTabIndexBySlotId(wheel.slot);
    if (index < 0) return;
    auto& slot = webTabs_[index];
    if (!slot.tab) return;
    if (slot.failure.error()) {
        if (index == bar_.selected && slot.navigationRevision == wheel.navigation)
            elastic_.handle(event, gestureTime());
        return;
    }
    // On off-screen surfaces the shell owns the rubber band. Split each
    // frame at the boundary, keeping momentum out of pull-to-refresh.
    if (!slot.tab->hasNativeChildView() && index == bar_.selected &&
        slot.navigationRevision == wheel.navigation && slot.viewport.height > 1 &&
        slot.viewport.contentHeight > 0) {
        const auto result = elastic_.handle(event, gestureTime());
        event.dy = result.consumed ? 0.f : result.residualDeltaY.value_or(event.dy);
        if (!event.dx && !event.dy && phase != ScrollPhase::Ended &&
            phase != ScrollPhase::MomentumEnded) return;
    }
    slot.tab->sendTrackpadScroll(wheel.x, wheel.y, event.dx, event.dy, phase);
}

void SafariumApp::finishNativeWheel() {
    if (nativeWheel_.sent)
        deliverNativeWheel({}, nativeWheel_.momentum ? ScrollPhase::MomentumEnded : ScrollPhase::Ended);
    nativeWheel_ = {};
}

void SafariumApp::stepNativeWheel(double now) {
    auto& wheel = nativeWheel_;
    if (!wheel.active()) return;
    if (!wheel.glide.active()) {
        if (now >= wheel.end) finishNativeWheel();
        return;
    }
    if (tabOverviewOpen_ || webFullscreen_ || pinch_.active() || prefersReducedMotion() ||
        wheel.startPage != activeTabIsStartPage()) return finishNativeWheel();
    if (!wheel.startPage) {
        if (bar_.selected < 0 || bar_.selected >= int(webTabs_.size())) return finishNativeWheel();
        const auto& slot = webTabs_[bar_.selected];
        if (wheel.slot != slot.slotId || wheel.navigation != slot.navigationRevision ||
            !slot.tab || (!slot.failure.error() && slot.viewportScale > 1.01f)) return finishNativeWheel();
    }

    const auto delta = wheel.glide.step(now);
    if (delta.x || delta.y) {
        // Follow the trackpad's direct -> momentum sequence. A fresh turn
        // reclaims the current velocity without leaving an open fling.
        const bool coast = wheel.sent && wheel.glide.coasting(now);
        if (wheel.momentum != coast) {
            deliverNativeWheel({}, wheel.momentum ? ScrollPhase::MomentumEnded : ScrollPhase::Ended);
            wheel.sent = false;
            wheel.momentum = coast;
        }
        if (coast)
            deliverNativeWheel(delta, wheel.sent ? ScrollPhase::MomentumChanged : ScrollPhase::MomentumBegan);
        else
            deliverNativeWheel(delta, wheel.sent ? ScrollPhase::Changed : ScrollPhase::Began);
        wheel.sent = true;
    }
    if (!wheel.glide.active()) finishNativeWheel();
}

void SafariumApp::stepScroll() {
    const auto now = gestureTime();
    stepNativeWheel(now);
    if (refreshRequest_) dispatchPageRefresh(now);
    if (refreshScroll_) deliverRefreshScroll(now);
#ifdef __APPLE__
    // Native CEF paints under the preview. Same-document history changes
    // need not emit a load-end, viewport or layer-tree update.
    if (swipe_.isHoldingCommittedSnapshot() && time_ >= swipeNextCapture_ &&
        bar_.selected >= 0 && bar_.selected < int(webTabs_.size())) {
        auto& current = webTabs_[bar_.selected];
        swipeNextCapture_ = time_ + .15f;
        if (current.slotId == swipeDestination_.slot && current.tab && current.tab->hasNativeChildView() &&
            !current.isLoading) {
            if ((!current.entryId || current.entryId != swipeDestination_.entry) && current.url == swipeDestination_.url)
                updateNavigationEntries(current);
            if (current.entryId && current.entryId == swipeDestination_.entry) current.tab->requestBackgroundSnapshot();
        }
    }
    if (bar_.selected >= 0 && bar_.selected < int(webTabs_.size())) {
        auto& current = webTabs_[bar_.selected];
        if (current.reloadHold) {
            if (time_ - current.reloadHoldStartedAt >= current.coverLifetime() || current.failure.error() ||
                webFullscreen_ || swipe_.visuals()) {
                clearReloadHold(current);
            } else if (current.reloadHoldCommitted && time_ >= current.reloadHoldNextCapture &&
                       current.tab && current.tab->hasNativeChildView()) {
                current.reloadHoldNextCapture = time_ + (current.refreshCover ? .10f : .06f);
                current.tab->requestBackgroundSnapshot();
            }
        }
    }
#endif
    if (activeTabIsStartPage()) {
        elastic_.reducedMotion = prefersReducedMotion();
        elastic_.updateMetrics({.scrollY = startScroll_.offset().y,
                                .contentHeight = startScroll_.contentSize.y,
                                .viewportHeight = startScroll_.frame.h,
                                .synchronousPosition = true}, true, now);
    } else if (bar_.selected >= 0 && bar_.selected < int(webTabs_.size())) {
        auto& slot = webTabs_[bar_.selected];
        if (slot.pinchMetricsPending) {
            slot.pinchMetricsPending = false;
            syncPageScroll(slot,false);
        }
    }
    pullRefresh_.step(now);
    elastic_.stepAnimation(now);
#ifdef __APPLE__
    if (liveText_) updateLiveText();
    if (profile_->nativeLifecycle) {
        const bool validTab = bar_.selected >= 0 && bar_.selected < int(webTabs_.size());
        const bool eligible = validTab && tabWindowHandle_ && !activeTabIsStartPage() && !activeTabIsHistoryPage() &&
            auxiliaryWindow_ == AuxiliaryWindow::None && !webFullscreen_ && !privateLocked_ &&
            !tabOverviewOpen_ && !overviewAnimating_ && !settingsSheetOpen_ && !privacySheetOpen_ &&
            !jsAlert_.isOpen() && !isPermissionDialogOpen() && !isFileDialogOpen();
        if (eligible) {
            const auto& slot = webTabs_[bar_.selected];
            const auto& v = slot.viewport;
            const auto web = webBounds();
            const float top = std::max(web.y, chromeBottom());
            const float zoom = std::max(.25f, zoomPercent_ * .01f);
            const auto bg = slot.pageBackground;
            const bool dark = bg.w > .5f ? (.2126f * bg.x + .7152f * bg.y + .0722f * bg.z) < .5f : darkMode_;
            SafariumUpdateWebScroller(this, tabWindowHandle_, slot.slotId, web.right(), top, web.bottom(),
                v.y, v.contentHeight, v.height > 1 ? v.height : web.h / zoom, (top - web.y) / zoom, v.scale,
                pullRefresh_.overscrollOffset() + elastic_.overscrollY(), dark, bool(slot.tab) && !slot.failure.error(),
                +[](void* owner, uint64_t id, double y) {
                    auto& app = *static_cast<SafariumApp*>(owner);
                    if (app.bar_.selected < 0 || app.bar_.selected >= int(app.webTabs_.size())) return;
                    auto& active = app.webTabs_[app.bar_.selected];
                    if (active.slotId != id || !active.tab || !std::isfinite(y)) return;
                    active.tab->scrollToY(float(y));
                });
        } else {
            SafariumRemoveWebScroller(this);
        }
    }
#endif
}

float SafariumApp::startPageVisualScrollY() const {
    return startScroll_.offset().y - elastic_.overscrollY();
}

void SafariumApp::startPageScroll(const InputEvent& ev) {
    // The Start Page supplies synchronous scroll metrics to the same edge
    // physics used by web content. The ScrollView owns the bounded position.
    if (!startScroll_.frame.contains({ev.x, ev.y}) && !elastic_.isElasticInteractionActive()) return;
    const auto now = gestureTime();
    if (elastic_.isAnimatingKeyboardScroll()) elastic_.resetImmediately();
    elastic_.reducedMotion = prefersReducedMotion();
    if (!ev.precise && ev.phase == ScrollPhase::Unspecified && (ev.dx || ev.dy) &&
        !elastic_.reducedMotion) {
        // The Start Page can exist before a web slot is allocated.
        // resetGestures clears this local animation on tab changes.
        if (!nativeWheel_.startPage) finishNativeWheel();
        nativeWheel_.startPage = true;
        nativeWheel_.x = int(ev.x); nativeWheel_.y = int(ev.y);
        nativeWheel_.glide.push(ev.dx, ev.dy, now);
        wakeDisplay();
        return;
    }
    elastic_.updateMetrics({.scrollY = startScroll_.offset().y,
                                .contentHeight = startScroll_.contentSize.y,
                                .viewportHeight = startScroll_.frame.h,
                                .synchronousPosition = true}, true, now);
    const auto result = elastic_.handle(ev, now);
    const float delta = result.consumed ? 0.f : result.residualDeltaY.value_or(ev.dy);
    if (delta != 0.f) startScroll_.scrollTo({0.f, startScroll_.offset().y - delta});
    scrollY_ = startScroll_.offset().y;
}

void SafariumApp::pageScroll(const InputEvent& ev, int x, int y, float detentsY) {
    auto& slot = webTabs_[bar_.selected];
    const bool failed = slot.failure.error().has_value();
    auto v = slot.viewport;
    if (failed) {
        v = {};
        v.height = v.contentHeight = webBounds().h;
    }
    const bool native = !failed && slot.tab->hasNativeChildView();
    const bool unzoomed = failed || slot.viewportScale <= 1.01f;
    const auto now = gestureTime();
    // A native Chromium compositor needs a phased pixel sequence to stretch
    // at an edge. Keep targeting and wheel cancellation inside Chromium.
    const bool animateWheel = (!ev.precise || native) &&
        ev.phase == ScrollPhase::Unspecified &&
        !webFullscreen_ && !pinch_.active() && unzoomed && !prefersReducedMotion();
    const bool sameStream = nativeWheel_.glide.active() ? !ev.precise : ev.precise && now < nativeWheel_.end;
    if (nativeWheel_.active() && (!animateWheel || !sameStream || nativeWheel_.startPage ||
        nativeWheel_.slot != slot.slotId || nativeWheel_.navigation != slot.navigationRevision))
        finishNativeWheel();
    const bool begins = ev.phase == ScrollPhase::MayBegin || ev.phase == ScrollPhase::Began;
    const bool ends = ev.phase == ScrollPhase::Ended || ev.phase == ScrollPhase::Cancelled || ev.phase == ScrollPhase::MomentumEnded;
    if (failed || begins || ev.phase == ScrollPhase::Unspecified) syncPageScroll(slot, false);
    if (begins) wheelRemainder_ = {};
    elastic_.reducedMotion = prefersReducedMotion();
    float dy = ev.dy;
#if defined(__APPLE__) || defined(_WIN32)
    const auto cancelTrackpadScroll = [&] {
        if (!failed && ev.precise) slot.tab->sendTrackpadScroll(x, y, 0, 0, ScrollPhase::Cancelled);
    };
#endif
    // While magnified, the visual viewport owns both pan axes. The layout
    // viewport can be at its edge while the image still has room to pan.
    if (!webFullscreen_ && !pinch_.active() && unzoomed) {
        const auto internal = [](std::string_view address) {
            return address.starts_with("chrome-extension:") || address.starts_with("safari-web-extension:") ||
                   address.starts_with("devtools:") || address.starts_with("safarium:");
        };
        const bool page = v.height > 1 && v.contentHeight > 0 && !internal(slot.url) &&
                          !internal(bar_.tabs[bar_.selected].address);
        PullRefreshMetrics edge;
        edge.reloadable = page;
        edge.scrollY = v.y;
        edge.canInnerScrollUp = v.innerUp;
        edge.atTop = v.y <= 1 && !v.innerUp && !elastic_.isOverscrolling();
        edge.viewportHeight = webBounds().h;
        edge.nativeElasticity = native;
        edge.reducedMotion = elastic_.reducedMotion;
#ifdef __APPLE__
        edge.smoothedWheel = ev.phase == ScrollPhase::Began && SafariumIsSmoothedWheel();
#endif
        auto sample = ev;
        const bool detent = !ev.precise && detentsY && ev.dy;
        if (detent) {
            sample.dx *= detentsY / ev.dy;
            sample.dy = detentsY;
        }
        const auto result = pullRefresh_.input(sample, edge, now);
        using Action = PullRefreshResult::Kind;
        if (result.kind != Action::passThrough) {
            finishNativeWheel();
            elastic_.resetImmediately();
            if (result.snapToTop && !failed) slot.tab->scrollToY(0);
            if (result.kind != Action::forwardResidual) {
#if defined(__APPLE__) || defined(_WIN32)
                if (result.kind != Action::consume) cancelTrackpadScroll();
#endif
                wakeDisplay();
                return;
            }
            dy = result.deltaY * (detent ? ev.dy / detentsY : 1.f);
        } else if (pullRefresh_.isScrollingDuringRefresh()) {
            y = std::max(0, y - int(std::lround(pullRefresh_.overscrollOffset())));
        } else if (animateWheel || native) {
            // Animated ticks reach the edge engine at presentation time.
            // The native compositor owns its own edge physics.
            if (ev.dx || dy) elastic_.interruptKeyboardScroll();
        } else if (v.height > 1 && v.contentHeight > 0) {
            // The shell owns the edge translation. Forward the bounded part
            // of the gesture to Chromium so the paint can reach the edge.
            const auto elastic = elastic_.handle(ev,now);
            if (elastic.consumed) {
#if defined(__APPLE__) || defined(_WIN32)
                cancelTrackpadScroll();
#endif
                return;
            }
            if (elastic.residualDeltaY) dy = *elastic.residualDeltaY;
        }
    }
    // Load completion can precede the new compositor's first hit-test data.
    // Keep the original phases together until the child can accept input.
    if (native && ev.precise && ev.phase != ScrollPhase::Unspecified) {
        if (refreshScroll_) deliverRefreshScroll(now);
        if (!refreshScroll_ && slot.refreshCover && slot.reloadHoldCommitted &&
            !slot.navigationReady && (ev.dx || dy)) {
            refreshScroll_ = RefreshScroll{slot.slotId, slot.navigationRevision, now + .16, {}};
            releaseNavigationCoverForInput(slot);
            wakeDisplay();
        }
        if (refreshScroll_) {
            if (ev.phase == ScrollPhase::Cancelled) refreshScroll_.reset();
            else refreshScroll_->packets.push_back({x, y, ev.dx, dy, ev.phase});
            return;
        }
    }
    if (!failed && slot.releaseReloadOnScroll && (ev.dx || dy)) releaseNavigationCoverForInput(slot);
    if (animateWheel && (ev.dx || dy)) {
        nativeWheel_.slot = slot.slotId;
        nativeWheel_.navigation = slot.navigationRevision;
        nativeWheel_.x = x; nativeWheel_.y = y;
        if (!ev.precise) {
            nativeWheel_.glide.push(ev.dx, dy, now);
            wakeDisplay();
        } else {
            nativeWheel_.end = now + .08;
            slot.tab->sendTrackpadScroll(x, y, ev.dx, dy,
                                          nativeWheel_.sent ? ScrollPhase::Changed : ScrollPhase::Began);
            nativeWheel_.sent = true;
        }
        return;
    }
    if (failed) return;
#if defined(__APPLE__) || defined(_WIN32)
    if (ev.precise && !webFullscreen_) {
        // Chromium selects its scroll target at gesture begin and latches it.
        // Once the inner chain is exhausted, restart delivery so the same
        // physical gesture can continue on the document.
        const bool pageCanScroll = dy > 0 ? v.y > .5f : v.y + v.height < v.contentHeight - .5f;
        const bool innerReachedEdge = dy > 0 ? trackpadInnerUp_ && !v.innerUp
                                           : trackpadInnerDown_ && !v.innerDown;
        if (!begins && dy && pageCanScroll && innerReachedEdge) cancelTrackpadScroll();
        trackpadInnerUp_ = v.innerUp;
        trackpadInnerDown_ = v.innerDown;
#ifdef _WIN32
        // Win32 wheel streams start with an empty synthetic Began. Let the
        // first real delta begin delivery so pages don't see an empty wheel.
        if (begins && ev.dx == 0 && dy == 0) return;
#endif
        slot.tab->sendTrackpadScroll(x, y, ev.dx, dy, ev.phase);
        return;
    }
#endif
    const float totalX = ev.dx + wheelRemainder_.x;
    const float totalY = dy + wheelRemainder_.y;
    const int dx = int(std::round(totalX)), deltaY = int(std::round(totalY));
    wheelRemainder_ = ends ? Vec2{} : Vec2{totalX-dx,totalY-deltaY};
    if (dx || deltaY) slot.tab->sendMouseWheel(x,y,dx,deltaY);
}

void SafariumApp::webGlide(int direction,bool repeat,float x,float y,bool line) {
    if (bar_.selected < 0 || bar_.selected >= int(webTabs_.size()) || activeTabIsStartPage() ||
        activeTabIsHistoryPage() || tabOverviewOpen_ || bar_.editing() || swipe_.isTrackingOrAnimating()) return;
    finishNativeWheel();
    glidePoint_ = x>=0 && x<=1 && y>=0 && y<=1 ? Vec2{x,y} : Vec2{.5f,.5f};
    elastic_.reducedMotion = prefersReducedMotion();
    syncPageScroll(webTabs_[bar_.selected],!elastic_.isElasticInteractionActive());
    elastic_.triggerSpaceScroll(direction,repeat,false,line,gestureTime());
    wakeDisplay();
}

bool SafariumApp::startKeyboardScroll(const InputEvent& ev) {
    const bool up = ev.keyCode == KeyCode::UpArrow, down = ev.keyCode == KeyCode::DownArrow;
    const bool mod = ev.cmd || ev.ctrl;
    if (ev.alt || (ev.shift && (mod || ev.ch != ' '))) return false;
    if (!mod && (ev.ch == ' ' || up || down)) {
        finishNativeWheel();
        elastic_.reducedMotion = prefersReducedMotion();
        elastic_.updateMetrics({.scrollY = scrollY_,
                                .contentHeight = startScroll_.contentSize.y,
                                .viewportHeight = startScroll_.frame.h,
                                .synchronousPosition = true}, true, gestureTime());
        elastic_.triggerSpaceScroll(up || ev.shift ? 1 : -1,elastic_.isAnimatingKeyboardScroll(),true,up || down,gestureTime());
        return true;
    }
    if ((mod && (up || down)) || (!mod && (ev.keyCode==KeyCode::Home || ev.keyCode==KeyCode::End))) {
        elastic_.resetImmediately();
        startScroll_.scrollTo({0,up || ev.keyCode==KeyCode::Home ? 0 : startScroll_.maxOffset().y});
        return true;
    }
    return false;
}

void SafariumApp::configureGestures() {
    pullRefresh_.onTriggerRefresh = [this] { return requestPageRefresh(gestureTime()); };
    elastic_.onSyntheticScroll = [this](float delta,ScrollPhase phase) {
        if (!keyboardScrollSlot_ && activeTabIsStartPage()) {
            if (delta) startScroll_.scrollTo({0,startScroll_.offset().y-delta});
            return;
        }
        // Deliver one precise sequence. The engine already eased each sample.
        // Start on the first nonzero frame and close it on the original tab.
        if (phase == ScrollPhase::Began) return;
        if (!keyboardScrollSlot_) {
            if (!delta || bar_.selected < 0 || bar_.selected >= int(webTabs_.size())) return;
            keyboardScrollSlot_ = webTabs_[bar_.selected].slotId;
            phase = ScrollPhase::Began;
        }
        const int index = findTabIndexBySlotId(keyboardScrollSlot_);
        if (phase == ScrollPhase::Ended) keyboardScrollSlot_ = 0;
        if (index < 0 || !webTabs_[index].tab) return;
        const auto bounds = webBounds();
        webTabs_[index].tab->sendTrackpadScroll(int(bounds.w * glidePoint_.x), int(bounds.h * glidePoint_.y),
                                               0, delta, phase);
    };
    swipe_.canGoBack = [this] {
        if (bar_.selected < 0 || bar_.selected >= int(webTabs_.size())) return false;
        const auto& slot = webTabs_[bar_.selected];
        if (!bar_.canGoBack && !canSwipeBackToClose(slot)) return false;
        const bool native = activeTabIsStartPage() || activeTabIsHistoryPage();
        if (!native) {
            if (slot.viewport.hasInnerMetrics && slot.viewport.left) return false;
            if (slot.maxScrollX >= 0 && slot.scrollX > .5f) return false;
        }
        return true;
    };
    swipe_.canGoForward = [this] {
        if (bar_.selected < 0 || bar_.selected >= int(webTabs_.size())) return false;
        if (!bar_.canGoForward) return false;
        const auto& slot = webTabs_[bar_.selected];
        const bool native = activeTabIsStartPage() || activeTabIsHistoryPage();
        if (!native) {
            if (slot.viewport.hasInnerMetrics && slot.viewport.right) return false;
            if (slot.maxScrollX >= 0 && slot.scrollX < slot.maxScrollX - .5f) return false;
        }
        return true;
    };
    swipe_.canScrollHorizontally = [this](SwipeDirection direction) {
        if (activeTabIsStartPage() || activeTabIsHistoryPage()) return false;
        const auto& slot = webTabs_[bar_.selected];
        if (slot.viewportScale > 1.01f) return true;
        if (slot.viewport.hasInnerMetrics)
            return direction == SwipeDirection::back ? slot.viewport.left : slot.viewport.right;
        if (slot.maxScrollX >= 0)
            return direction == SwipeDirection::back ? slot.scrollX > .5f : slot.scrollX < slot.maxScrollX - .5f;
        return false;
    };
    swipe_.onBeginSwipe = [this](SwipeDirection direction) {
        if (bar_.selected < 0 || bar_.selected >= int(webTabs_.size())) return;
        auto& slot = webTabs_[bar_.selected];
#if defined(__APPLE__) || defined(_WIN32)
        // End the precise wheel sequence sent before horizontal intent was known.
        if (slot.tab) slot.tab->sendTrackpadScroll(0, 0, 0, 0, ScrollPhase::Cancelled);
#endif
#ifdef __APPLE__
        // Chromium can finish a rubber-band return without changing scrollY.
        // Even a newer background frame may be an in-flight shot of the stretch.
        // Only this gesture's capture can replace the live outgoing page.
        if (slot.tab && slot.tab->hasNativeChildView() && !activeTabIsStartPage() && !activeTabIsHistoryPage()) {
            swipeSourceCapture_ = std::make_shared<Image>();
            slot.tab->captureLiveFrameFast([pending = std::weak_ptr(swipeSourceCapture_)](auto surface, int w, int h) {
                if (auto image = pending.lock(); image && surface)
                    *image = Image::fromNativeSurface(w, h, std::move(surface));
            });
        }
#endif
        if (direction == SwipeDirection::back && !bar_.canGoBack && canSwipeBackToClose(slot)) {
            const int destIdx = swipeBackCloseDestinationTab(bar_.selected);
            swipeDestination_ = {};
            if (destIdx >= 0 && destIdx < int(webTabs_.size()) && destIdx < int(bar_.tabs.size())) {
                const auto& dest = webTabs_[destIdx];
                const auto& destAddr = bar_.tabs[destIdx].address;
                swipeDestination_ = {dest.slotId, dest.entryId, {}, {}, dest.pageBackground};
                if (destAddr.empty()) {
                    swipeDestination_.native = NativePreview::start;
                } else if (destAddr == "safarium://history") {
                    swipeDestination_.native = NativePreview::history;
                } else {
                    for (const auto& s : snapshots_) {
                        if (s.slot == dest.slotId && s.entry == dest.entryId && s.image) {
                            swipeDestination_ = s;
                            break;
                        }
                    }
                    if (!swipeDestination_.image) swipeDestination_.image = returnPreview(destIdx);
                    if (!swipeDestination_.image) swipeDestination_.image = dest.frame ? dest.frame : dest.thumbnail;
                }
            }
            return;
        }
        int entry = direction == SwipeDirection::back ? slot.backEntryId : slot.forwardEntryId;
        swipeDestination_ = {slot.slotId, entry, {}, {}, slot.pageBackground};
        const bool forward = direction == SwipeDirection::forward;
        if (!activeTabIsStartPage() && !activeTabIsHistoryPage() &&
            (forward ? slot.canGoForward : slot.canGoBack)) {
            for (const auto& s : snapshots_) {
                if (s.slot != slot.slotId || s.entry != entry) continue;
                swipeDestination_ = s;
                if (!s.image) swipeDestination_.image = historyImage(s);
                break;
            }
            // A few Retina pages can exhaust the full-size snapshot budget.
            if (!swipeDestination_.image && !privateMode_ && entry > 0 && entry <= int(slot.navigationEntries.size())) {
                swipeDestination_.url = slot.navigationEntries[entry - 1].url;
                swipeDestination_.image = activeThumbnailCache().get(swipeDestination_.url);
            }
        } else if (bar_.selected < int(histories_.size())) {
            // Shell pages and restored entries live outside Chromium's active list.
            const auto& history = histories_[bar_.selected];
            const int next = history.cursor + (forward ? 1 : -1);
            swipeDestination_.entry = 0;
            if (next >= 0 && next < int(history.stack.size())) {
                const auto& url = history.stack[next];
                if (url.empty()) swipeDestination_.native = NativePreview::start;
                else if (url == "safarium://history") swipeDestination_.native = NativePreview::history;
                else if (url == slot.url) swipeDestination_.image = slot.frame;
                else if (!privateMode_) swipeDestination_.image = activeThumbnailCache().get(url);
            } else {
                const auto& restored = forward ? history.restoredForward : history.restoredBack;
                if (restored.empty()) return;
                const std::string url = restored.back() == "safarium://start" ? std::string() : restored.back();
                if (url.empty()) swipeDestination_.native = NativePreview::start;
                else if (url == "safarium://history") swipeDestination_.native = NativePreview::history;
                else {
                    // A URL thumbnail can be from another tab, fragment, or
                    // even the page we are leaving. Use this visit's own frame.
                    swipeDestination_.url = url;
                    const auto& keys = forward ? history.previews.forward : history.previews.back;
                    if (keys.size() != restored.size() || keys.back().empty()) return;
                    for (const auto& s : snapshots_) {
                        if (s.slot != slot.slotId || s.url != url || s.previewKey != keys.back()) continue;
                        swipeDestination_.image = historyImage(s);
                        swipeDestination_.background = s.background;
                        swipeDestination_.size = s.size;
                        break;
                    }
                    if (!swipeDestination_.image && !privateMode_) {
                        auto image = activeThumbnailCache().historyPreview(keys.back(), url);
                        if (fitsHistoryPane(image)) swipeDestination_.image = std::move(image);
                    }
                }
            }
        }
    };
    swipe_.onCommitNavigation = [this](SwipeDirection direction) {
        if (direction == SwipeDirection::back && bar_.selected >= 0 && bar_.selected < int(webTabs_.size()) &&
            !bar_.canGoBack && canSwipeBackToClose(webTabs_[bar_.selected])) {
            closeTab(bar_.selected);
            swipe_.finishTransitionRevealIfNeeded();
            return;
        }
        const bool cached = (swipeDestination_.entry && swipeDestination_.image) ||
                            (!swipeDestination_.entry && !swipeDestination_.url.empty());
        swipeSourceEntry_ = cached && bar_.selected >= 0 && bar_.selected < int(webTabs_.size())
            ? webTabs_[bar_.selected].entryId : 0;
        swipeNextCapture_ = time_ + .06f;
        if (swipeSourceEntry_) swipe_.waitForPageUpdate();
        stepHistory(direction == SwipeDirection::forward, true);
        if (!cached || activeTabIsStartPage() || activeTabIsHistoryPage())
            swipe_.finishTransitionRevealIfNeeded();
    };
}

void SafariumApp::resetGestures(bool preserveRefresh) {
    refreshScroll_.reset();
    startScroll_.input(InputEvent::signal(InputEvent::Cancel));
    dust_.clearAll();
    if (preserveRefresh) pullRefresh_.cancelInteraction(gestureTime());
    else {
        refreshRequest_.reset();
        pullRefresh_.resetImmediately();
    }
    elastic_.resetImmediately();
    wheelRemainder_ = {};
    nativeWheel_ = {};
#if defined(__APPLE__) || defined(_WIN32)
    trackpadInnerUp_ = trackpadInnerDown_ = false;
#endif
    swipe_.cancelImmediately();
    swipeSourceCapture_.reset();
    deferredScroll_.reset();
    swipeDestination_ = {};
    pinch_.reset();
    for (auto& slot : webTabs_) {
        if (!slot.tab) continue;
        slot.tab->sendTrackpadScroll(0, 0, 0, 0, ScrollPhase::Cancelled);
        slot.tab->sendPinch(WebPinchPhase::End, 0, 0);
    }
    overshoot_.snap(1);
    if (!overviewAnimating_) pinchCard_ = -1;
    if (interactiveOverview_) {
        interactiveOverview_ = false;
        setTabOverviewOpen(tabOverviewOpen_,true);
    }
}

bool SafariumApp::pageSwipe(const InputEvent& ev) {
    if (ev.phase == ScrollPhase::MayBegin || ev.phase == ScrollPhase::Began)
        deferredScroll_.reset();
    if ((!ev.precise && !isShiftWheel(ev)) || bar_.selected < 0 || bar_.selected >= int(webTabs_.size())) return false;
    auto pane = webBounds();
    if (!deferredScroll_ && !swipe_.isTrackingOrAnimating() && !swipe_.visuals() && !pane.contains({ev.x,ev.y})) return false;
    swipe_.setStageWidth(pane.w);
    auto& slot = webTabs_[bar_.selected];
    // LinearMouse can convert Shift + wheel to phased horizontal input
    // without the Shift flag. Precision alone also matches trackpads.
    bool smoothedWheel = false;
#ifdef __APPLE__
    smoothedWheel = ev.type == InputEvent::Scroll && ev.precise && SafariumIsSmoothedWheel();
#endif
    if (swipe_.input(ev, gestureTime(), smoothedWheel)) {
        if (isShiftWheel(ev) || smoothedWheel) finishNativeWheel();
        deferredScroll_.reset();
        wakeDisplay();
        return true;
    }
    if (ev.phase == ScrollPhase::Began || ev.phase == ScrollPhase::Ended || ev.phase == ScrollPhase::MomentumEnded)
        updatePageMetrics(slot);
    // At a page edge even a tiny first delta can start pull-to-refresh or
    // rubber banding. Keep the opening motion until the axis is known.
    if (ev.type == InputEvent::Scroll && !ev.inferredWheelPhase && !activeTabIsHistoryPage() &&
        (ev.phase == ScrollPhase::Began || (deferredScroll_ && ev.phase == ScrollPhase::Changed)) &&
        swipe_.awaitingDirection()) {
        if (!deferredScroll_) deferredScroll_ = ev;
        else {
            deferredScroll_->dx += ev.dx;
            deferredScroll_->dy += ev.dy;
        }
        return true;
    }
    if (deferredScroll_) {
        auto opening = std::move(*deferredScroll_);
        deferredScroll_.reset();
        if (ev.phase != ScrollPhase::Cancelled) {
            if (activeTabIsStartPage()) startPageScroll(opening);
            else if (slot.tab) pageScroll(opening, int(std::round(opening.x - pane.x)), int(std::round(opening.y - pane.y)));
        }
    }
    return false;
}

bool SafariumApp::drawSwipe(const ElementContext& ctx, DrawList& out, Rect pane, const WebTabSlot& slot) {
    auto v = swipe_.visuals();
    if (!v) return false;
    // Native child views and Metal previews must share a device-pixel edge.
    // Off-screen pages move together in a single draw list.
    if (slot.tab && slot.tab->hasNativeChildView()) {
        const float scale = slot.lastResizeScale > 0 ? slot.lastResizeScale : webDeviceScale();
        v->currentX = std::round(v->currentX * scale) / scale;
        v->destinationX = std::round(v->destinationX * scale) / scale;
        v->shadowX = v->destinationAboveCurrent ? v->destinationX : v->currentX;
    }

    auto clipRect = [&](Rect r) -> Rect {
        const float x0 = std::max(r.x, pane.x), y0 = std::max(r.y, pane.y);
        const float x1 = std::min(r.x + r.w, pane.x + pane.w), y1 = std::min(r.y + r.h, pane.y + pane.h);
        return {x0, y0, std::max(0.f, x1 - x0), std::max(0.f, y1 - y0)};
    };
    auto drawRectBackdrop = [&](Rect r, Vec4 color) {
        if (color.w <= .001f) return;
        Rect cr = clipRect(r);
        if (cr.w <= .5f || cr.h <= .5f) return;
        out.backdropRects.push_back(makeRectCmd(ctx, cr, 0.f, color));
    };
    auto drawImageBackdrop = [&](const Image& image, Rect r, Rect clip, float opacity) {
        if (!image || opacity <= .001f) return;
        Rect cr = clipRect(clip);
        if (cr.w <= .5f || cr.h <= .5f) return;
        ImageStyle style;
        style.layer = ImageLayer::Backdrop;
        style.clipRect = {cr.x, cr.y, cr.w, cr.h};
        style.scale = ImageScale::Stretch;
        style.opacity = opacity;
        out.drawImage(image, r, style);
    };
    auto ensureShadowImage = [&]() {
        if (swipeShadowImage_) return;
        constexpr int w = 24;
        uint8_t px[w * 4];
        for (int i = 0; i < w; ++i) {
            const float u = float(i) / float(w - 1);
            // Exact SwipeEdgeShadowView stops: 0.0 -> 0.0, 0.55 -> 0.06, 1.0 -> 0.18
            const float a = u <= .55f
                ? (u / .55f) * .06f
                : .06f + ((u - .55f) / .45f) * .12f;
            px[i * 4 + 0] = 0;
            px[i * 4 + 1] = 0;
            px[i * 4 + 2] = 0;
            px[i * 4 + 3] = uint8_t(std::clamp(std::lround(a * 255.f), 0l, 255l));
        }
        swipeShadowImage_ = Image::fromPixels(w, 1, px, PixelFormat::PremultipliedRGBA8);
    };

    const Vec4 fallbackBg = swipeDestination_.background.w > 0
        ? swipeDestination_.background
        : (slot.pageBackground.w > 0 ? slot.pageBackground : Vec4::rgba(.94f, .94f, .95f, 1.f));
    const Vec4 currentBg = slot.pageBackground.w > 0
        ? slot.pageBackground
        : Vec4::hex(ctx.darkMode ? 0x161618 : 0xffffff);

    auto shadeUnderneath = [&](Rect visible) {
        out.uiMainRects.push_back(makeRectCmd(ctx,visible,0,Vec4::rgba(0,0,0,v->veilOpacity)));
        ensureShadowImage();
        ImageStyle style;
        style.layer = ImageLayer::Main;
        style.clipRect = {visible.x,visible.y,visible.w,visible.h};
        style.opacity = v->shadowOpacity;
        style.scale = ImageScale::Stretch;
        const float w = SwipeNavigationController::edgeShadowWidth;
        out.drawImage(swipeShadowImage_,{visible.right()-w,visible.y,w,visible.h},style);
    };
    // Native previews contain labels and controls on the main layer.
    // Clip them to their visible side of the moving edge.
    auto drawNative = [&](NativePreview kind, float offset, bool underneath) {
        if (!rendererRef_) return;
        auto body = overviewPageRect();
        body.x += offset;
        auto visible = clipRect(body);
        if (underneath) visible.w = std::min(visible.w, pane.x + v->shadowX - visible.x);
        if (visible.w <= 0 || visible.h <= 0) return;
        DrawList page;
        drawNativePreview(kind,ctx,page,*rendererRef_);
        const Vec4 clip{visible.x,visible.y,visible.w,visible.h};
        appendPage(out,page,body,clip,1.f);
        if (underneath) shadeUnderneath(visible);
    };
    auto drawDestination = [&]() {
        if (swipeDestination_.native != NativePreview::none)
            return drawNative(swipeDestination_.native,v->destinationX,!v->destinationAboveCurrent);
        const Rect destBox{pane.x + v->destinationX, pane.y, pane.w, pane.h};
        if (swipeDestination_.image) {
            if (!v->committed) drawRectBackdrop(destBox, fallbackBg);
            // Match SwipeSnapshotLayerView. Preserve the snapshot's natural
            // aspect ratio so a window resize never squishes the preview.
            Rect imageBox = destBox;
            const float imgW = float(swipeDestination_.image.width());
            const float imgH = float(swipeDestination_.image.height());
            const auto size = swipeDestination_.size;
            if (size.x >= 32 && size.y >= 32 &&
                (std::abs(size.x - pane.w) > 2 || std::abs(size.y - pane.h) > 2)) {
                imageBox.w = size.x;
                imageBox.h = size.y;
            } else if (imgW > 1.f && imgH > 1.f) {
                const float imgAspect = imgW / imgH;
                const float boxAspect = destBox.w / std::max(1.f, destBox.h);
                if (std::abs(imgAspect - boxAspect) > 0.03f) {
                    imageBox.w = destBox.h * imgAspect;
                    imageBox.h = destBox.h;
                }
            }
            drawImageBackdrop(swipeDestination_.image, imageBox, destBox, v->opacity);
        } else
            drawRectBackdrop(destBox, {fallbackBg.x, fallbackBg.y, fallbackBg.z, fallbackBg.w * v->opacity});
    };
    auto drawCurrent = [&]() {
        if (activeTabIsStartPage() || activeTabIsHistoryPage())
            return drawNative(activeTabIsStartPage() ? NativePreview::start : NativePreview::history,
                              v->currentX,v->destinationAboveCurrent);
        const Rect curBox{pane.x + v->currentX, pane.y, pane.w, pane.h};
#ifdef __APPLE__
        // Until the capture arrives, translate the live child horizontally.
        // The image is cropped below the toolbar, but the child includes the
        // top inset. Keep its layout and vertical origin as in drawWebView.
        if (swipeSourceCapture_ && slot.tab && tabWindowHandle_ &&
            (!*swipeSourceCapture_ || prevHadUnderlayPunchout_)) {
            auto visible = clipRect(curBox);
            if (v->destinationAboveCurrent)
                visible.w = std::min(visible.w, pane.x + v->shadowX - visible.x);
            const float inset = float(slot.tab->nativeTopContentInset());
            // Restore the child behind the first opaque Metal frame so a
            // cancelled swipe can reveal it at its original position.
            const bool live = !*swipeSourceCapture_;
            const Rect layout{live ? curBox.x : pane.x, pane.y - inset,
                              slot.lastResizeW > 0 ? float(slot.lastResizeW) : pane.w,
                              (slot.lastResizeH > 0 ? float(slot.lastResizeH) : pane.h) + inset};
            const bool synced = slot.tab->syncNativeChildView(tabWindowHandle_, pane, layout, true, currentBg);
            if (live && synced && visible.w > .5f) {
                out.underlayPunchoutRect = visible;
                if (v->destinationAboveCurrent) shadeUnderneath(visible);
                return;
            }
        }
#endif
        drawRectBackdrop(curBox, currentBg);
        const auto& source = swipeSourceCapture_ && *swipeSourceCapture_
            ? *swipeSourceCapture_ : slot.frame;
        drawImageBackdrop(source, curBox, curBox, 1.f);
        if (v->destinationAboveCurrent) {
            auto visible = clipRect(curBox);
            visible.w = std::min(visible.w, pane.x + v->shadowX - visible.x);
            if (visible.w > .5f) shadeUnderneath(visible);
        }
    };
    auto drawVeil = [&](Rect overRect) {
        if (v->veilOpacity > .001f)
            drawRectBackdrop(overRect, Vec4::rgba(0.f, 0.f, 0.f, v->veilOpacity));
    };
    auto drawShadow = [&]() {
        if (v->committed || v->shadowOpacity <= .001f) return;
        ensureShadowImage();
        const float sw = SwipeNavigationController::edgeShadowWidth;
        const Rect sr{pane.x + v->shadowX - sw, pane.y, sw, pane.h};
        drawImageBackdrop(swipeShadowImage_, sr, pane, v->shadowOpacity);
    };

    if (v->committed) {
        if (v->opacity < .999f) drawCurrent();
        drawDestination();
        return true;
    }

    if (!v->destinationAboveCurrent) {
        // .back: underlay destination -> dimming veil -> edge shadow -> sliding current page
        drawDestination();
        drawVeil({pane.x, pane.y, std::max(0.f, v->currentX), pane.h});
        drawShadow();
        drawCurrent();
    } else {
        // .forward: parallax current page -> dimming veil -> edge shadow -> incoming destination
        drawCurrent();
        drawVeil(pane);
        drawShadow();
        drawDestination();
    }
    return true;
}

void SafariumApp::pageMagnify(const InputEvent& event) {
    finishNativeWheel();
    if (bar_.selected < 0 || bar_.selected >= int(webTabs_.size())) return;
    auto& slot = webTabs_[bar_.selected];
    PagePinchContext ctx{};
    auto cb = contentBounds();
    const auto pane = webBounds();
    const bool startsPinch = event.type == InputEvent::Magnify &&
        (event.phase == ScrollPhase::MayBegin || event.phase == ScrollPhase::Began);
    const bool contactsStarting = event.type == InputEvent::GestureContacts && event.contactCount >= 2 && !pinch_.active();
    if (slot.tab && (startsPinch || contactsStarting) && pane.contains({event.x,event.y})) {
        const float zoom = std::max(.25f,zoomPercent_*.01f);
        slot.tab->probeScrollState(int(std::round((event.x-pane.x)/zoom)),
                                  int(std::round((event.y-pane.y)/zoom)));
    }
    if (!tabOverviewOpen_ && !overviewAnimating_ &&
        (event.phase == ScrollPhase::Began || event.phase == ScrollPhase::MayBegin)) {
        overviewSearchEdit_.setText("");
        overviewScrollY_ = 0;
    }
    ctx.mainPane = cb;
    if (slot.tab && event.type == InputEvent::Magnify &&
        (event.phase == ScrollPhase::Began || event.phase == ScrollPhase::MayBegin) && !slot.viewport.hasInnerMetrics)
        updatePageMetrics(slot);
    // Overview geometry is consumed only when the gesture chooses an
    // overview transition. Native page pinch ticks do not lay out the grid.
    if (!pinch_.active() || pinch_.mode() == PagePinchMode::Undecided ||
        event.phase == ScrollPhase::Began || event.phase == ScrollPhase::MayBegin) {
        auto visible = overviewVisibleTabs();
        if (visible.empty() && tabOverviewOpen_ && event.type == InputEvent::Magnify && event.magnification > 0) {
            overviewSearchEdit_.setText("");
            overviewScrollY_ = 0;
            visible = overviewVisibleTabs();
        }
        auto grid = computeOverviewGrid(cb);
        ctx.fullPage = overviewPageRect();
        ctx.cardIndex = pinchCard_ < 0 ? bar_.selected : pinchCard_;
        if (tabOverviewOpen_ && pinchCard_ < 0) {
            const auto hit = hitOverviewCardAt({event.x,event.y}, visible, grid);
            if (hit.index >= 0) ctx.cardIndex = hit.index;
        }
        auto card = std::find(visible.begin(), visible.end(), ctx.cardIndex);
        if (card == visible.end() && !visible.empty()) {
            card = visible.begin();
            ctx.cardIndex = *card;
        }
        ctx.card = card == visible.end() ? grid.cardRect(0)
            : overviewVisualCardRect(int(card - visible.begin()), *card, grid);
        ctx.card.y += Metrics::kOverviewCardHeaderH;
        ctx.card.h -= Metrics::kOverviewCardHeaderH;
    }
    ctx.currentZoomRect = overviewZoomRect_;
    ctx.overviewPresented = tabOverviewOpen_ || overviewAnimating_;
    ctx.overviewOpenTarget = tabOverviewOpen_;
    ctx.overviewTransitioning = overviewAnimating_;
    ctx.nativeInternalPage = activeTabIsStartPage() || activeTabIsHistoryPage();
    ctx.pageScale = slot.viewportScale;
    ctx.pageConsumesPinchZoom = slot.viewport.consumesPinch;
    // Only compositor zoom has a predictable scale for each input event.
    ctx.nativePinchRouting = !ctx.pageConsumesPinchZoom;
    const bool wasOvershoot = pinch_.mode() == PagePinchMode::PageOvershoot;
    ctx.currentOvershootScale = overshoot_.value;
    auto result = pinch_.handle(event,ctx,gestureTime());
    const bool fromOvershoot = wasOvershoot && pinch_.mode() == PagePinchMode::ChromiumZoom;
    if (result.handled && slot.tab && !ctx.nativeInternalPage) {
        const float x = event.x - pane.x, y = event.y - pane.y;
        const bool ended = event.phase == ScrollPhase::Ended || event.phase == ScrollPhase::Cancelled;
        if (result.forwardToPage) {
            const bool overlay = slot.viewport.viewportOverlay || slot.domFixedOverlay;
            if (event.phase == ScrollPhase::Began && ctx.nativePinchRouting && slot.frame &&
                !overlay && !slot.readerMode && !webFullscreen_) {
                ToolbarGlassBacking::FrameParams bp;
                bp.slotId = slot.slotId;
                bp.navRevision = slot.navigationRevision;
                bp.zoomPercent = zoomPercent_;
                bp.webR = webBounds();
                bp.pixelScale = slot.lastResizeScale > 0 ? slot.lastResizeScale : webDeviceScale();
                bp.overshootScale = std::min(1.f, overshoot_.value);
                bp.underToolbar = true;
                bp.pinching = true;
                bp.viewport = slot.viewport;
#ifdef __APPLE__
                // A second gesture may arrive before the previous capture is decoded.
                if (slot.tab->hasNativeChildView() && slot.frame.hasNativeSurface()) {
                    const auto captured = macCaptureViewport(*slot.frame.nativeSurface());
                    if (captured.scale > 0) {
                        bp.viewport.x = captured.x;
                        bp.viewport.y = captured.y;
                        bp.viewport.scale = captured.scale;
                    }
                }
#endif
                toolbarGlassBacking_.beginPinch(slot.frame, bp);
            }
            // Lightbox overlays, images, and overshoot-to-zoom reversals can zoom directly
            // on the compositor without stalling ~250ms for the page's main-thread wheel ACK.
            const bool direct = overlay || slot.viewport.pinchOnImage || fromOvershoot;
            const auto route = ctx.pageConsumesPinchZoom ? WebPinchRoute::PageHandled :
                direct ? WebPinchRoute::Direct : WebPinchRoute::WheelFirst;
            if (event.phase == ScrollPhase::Began)
                slot.tab->sendPinch(WebPinchPhase::Begin, x, y, 1.f, route);
            if (!ended && event.phase != ScrollPhase::MayBegin && result.forwardMagnification != 0) {
                releaseNavigationCoverForInput(slot);
                slot.tab->sendPinch(WebPinchPhase::Update, x, y,
                                    std::clamp(1.f + result.forwardMagnification, .5f, 2.f), route);
            }
        }
        if (ended && !pinch_.active())
            slot.tab->sendPinch(WebPinchPhase::End, x, y);
        // The compositor already received the crossing delta. Issuing a
        // second scale change while its end event is in flight can race it.
        if (result.resetPageScaleOnRelease && !ctx.nativePinchRouting) slot.tab->setPageScale(1);
        if (result.refreshPageScale && !slot.viewport.hasInnerMetrics) updatePageMetrics(slot);
        if (result.overshootScale) {
            overshootAnchor_ = result.overshootAnchor;
            overshoot_.snap(*result.overshootScale);
            wakeDisplay();
        }
        if (result.overshootReleaseVelocity) {
            overshoot_.release(*result.overshootReleaseVelocity);
            wakeDisplay();
        }
    }
    if (!result.overview) return;
    const auto& update = *result.overview;
    if (update.stage == OverviewPinchUpdate::Stage::Finish) {
        interactiveOverview_ = false;
        // A reversal can begin in the opening direction while the chosen
        // background card is still expanding. Commit the card on screen.
        if (!update.keepOpen && update.cardIndex != bar_.selected)
            closeOverviewSelecting(update.cardIndex,update.velocity);
        else {
            overviewSelectionSlot_ = 0;
            startOverviewTransition(update.keepOpen,false,update.velocity);
        }
        return;
    }
    if (!interactiveOverview_) {
        if (!overviewAnimating_) overviewSelectionSlot_ = 0;
        dismissPopovers();
        bar_.overviewActive = true;
        pinchCard_ = update.cardIndex;
        overviewAnchorDoc_ = ctx.card;
        overviewFullK_ = ctx.fullPage.w / std::max(1.f,ctx.card.w);
        if (update.opening) {
            if (!overviewAnimating_ && !tabOverviewOpen_) clearOverviewReturnCache();
            tabOverviewOpen_ = true;
            ensureOverviewThumbnailsReady();
        } else if (pinchCard_ >= 0 && pinchCard_ < int(bar_.tabs.size()) && !bar_.tabs[pinchCard_].address.empty() &&
                   !bar_.tabs[pinchCard_].address.starts_with("safarium://")) {
            overviewReturnSnapshotSlotId_ = 0;
            ensureWebTabFor(pinchCard_,bar_.tabs[pinchCard_].address);
            requestOverviewReturnSnapshotIfNeeded(pinchCard_);
        }
    }

    interactiveOverview_ = overviewAnimating_ = true;
    overviewZoomRect_ = update.frame;
    overviewCardProgress_ = update.backdrop;
    overviewKCur_ = update.frame.w / std::max(1.f,overviewAnchorDoc_.w);
}
} // namespace safarium
