#pragma once

#include "local_extension_install.hpp"
#include "safarium_app.hpp"
#include "SXPrivacyEngine.h"
#include <filesystem>
#include <fstream>
#include <iostream>

namespace safarium {

inline bool installInlineFixture(SafariumApp& app, const std::filesystem::path& package, auto draw) {
    auto registry = std::make_shared<ExtensionRegistryStore>();
    LocalExtensionInstall job(package, registry, [] {});
    for (int i = 0; i < 500 && !job.finished(); ++i) {
        job.advance();
        draw();
    }
    if (!job.finished() || !job.error().empty()) {
        std::cerr << "Inline fixture installation failed " << job.error() << '\n';
        return false;
    }
    app.extensionStore().load();
    ++app.browserProfile()->extensionsRevision;
    return true;
}

inline int exercisePasskeyScripts(SafariumApp& app, const std::filesystem::path& dir, auto draw, auto until) {
    const auto* url = std::getenv("SAFARIUM_FIXTURE_URL");
    if (!url) return 1;
    const auto package = dir / "passkeys";
    std::filesystem::create_directories(package / "content");
    // Model Bitwarden's existing-tab injection, dynamic registration, and
    // SW-side port teardown + re-injection without requesting or storing credentials.
    std::ofstream(package / "manifest.json") << R"({
        "manifest_version":3,"name":"Passkey fixture","version":"1.0",
        "permissions":["tabs","scripting"],"host_permissions":["http://127.0.0.1/*"],
        "background":{"service_worker":"worker.js"},
        "content_scripts":[{"matches":["http://127.0.0.1/*"],"js":["page.js"]}]
    })";
    std::ofstream(package / "worker.js") << R"JS(
        const scripts = [
            {id:'fido2-page-script-registration',world:'MAIN',js:['content/fido2-page-script.js']},
            {id:'fido2-content-script-registration',world:'ISOLATED',js:['content/fido2-content-script.js']},
            {id:'other',world:'ISOLATED',js:['other.js']}
        ].map(s => ({...s,matches:['http://127.0.0.1/*'],allFrames:true,runAt:'document_start'}));
        const ports = new Set();
        chrome.runtime.onConnect.addListener(port => {
            if (port.name !== 'fido2-injected-content-script-port') return;
            ports.add(port);
            port.onDisconnect.addListener(() => ports.delete(port));
        });
        chrome.runtime.onMessage.addListener((message,sender,reply) => {
            if (message !== 'start' && message !== 'replay' && message !== 'teardown-reinject') return;
            (async () => {
                const tabId = sender.tab.id;
                if (message === 'teardown-reinject') {
                    // Mirror Bitwarden's handleEnablePasskeysUpdate(): unawaited registerContentScripts(),
                    // port.disconnect(), and concurrent MAIN + ISOLATED executeScript() in all frames.
                    // ISOLATED reconnects while MAIN is still asynchronously tearing down; MAIN must
                    // wait for teardown and re-inject strictly once per frame without double-injection.
                    chrome.scripting.unregisterContentScripts({ids: scripts.slice(0,2).map(s => s.id)}).then(() =>
                        chrome.scripting.registerContentScripts(scripts.slice(0,2))
                    ).catch(() => {});
                    for (const p of [...ports]) p.disconnect();
                    ports.clear();
                    const [mainRes, isoRes] = await Promise.all(
                        scripts.slice(0,2).map(({world,js}) =>
                            chrome.scripting.executeScript({target:{tabId,allFrames:true},world,files:js,injectImmediately:true})
                        )
                    );
                    if (!Array.isArray(mainRes) || mainRes.length > 2)
                        throw new Error('unexpected main frames: ' + (mainRes?.length ?? 'null'));
                    if (!Array.isArray(isoRes) || isoRes.length > 2)
                        throw new Error('unexpected iso frames: ' + (isoRes?.length ?? 'null'));
                    // Verify MAIN is actively wrapping navigator.credentials.get (not torn down).
                    const checks = await chrome.scripting.executeScript({
                        target:{tabId,allFrames:true},world:'MAIN',
                        func:() => navigator.credentials?.get?.name || '',
                        injectImmediately:true
                    });
                    if (!Array.isArray(checks) || checks.length !== 2 || checks.some(c => c.result !== 'getWebAuthnCredential'))
                        throw new Error('bad main wrapper after reinject: ' + JSON.stringify(checks));
                    // A redundant replay while the newly connected ports are live must still be skipped.
                    const [replayMain, replayIso] = await Promise.all(
                        scripts.slice(0,2).map(({world,js}) =>
                            chrome.scripting.executeScript({target:{tabId,allFrames:true},world,files:js,injectImmediately:true})
                        )
                    );
                    if (!Array.isArray(replayMain) || replayMain.length !== 0 || !Array.isArray(replayIso) || replayIso.length !== 0)
                        throw new Error('redundant replay was not skipped: ' + JSON.stringify([replayMain?.length, replayIso?.length]));
                    return;
                }
                const target = message === 'start' ? {tabId,documentIds:[sender.documentId]} : {tabId,allFrames:true};
                for (const {world,js} of scripts.slice(0,2))
                    await chrome.scripting.executeScript({target,world,files:js,injectImmediately:true});
                if (message === 'start') await chrome.scripting.registerContentScripts(scripts);
            })().then(() => reply('ok'), e => reply(String(e)));
            return true;
        });
    )JS";
    const std::pair<const char*, const char*> files[] = {
        {"main", "content/fido2-page-script.js"}, {"content", "content/fido2-content-script.js"}, {"other", "other.js"}
    };
    for (const auto& [name, path] : files) {
        std::ofstream script(package / path);
        script << "(() => { const name = '" << name << "';\n" << R"JS(
            if (name === 'main' && typeof navigator !== 'undefined' && navigator.credentials) {
                const origGet = navigator.credentials.get;
                const getWebAuthnCredential = function getWebAuthnCredential() { return origGet.apply(navigator.credentials, arguments); };
                try { navigator.credentials.get = getWebAuthnCredential; } catch (_) {}
                const onMsg = (e) => {
                    if (e.data === 'fixture-fido2-disconnect') {
                        window.removeEventListener('message', onMsg);
                        setTimeout(() => { try { navigator.credentials.get = origGet; } catch (_) {} }, 25);
                    }
                };
                window.addEventListener('message', onMsg);
            }
            if (name === 'content') {
                const port = chrome.runtime.connect({name:'fido2-injected-content-script-port'});
                globalThis.fixturePort = port;
                port.onDisconnect.addListener(() => { window.postMessage('fixture-fido2-disconnect', '*'); });
            }
            const count = () => {
                const data = document.documentElement.dataset;
                data[name] = String(Number(data[name] || 0) + 1);
            };
            if (document.readyState === 'loading') addEventListener('DOMContentLoaded', count);
            else count();
        })();
        )JS";
    }
    std::ofstream(package / "page.js") << R"JS((() => {
        // Only the top document has a live bridge at registration time.
        // The unrelated script and the child document still need catch-up.
        document.title = 'loading child';
        const child = document.createElement('iframe');
        child.src = location.pathname + '?child';
        child.onload = () => check().catch(e => { document.title = String(e); });
        async function check() {
            document.title = 'starting';
            if (!location.search) {
                const reply = await chrome.runtime.sendMessage('start');
                if (reply !== 'ok') { document.title = String(reply); return; }
            }
            const counts = doc => {
                const {main,content,other} = doc.documentElement.dataset;
                return [main,content,other].map(n => n || 0).join('/');
            };
            const state = () => counts(document) + ' ' + counts(child.contentDocument);
            let checking = false;
            const update = async () => {
                if (checking) return;
                document.title = 'waiting ' + state();
                if (state() !== '1/1/1 1/1/1') return;
                checking = true;
                // The worker's all-frame startup injection can finish after
                // Chromium or Safarium has already installed these scripts.
                const reply = await chrome.runtime.sendMessage('replay');
                if (reply !== 'ok') { document.title = String(reply); return; }
                if (!location.search) {
                    document.title = 'existing ' + state();
                    return;
                }
                const afterReplay = state();
                if (afterReplay !== '1/1/1 1/1/1') {
                    document.title = 'bad-replay ' + afterReplay;
                    return;
                }
                // After SW-side port.disconnect(), re-injection must succeed once per frame.
                const reinject = await chrome.runtime.sendMessage('teardown-reinject');
                document.title = reinject === 'ok' ? 'reinjected ' + state() : String(reinject);
            };
            for (const doc of [document,child.contentDocument])
                new MutationObserver(update).observe(doc.documentElement,{attributes:true});
            update();
        }
        document.body.append(child);
    })();
    )JS";
    if (!installInlineFixture(app, package, draw)) return 1;
    app.navigateActiveTab(url);
    if (!until("existing 1/1/1 1/1/1", 800)) return 1;
    app.navigateActiveTab(std::string(url) + "?new");
    return until("reinjected 2/2/1 2/2/1") ? 0 : 1;
}

inline int exerciseInlineMenu(SafariumApp& app, const std::filesystem::path& dir, auto draw, auto until) {
    using namespace lg;
    const auto* url = std::getenv("SAFARIUM_FIXTURE_URL");
    if (!url) return 1;

    // Model an inline password manager with separate button and list popovers
    // plus a view-item popout flow. Each extension frame embeds a sandboxed page.
    const auto package = dir / "inline";
    std::filesystem::create_directory(package);
    std::ofstream(package / "manifest.json") << R"({
        "manifest_version":3,"name":"Inline fixture","version":"1.0",
        "permissions":["tabs","windows"],
        "background":{"service_worker":"worker.js"},
        "web_accessible_resources":[{"resources":["frame.html","inner.html","popup.html"],"matches":["http://127.0.0.1/*","http://localhost/*"]}],
        "content_scripts":[{"matches":["http://127.0.0.1/*","http://localhost/*"],"js":["page.js"]}]
    })";
    std::ofstream(package / "popup.html") << R"(<!doctype html><script src="popup.js"></script><p>Popout</p>)";
    std::ofstream(package / "popup.js") << R"JS(
        chrome.runtime.sendMessage({cmd:'popout-loaded', href: location.href});
    )JS";
    std::ofstream(package / "worker.js") << R"JS(
        let popoutLoadedHref = '';
        chrome.runtime.onMessage.addListener((msg, sender, reply) => {
            if (msg?.cmd === 'popout-loaded') { popoutLoadedHref = msg.href; reply('ok'); return; }
            if (msg?.cmd === 'open-popout') {
                popoutLoadedHref = '';
                (async () => {
                    const win = await new Promise(r => chrome.windows.get(sender.tab.windowId, {populate:true}, r));
                    if (!win || !Number.isFinite(win.width)) return 'no-win';
                    const popUrl = chrome.runtime.getURL('popup.html');
                    const before = await new Promise(r => chrome.tabs.query({url: popUrl + '*'}, r));
                    if (!Array.isArray(before) || before.length !== 0) return 'bad-before';
                    const targetUrl = popUrl + '?uilocation=popout&singleActionPopout=vault_viewVaultItem_1#/view-cipher';
                    const created = await new Promise(r => chrome.windows.create({
                        type:'popup', focused:true, width:380, height:630,
                        left: Math.round(win.left + win.width - 380 - 15),
                        top: Math.round(win.top + 90),
                        url: targetUrl
                    }, r));
                    if (!created || typeof created.id !== 'number') return 'no-created';
                    for (let i = 0; i < 50 && !popoutLoadedHref; i++) await new Promise(r => setTimeout(r, 40));
                    if (!popoutLoadedHref.includes('singleActionPopout=vault_viewVaultItem_1')) return 'not-loaded';
                    const byUrl = await new Promise(r => chrome.tabs.query({url: popUrl + '*'}, r));
                    const byType = await new Promise(r => chrome.tabs.query({windowType: 'popup'}, r));
                    if (byUrl.length !== 1 || byType.length < 1) return 'not-listed:' + byUrl.length + ':' + byType.length;
                    await new Promise(r => chrome.windows.remove(created.id, r));
                    const after = await new Promise(r => chrome.tabs.query({url: popUrl + '*'}, r));
                    if (after.length !== 0) return 'not-closed';
                    return 'popout-ok';
                })().then(reply, e => reply('err:' + String(e)));
                return true;
            }
        });
    )JS";
    std::ofstream(package / "page.js") << R"JS(
        const field = document.createElement('input');
        field.style = 'position:fixed;left:100px;top:200px;width:300px;height:50px';
        document.body.append(field);
        function insert(id, y) {
            const host = document.createElement('test-' + id);
            host.popover = 'manual';
            host.style = 'position:fixed;inset:auto;left:300px;top:' + y + 'px;margin:0;padding:0;border:0';
            const frame = document.createElement('iframe');
            frame.style = 'border:0;width:80px;height:50px;display:block';
            frame.src = chrome.runtime.getURL('frame.html#' + id);
            host.attachShadow({mode:'closed'}).append(frame);
            document.body.append(host);
            host.showPopover();
        }
        field.onfocus = () => insert('button', 200);
        addEventListener('message', ({data}) => {
            if (data === 'button-click') insert('list', 265);
            if (data === 'button-lost') document.querySelector('test-list')?.remove();
            if (data === 'list-click' && location.hostname === 'localhost') {
                chrome.runtime.sendMessage({cmd:'open-popout'}).then(r => { document.title = r; });
                return;
            }
            document.title = data;
        });
        if (location.hostname === 'localhost') {
            // Cross-origin login page with autofocused input (no page click before menu interaction).
            field.focus();
            if (!document.querySelector('test-button')) insert('button', 200);
        } else {
            document.title = sessionStorage.loaded ? 'reloaded' : 'ready';
            sessionStorage.loaded = '1';
        }
    )JS";
    std::ofstream(package / "frame.html") << R"(<body style="margin:0"><script src="frame.js"></script>)";
    std::ofstream(package / "frame.js") << R"JS(
        const inner = document.createElement('iframe');
        inner.sandbox = 'allow-scripts';
        inner.style = 'border:0;width:80px;height:50px';
        inner.src = 'inner.html' + location.hash;
        document.body.append(inner);
    )JS";
    std::ofstream(package / "inner.html") << R"(<body style="margin:0">
        <button style="width:80px;height:50px">Item</button><script src="inner.js"></script>)";
    std::ofstream(package / "inner.js") << R"JS(
        const id = location.hash.slice(1);
        const report = state => top.postMessage(id + '-' + state, '*');
        if (id === 'button') {
            document.onmouseout = e => {
                if (!e.relatedTarget) report(document.hasFocus() ? 'held' : 'lost');
            };
        } else {
            document.onmouseover = () => report('hover');
            window.onblur = () => report('blur');
        }
        document.onclick = () => report(id === 'button' || document.hasFocus() ? 'click' : 'lost');
        requestAnimationFrame(() => requestAnimationFrame(() => report('ready')));
    )JS";

    if (!installInlineFixture(app, package, draw)) return 1;
    app.navigateActiveTab(url);
    if (!until("ready")) return 1;
    app.onInput(InputEvent::signal(InputEvent::FocusGained));
    auto pointer = [&](int x, int y, bool click) {
        auto event = InputEvent::signal(InputEvent::MouseMove);
        const auto web = app.webBoundsForTesting();
        event.x = web.x + x;
        event.y = web.y + y;
        app.onInput(event);
        draw();
        if (!click) return;
        event.type = InputEvent::MouseDown;
        app.onInput(event);
        draw();
        event.type = InputEvent::MouseUp;
        app.onInput(event);
    };
    pointer(200, 225, true);
    if (!until("button-ready")) return 1;
    pointer(340, 225, true);
    if (!until("list-ready")) return 1;
    pointer(340, 259, false); // Gap between the two frames
    if (!until("button-held")) return 1;
    pointer(340, 285, false);
    if (!until("list-hover")) return 1;
    pointer(340, 285, true);
    if (!until("list-click")) return 1;
    app.onInput(InputEvent::signal(InputEvent::FocusLost));
    if (!until("list-blur")) return 1;

    // A user-requested compatibility reload must update the engine for this host only.
    auto& engine = sx::privacy::SXPrivacyEngine::Shared();
    if (!engine.Snapshot()->IsSiteProtectionEnabled("127.0.0.1")) return 1;
    auto& bar = app.toolbar();
    bar.onAction(BrowserToolbar::Action::ReloadWithoutContentBlockers, bar.selected);
    auto policy = engine.Snapshot();
    if (policy->IsSiteProtectionEnabled("127.0.0.1") || !policy->IsSiteProtectionEnabled("example.org")) {
        std::cerr << "Reload applied the wrong site policy\n";
        return 1;
    }
    if (!until("reloaded")) return 1;

    // Cross-origin navigation swaps RenderWidgetHostViewCocoa; verify widget
    // focus is restored automatically and the inline view-item popout opens/closes.
    app.onInput(InputEvent::signal(InputEvent::FocusGained));
    std::string crossOrigin = url;
    if (auto p = crossOrigin.find("127.0.0.1"); p != std::string::npos) crossOrigin.replace(p, 9, "localhost");
    app.navigateActiveTab(crossOrigin);
    if (!until("button-ready")) return 1;
    pointer(340, 225, true);
    if (!until("list-ready")) return 1;
    pointer(340, 259, false);
    if (!until("button-held")) return 1;
    pointer(340, 285, false);
    if (!until("list-hover")) return 1;
    pointer(340, 285, true);
    return until("popout-ok", 400) ? 0 : 1;
}

} // namespace safarium
