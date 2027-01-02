#pragma once
#include "safarium_app.hpp"
#include "tab_drop_window.hpp"
#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <thread>

#ifdef __APPLE__
#include <CoreFoundation/CFRunLoop.h>
#elif defined(_WIN32)
#include <windows.h>
#endif

namespace safarium {

enum class PageTool { PictureInPicture, Translate };

inline std::string testPageURL(const std::filesystem::path& file) {
#ifdef _WIN32
    return "file:///" + file.generic_string();
#else
    return "file://" + file.string();
#endif
}

inline void pumpTestPage() {
#ifdef __APPLE__
    CFRunLoopRunInMode(kCFRunLoopDefaultMode, .008, false);
#else
#ifdef _WIN32
    MSG message;
    while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
        TranslateMessage(&message);
        DispatchMessageW(&message);
    }
#endif
    std::this_thread::sleep_for(std::chrono::milliseconds(8));
#endif
}

inline int exercisePageTool(SafariumApp& app, const std::filesystem::path& page, PageTool tool) {
    auto title = [&]() -> const std::string& { return app.toolbar().tabs.at(app.toolbar().selected).title; };
    auto waitFor = [&](auto ready) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
        while (std::chrono::steady_clock::now() < deadline) {
            app.tick(1.f / 120.f);
            pumpTestPage();
            if (ready()) return true;
        }
        return false;
    };
    auto fail = [&](const char* reason) {
        std::cerr << reason << " (page title: " << title() << ")\n";
        return 1;
    };
    app.setViewport(1200, 800);
    const auto url = testPageURL(page);
    if (tool == PageTool::PictureInPicture) {
        std::ofstream(page) << R"HTML(<!doctype html><title>Loading</title>
            <video id="player" muted autoplay playsinline width="480" height="270"></video>
            <script>
                const canvas = document.createElement('canvas'), ctx = canvas.getContext('2d');
                canvas.width = 480; canvas.height = 270;
                setInterval(() => {
                    ctx.fillStyle = '#225577'; ctx.fillRect(0,0,480,270);
                    ctx.fillStyle = 'white'; ctx.fillRect(performance.now()/5 % 480,60,20,150);
                }, 33);
                player.addEventListener('playing', () => document.title = 'Playing', {once:true});
                player.addEventListener('enterpictureinpicture', () => document.title = 'Detached');
                player.addEventListener('leavepictureinpicture', () => document.title = 'Returned');
                player.srcObject = canvas.captureStream(30);
            </script>)HTML";
        app.navigateActiveTab(url);
        if (!waitFor([&] { return title() == "Playing" && app.activeTabHasPlayableVideo(); }))
            return fail("Local Picture in Picture video did not play");
        auto pumpMs = [&](int ms) {
            const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
            while (std::chrono::steady_clock::now() < end) pumpTestPage();
        };
        const char* captureDirEnv = std::getenv("SAFARIUM_PIP_CAPTURE_DIR");
        const std::filesystem::path captureDir = captureDirEnv && *captureDirEnv ? captureDirEnv : "";
        if (!captureDir.empty()) std::filesystem::create_directories(captureDir);

        auto noNativePipWindow = [&]() {
            return findTabWindowByTitle("Picture in Picture") == 0;
        };

        app.toolbar().onPageItem(15);
        if (!waitFor([&] { return app.isPictureInPictureActive() && title() == "Detached"; }))
            return fail("Picture in Picture did not open");
        if (!noNativePipWindow())
            return fail("Native Chromium Picture in Picture window opened");
        app.toolbar().onPageItem(15);
        if (!waitFor([&] { return !app.isPictureInPictureActive() && title() == "Returned"; }))
            return fail("Picture in Picture did not return to the tab");
        app.executeActiveTabJs(R"JS(document.title = !player.paused && !document.pictureInPictureElement &&
            !document.querySelector('[data-sx-pip-hidden],[data-sx-pip-placeholder]') ? 'Inline' : 'Not restored')JS");
        if (!waitFor([&] { return title() == "Inline"; }))
            return fail("Video did not resume inline");

        // Player-initiated requestPictureInPicture() with Blink's native PiP disabled
        app.executeActiveTabJs(R"JS((() => {
            const ok = document.pictureInPictureEnabled === true &&
                typeof window.PictureInPictureWindow === 'function' &&
                typeof window.PictureInPictureEvent === 'function' &&
                ('disablePictureInPicture' in player) &&
                ('autoPictureInPicture' in player);
            if (!ok) { document.title = 'MissingApi'; return; }
            player.requestPictureInPicture()
                .then(win => {
                    document.title = (win && typeof win.width === 'number') ? 'PlayerDetached' : 'BadPipWin';
                })
                .catch(() => { document.title = 'PlayerRejected'; });
        })())JS");
        if (!waitFor([&] { return app.isPictureInPictureActive() && title() == "PlayerDetached"; }))
            return fail("Player requestPictureInPicture did not open custom PiP");
        if (!noNativePipWindow())
            return fail("Native Chromium PiP window opened for player requestPictureInPicture");
        if (!captureDir.empty()) {
            pumpMs(400);
            if (!app.capturePictureInPictureToPNG((captureDir / "player_main_pip.png").string()))
                return fail("Failed to capture player_main_pip.png");
        }
        app.executeActiveTabJs(R"JS(document.exitPictureInPicture()
            .then(() => { document.title = 'PlayerExited'; })
            .catch(() => { document.title = 'ExitRejected'; });)JS");
        if (!waitFor([&] { return !app.isPictureInPictureActive() && title() == "PlayerExited"; }))
            return fail("document.exitPictureInPicture did not close custom PiP");

        // Isolated-world bridge event routing into custom PiP
        app.executeActiveTabJs(R"JS(player.dispatchEvent(new CustomEvent('__sx_pip_request', { bubbles: true, composed: true }));)JS");
        if (!waitFor([&] { return app.isPictureInPictureActive(); }))
            return fail("Isolated-world __sx_pip_request bridge did not open custom PiP");
        if (!noNativePipWindow())
            return fail("Native Chromium PiP window opened for isolated-world bridge");
        app.executeActiveTabJs(R"JS(document.dispatchEvent(new CustomEvent('__sx_pip_exit'));)JS");
        if (!waitFor([&] { return !app.isPictureInPictureActive(); }))
            return fail("Isolated-world __sx_pip_exit bridge did not close custom PiP");

        // Subframe <video controls> gets Liquid Glass HUD and routes requestPictureInPicture() to custom PiP
        app.executeActiveTabJs(R"JS((() => {
            const ifr = document.createElement('iframe');
            ifr.id = 'subpip';
            ifr.width = '360';
            ifr.height = '220';
            ifr.srcdoc = '<!doctype html><video id="iv" controls muted autoplay playsinline width="320" height="180"></video>' +
                '<script>' +
                'const c = document.createElement("canvas"), g = c.getContext("2d");' +
                'c.width = 320; c.height = 180;' +
                'setInterval(() => { g.fillStyle = "#1b4d3e"; g.fillRect(0,0,320,180); g.fillStyle = "#ffd166"; g.fillRect((performance.now()/6)%320,40,28,100); }, 33);' +
                'iv.addEventListener("playing", () => { window.__ivReady = true; }, { once: true });' +
                'iv.srcObject = c.captureStream(30);' +
                '<\/script>';
            document.body.appendChild(ifr);
            document.title = 'SubframeAdded';
        })())JS");
        if (!waitFor([&] {
            app.executeActiveTabJs(R"JS((() => {
                const ifr = document.getElementById('subpip');
                const iv = ifr && ifr.contentDocument && ifr.contentDocument.getElementById('iv');
                if (ifr && ifr.contentWindow && ifr.contentWindow.__ivReady && iv && iv.getAttribute('data-sx-vp') === '1') {
                    document.title = 'SubframeHudReady';
                }
            })())JS");
            return title() == "SubframeHudReady";
        })) return fail("Subframe <video controls> did not attach Liquid Glass HUD");

        app.executeActiveTabJs(R"JS((() => {
            const ifr = document.getElementById('subpip');
            const iv = ifr.contentDocument.getElementById('iv');
            iv.requestPictureInPicture()
                .then(win => {
                    document.title = (win && typeof win.width === 'number') ? 'SubframeDetached' : 'SubframeBadWin';
                })
                .catch(() => { document.title = 'SubframeRejected'; });
        })())JS");
        if (!waitFor([&] { return app.isPictureInPictureActive() && title() == "SubframeDetached"; }))
            return fail("Subframe requestPictureInPicture did not open custom PiP");
        if (!noNativePipWindow())
            return fail("Native Chromium PiP window opened for subframe requestPictureInPicture");
        if (!captureDir.empty()) {
            pumpMs(400);
            if (!app.capturePictureInPictureToPNG((captureDir / "player_iframe_pip.png").string()))
                return fail("Failed to capture player_iframe_pip.png");
        }
        app.executeActiveTabJs(R"JS((() => {
            const ifr = document.getElementById('subpip');
            ifr.contentDocument.exitPictureInPicture()
                .then(() => { document.title = 'SubframeExited'; })
                .catch(() => { document.title = 'SubframeExitRejected'; });
        })())JS");
        return waitFor([&] { return !app.isPictureInPictureActive() && title() == "SubframeExited"; })
            ? 0 : fail("Subframe exitPictureInPicture did not close custom PiP");
    }

    if (const char* fixture = std::getenv("SAFARIUM_FIXTURE_URL")) {
        // HTTP pages exercise the real toolbar and asynchronous language probe.
        const auto languages = systemPreferredLanguages();
        if (languages.empty()) return fail("No system languages");
        auto checkOffer = [&](const std::string& tag, bool expected) {
            app.navigateActiveTab(std::string(fixture) + "?lang=" + tag);
            if (!waitFor([&] {
                return title() == "Language " + tag && !app.isActiveWebLoading() &&
                       sameTranslateLanguage(app.activeTabDetectedLanguage(), tag);
            })) return fail("Page language was not detected");
            if (app.toolbar().translateAvailable() != expected)
                return fail(expected ? "Missing translation offer" : "Offered translation for a preferred language");
            return 0;
        };
        int errors = checkOffer(languages.front().code, false);
        for (const auto* tag : {"fr-CA", "de-DE", "es-MX", "ja-JP", "it-IT", "en-GB"}) {
            if (std::none_of(languages.begin(), languages.end(), [&](const auto& lang) {
                    return sameTranslateLanguage(lang.code, tag);
                })) {
                errors += checkOffer(tag, true);
                break;
            }
        }
        errors += checkOffer(languages.back().code, false);
        return errors ? 1 : 0;
    }

    // Supply the translated strings locally. Exercise the actual DOM collector,
    // batch application and browser restore command without a network service.
    std::ofstream(page) << R"HTML(<!doctype html><html lang="en"><title>Original</title>
        <p id="one"> Hello </p><p id="two">Hello</p><p translate="no">Skip this</p></html>)HTML";
    app.navigateActiveTab(url);
    if (!waitFor([&] { return title() == "Original" && !app.isActiveWebLoading(); }))
        return fail("Translation page did not load");
    app.executeActiveTabJs(std::string(pageTranslateScript()) + R"JS(
        window.tryTranslation = (lang, heading, greeting) => {
            const t = window.__sxTranslate;
            if (t.detectLanguage().lang !== 'en' || !t.beginTranslation(lang)) {
                document.title = 'Detection failed'; return;
            }
            const batch = t.collectBatch(36, 2400);
            if (batch.strings.join('|') !== 'Original|Hello') {
                document.title = 'Unexpected batch ' + batch.strings.join('|'); return;
            }
            if (!t.applyBatch(batch.batchId, [heading, greeting]) || document.title !== heading ||
                one.textContent !== ' ' + greeting + ' ' || two.textContent !== greeting)
                document.title = 'Application failed';
        };
        tryTranslation('fr', 'First', 'Bonjour');
    )JS");
    if (!waitFor([&] { return title() == "First"; })) return fail("Initial translation failed");
    app.restoreOriginalActiveTab();
    if (!waitFor([&] { return title() == "Original"; })) return fail("Original title was not restored");
    app.executeActiveTabJs("tryTranslation('es', 'Second', 'Hola')");
    if (!waitFor([&] { return title() == "Second"; })) return fail("Translating after restore failed");
    app.executeActiveTabJs("tryTranslation('fr', 'Third', 'Bonjour')");
    if (!waitFor([&] { return title() == "Third"; })) return fail("Switching translation language failed");
    app.restoreOriginalActiveTab();
    app.executeActiveTabJs(R"JS(document.title = document.title === 'Original' && one.textContent === ' Hello ' &&
        two.textContent === 'Hello' && !window.__sxTranslate.activeTarget() ? 'Restored' : 'Restore failed')JS");
    if (!waitFor([&] { return title() == "Restored"; })) return fail("Original page was not restored");

    // Keep the provider offline while exercising asynchronous edits, retries
    // and late replies against real text nodes and the mutation observer.
    app.executeActiveTabJs(R"JS((async () => {
        const t = window.__sxTranslate;
        const check = (ok, reason) => { if (!ok) throw Error(reason); };
        const a = one.firstChild, b = two.firstChild;
        t.beginTranslation('fr');
        const stale = t.collectBatch();
        t.beginTranslation('fr');
        const retry = t.collectBatch();
        check(retry.strings.join('|') === 'Restored|Hello', 'retry skipped text');
        check(!t.applyBatch(stale.batchId, ['Stale', 'Stale']), 'accepted stale reply');
        a.nodeValue = 'Edited';
        document.title = 'Updated';
        t.applyBatch(retry.batchId, ['Titre', 'Bonjour']);
        check(a.nodeValue === 'Edited' && b.nodeValue === 'Bonjour' && document.title === 'Updated',
              'late reply overwrote edits');
        await Promise.resolve();
        check(t.hasDynamicPending(), 'missed text edit');
        const edit = t.collectBatch();
        check(edit.strings.join('|') === 'Edited', 'invalid edit batch');
        t.applyBatch(edit.batchId, ['Modifié']);
        await Promise.resolve();
        check(a.nodeValue === 'Modifié' && !t.hasDynamicPending(), 'requeued translated text');
        b.nodeValue = 'New';
        t.restoreOriginal();
        check(a.nodeValue === 'Edited' && b.nodeValue === 'New' && document.title === 'Updated',
              'restore overwrote edits');

        t.beginTranslation('fr');
        const first = t.collectBatch(2);
        check(first.hasMore && first.strings.join('|') === 'Updated|Edited', 'missing page tail');
        t.applyBatch(first.batchId, ['Titre', 'Modifié']);
        document.title = 'Next';
        const p = document.createElement('p');
        p.innerHTML = 'Added<span translate="NO">Excluded</span><span>https://example.com</span>' +
                      '<svg><text>Vector label</text></svg>';
        document.body.appendChild(p);
        await Promise.resolve();
        const tail = t.collectBatch();
        check(tail.strings.join('|') === 'New|Added' && !tail.hasMore, 'lost tail or translated excluded text');
        t.restoreOriginal();
        check(document.title === 'Next' && !t.hasDynamicPending(), 'restore changed the new title');
        document.title = 'Translation checks passed';
    })().catch(e => { document.title = 'Translation checks failed ' + e.message; }))JS");
    return waitFor([&] { return title().starts_with("Translation checks "); }) &&
                   title() == "Translation checks passed" ? 0 : fail("Dynamic translation failed");
}

} // namespace safarium
