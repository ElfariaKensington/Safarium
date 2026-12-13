import AppKit

/// Safarium's door for AI assistants: a local HTTP API (user-only Unix socket + 127.0.0.1) that lets an AI list
/// and drive tabs and windows and read/operate web pages, without the remote-debugging port. Page work runs over
/// the tab's in-process DevTools session (real mouse/keyboard events, isolated-world agent), replies are short
/// text so agents spend few tokens. Every new AI needs the user's OK (popup with "Always allow"); Settings > AI
/// holds the policy. Never exposed: password / card / one-time-code values, extension pages and their data,
/// cookies, saved logins, and Private windows unless the user allows them.
final class AIGate {
    static let shared = AIGate()

    struct Session {
        let token: String
        let key: String
        let name: String
        let executable: String
        let app: String
        let created: Date
        var lastUsed: Date
    }

    private struct PendingPrompt {
        let id: Int
        let name: String
        let peer: AIGatePeerProcess?
        let key: String
        let reply: (_ allowed: Bool, _ always: Bool, _ timedOut: Bool) -> Void
    }

    private struct GateError: Error { let message: String; var status: Int = 400 }
    private typealias Reply = (AIGateServer.Response) -> Void
    private typealias Args = [String: Any]

    private weak var app: AppDelegate?
    private let server = AIGateServer()
    private var running = false
    private var storeObserver: NSObjectProtocol?
    private(set) var sessions: [String: Session] = [:]
    private var tabShort: [String: String] = [:]
    private var tabLong: [String: String] = [:]
    private var nextTabNumber = 1
    private var windowShort: [ObjectIdentifier: String] = [:]
    private var nextWindowNumber = 1
    private var agentWorlds: [String: (loader: String, context: Int)] = [:]
    private var prompts: [PendingPrompt] = []
    private var promptOnScreen: (id: Int, alert: NSAlert, window: NSWindow?)?
    private var nextPromptID = 1
    private static let promptTimeout: TimeInterval = 120

    let directory: URL = {
        if let custom = ProcessInfo.processInfo.environment["SAFARIUM_AI_DIR"], !custom.isEmpty {
            return URL(fileURLWithPath: custom, isDirectory: true)
        }
        let base = FileManager.default.urls(for: .applicationSupportDirectory, in: .userDomainMask).first
            ?? URL(fileURLWithPath: NSHomeDirectory() + "/Library/Application Support")
        return base.appendingPathComponent("Safarium/AI", isDirectory: true)
    }()
    private(set) var socketPath: String = ""
    private(set) var tcpPort: UInt16 = 0
    var cliPath: String { directory.appendingPathComponent("safarium-ai").path }
    var mcpPath: String { directory.appendingPathComponent("safarium-ai-mcp").path }
    var isRunning: Bool { running }

    // MARK: Lifecycle

    func start(app: AppDelegate) {
        self.app = app
        if storeObserver == nil {
            storeObserver = NotificationCenter.default.addObserver(forName: AIGateStore.didChange, object: nil, queue: .main) { [weak self] _ in
                self?.applySettings()
            }
        }
        applySettings()
    }

    func stop() {
        guard running else { return }
        server.stop()
        running = false
        sessions.removeAll()
        let suffix = isPrimaryInstance ? "" : "-\(getpid())"
        try? FileManager.default.removeItem(at: directory.appendingPathComponent("gate\(suffix).json"))
    }

    /// Ends every live AI session (Settings > AI "Disconnect All").
    func disconnectAll() {
        sessions.removeAll()
        NotificationCenter.default.post(name: AIGateStore.didChange, object: nil)
    }

    func disconnect(key: String) {
        sessions = sessions.filter { $0.value.key != key }
        NotificationCenter.default.post(name: AIGateStore.didChange, object: nil)
    }

    private var isPrimaryInstance = true

    private func applySettings() {
        let store = AIGateStore.shared
        if store.enabled && !running { startServer() }
        if !store.enabled && running { stop() }
        // A revoked "always allow" ends that AI's sessions.
        let approved = Set(store.approvedClients.map(\.key))
        if store.policy == .approvedOnly {
            sessions = sessions.filter { approved.contains($0.value.key) }
        }
    }

    private func startServer() {
        let fm = FileManager.default
        try? fm.createDirectory(at: directory, withIntermediateDirectories: true, attributes: [.posixPermissions: 0o700])
        chmod(directory.path, 0o700)
        var path = directory.appendingPathComponent("gate.sock").path
        isPrimaryInstance = true
        if !server.startUnix(path: path) {
            // Another Safarium instance serves the default socket: keep it, use our own beside it.
            isPrimaryInstance = false
            path = directory.appendingPathComponent("gate-\(getpid()).sock").path
            _ = server.startUnix(path: path)
        }
        socketPath = server.socketPath ?? ""
        _ = server.startTCP(ports: 47960...47979)
        tcpPort = server.tcpPort
        server.handler = { [weak self] req, reply in self?.handle(req, reply) }
        running = !socketPath.isEmpty || tcpPort != 0
        guard running else { return }
        writeDiscoveryFiles()
        NSLog("[Safarium] AI gate listening: socket=%@ port=%d", socketPath, Int(tcpPort))
    }

    private func writeDiscoveryFiles() {
        let fm = FileManager.default
        let suffix = isPrimaryInstance ? "" : "-\(getpid())"
        let info: [String: Any] = [
            "name": "Safarium AI gate",
            "version": 1,
            "socket": socketPath,
            "http": tcpPort != 0 ? "http://127.0.0.1:\(tcpPort)" : "",
            "manual": "GET / (plain text)",
            "cli": cliPath,
            "mcp": mcpPath,
            "pid": Int(getpid()),
        ]
        if let data = try? JSONSerialization.data(withJSONObject: info, options: [.prettyPrinted, .sortedKeys]) {
            try? data.write(to: directory.appendingPathComponent("gate\(suffix).json"), options: .atomic)
        }
        // README describes the default socket; a secondary instance must not repoint it at its own short-lived one.
        if isPrimaryInstance {
            try? manual().write(to: directory.appendingPathComponent("README.md"), atomically: true, encoding: .utf8)
        }
        removeFilesOfExitedInstances()
        for (name, body) in [("safarium-ai", AIGateClients.cli), ("safarium-ai-mcp", AIGateClients.mcp)] {
            let dest = directory.appendingPathComponent(name)
            let data = Data(body.utf8)
            if (try? Data(contentsOf: dest)) != data { try? data.write(to: dest, options: .atomic) }
            chmod(dest.path, 0o755)
        }
        _ = fm
    }

    /// `gate-<pid>.json` / `.sock` of instances that crashed or were killed stay behind and pile up.
    private func removeFilesOfExitedInstances() {
        let fm = FileManager.default
        guard let names = try? fm.contentsOfDirectory(atPath: directory.path) else { return }
        for name in names where name.hasPrefix("gate-") && (name.hasSuffix(".json") || name.hasSuffix(".sock")) {
            let pidText = name.dropFirst("gate-".count).dropLast(5)
            guard let pid = pid_t(pidText), pid > 0, pid != getpid() else { continue }
            if kill(pid, 0) != 0 && errno == ESRCH {
                try? fm.removeItem(at: directory.appendingPathComponent(name))
            }
        }
    }

    // MARK: Routing

    private func handle(_ req: AIGateServer.Request, _ reply: @escaping Reply) {
        if req.path == "/" || req.path == "/help" || req.path == "/v1/help" {
            reply(.text(manual()))
            return
        }
        guard req.path.hasPrefix("/v1/") else { reply(.text("not found — GET / for the manual", status: 404)); return }
        guard AIGateStore.shared.enabled else { reply(.text("AI access is turned off in Safarium Settings > AI", status: 403)); return }
        var args: Args = [:]
        for (k, v) in req.query { args[k] = v }
        if !req.body.isEmpty {
            if let obj = (try? JSONSerialization.jsonObject(with: req.body)) as? [String: Any] {
                for (k, v) in obj { args[k] = v }
            } else if let s = String(data: req.body, encoding: .utf8), let comps = URLComponents(string: "x:/?" + s) {
                for item in comps.queryItems ?? [] { args[item.name] = item.value ?? "" }
            }
        }
        let command = String(req.path.dropFirst(4)).trimmingCharacters(in: CharacterSet(charactersIn: "/")).lowercased()
        if command == "connect" { connect(req, args, reply); return }

        let auth = req.headers["authorization"] ?? ""
        let token = auth.lowercased().hasPrefix("bearer ") ? String(auth.dropFirst(7)).trimmingCharacters(in: .whitespaces) : ""
        guard !token.isEmpty, var session = sessions[token] else {
            reply(.text("not connected (or access was revoked): call /v1/connect?name=<your name> first — see GET /", status: 401))
            return
        }
        session.lastUsed = Date()
        sessions[token] = session
        AIGateStore.shared.noteUsed(key: session.key)
        let json = Self.str(args["format"]) == "json"
        run(command, args, session) { result in
            switch result {
            case .success(let out):
                reply(json ? .json(out.json) : .text(out.text))
            case .failure(let e):
                reply(json ? .json(["error": e.message], status: e.status) : .text("error: " + e.message, status: e.status))
            }
        }
    }

    private struct Output { let text: String; let json: Any }
    private typealias Done = (Result<Output, GateError>) -> Void
    private func out(_ text: String, _ json: Any? = nil) -> Result<Output, GateError> { .success(Output(text: text, json: json ?? ["result": text])) }
    private func err(_ m: String, _ status: Int = 400) -> Result<Output, GateError> { .failure(GateError(message: m, status: status)) }

    private func run(_ cmd: String, _ a: Args, _ s: Session, _ done: @escaping Done) {
        switch cmd {
        case "whoami":
            let st = AIGateStore.shared
            done(out("\(s.name) — \((s.executable as NSString).lastPathComponent)\(s.app.isEmpty ? "" : " in \(s.app)")\nprivate windows: \(st.allowPrivateWindows ? "allowed" : "hidden")\npage scripts (eval): \(st.allowPageScripts ? "allowed" : "off")",
                     ["name": s.name, "executable": s.executable, "app": s.app,
                      "privateWindows": st.allowPrivateWindows, "pageScripts": st.allowPageScripts]))
        case "disconnect":
            sessions.removeValue(forKey: s.token)
            done(out("disconnected"))
        case "tabs", "windows": listTabs(done)
        case "open": openTab(a, done)
        case "newwindow": newWindow(a, done)
        case "closewindow": closeWindow(a, done)
        case "navigate", "goto": navigate(a, done)
        case "back", "forward", "reload", "stop": history(cmd, a, done)
        case "close": closeTab(a, done)
        case "activate", "focus": activateTab(a, done)
        case "snapshot": pageAgent(a, op: "snapshot", args: ["all": Self.bool(a["all"]), "max": Self.int(a["max"]) ?? 6000], done)
        case "text", "read":
            var x: Args = ["max": Self.int(a["max"]) ?? 6000, "offset": Self.int(a["offset"]) ?? 0, "main": Self.bool(a["main"])]
            if let v = Self.str(a["selector"]) { x["selector"] = v }
            if let v = Self.str(a["grep"]) { x["grep"] = v }
            pageAgent(a, op: "text", args: x, done)
        case "click": click(a, done)
        case "hover": hover(a, done)
        case "type", "fill": type(a, done)
        case "key", "press": key(a, done)
        case "select": pageAgent(a, op: "select", args: targetArgs(a).merging(["value": Self.str(a["value"]) ?? ""]) { $1 }, done)
        case "scroll":
            var x = targetArgs(a)
            if let v = Self.str(a["to"]) { x["to"] = v }
            if let v = Self.double(a["dy"]) { x["dy"] = v }
            if let v = Self.double(a["pages"]) { x["pages"] = v }
            pageAgent(a, op: "scroll", args: x, done)
        case "wait": wait(a, done)
        case "eval", "js": eval(a, done)
        case "screenshot": screenshot(a, done)
        case "zoom": zoom(a, done)
        default: done(err("unknown command '\(cmd)' — GET / lists them", 404))
        }
    }

    // MARK: Connect & consent

    private func connect(_ req: AIGateServer.Request, _ a: Args, _ reply: @escaping Reply) {
        let rawName = Self.str(a["name"]) ?? "AI assistant"
        let name = String(rawName.unicodeScalars.filter { !CharacterSet.controlCharacters.contains($0) }).trimmingCharacters(in: .whitespaces).prefix(60)
        let display = name.isEmpty ? "AI assistant" : String(name)
        let unixPID = req.peerPID
        let tcpPort = req.peerPort
        DispatchQueue.global(qos: .userInitiated).async {
            let pid = unixPID ?? tcpPort.flatMap { AIGatePeerProcess.pidOwningLocalTCPPort($0) }
            let peer = pid.flatMap { AIGatePeerProcess.resolve(pid: $0) }
            DispatchQueue.main.async { [weak self] in
                self?.decide(name: display, peer: peer, reply)
            }
        }
    }

    private func decide(name: String, peer: AIGatePeerProcess?, _ reply: @escaping Reply) {
        let store = AIGateStore.shared
        let key = (peer?.executable ?? "unknown") + "|" + name
        let grant: (Bool) -> Void = { [weak self] always in
            guard let self else { return }
            if always {
                store.approve(.init(key: key, name: name, executable: peer?.executable ?? "", app: peer?.app ?? "",
                                    approvedAt: Date(), lastUsed: Date()))
            }
            reply(.text(self.issueToken(name: name, key: key, peer: peer)))
        }
        if store.policy == .allowAll || store.isApproved(key: key) { grant(false); return }
        if store.policy == .approvedOnly {
            reply(.text("“\(name)” is not on the approved list. The user can allow new AIs in Safarium Settings > AI.", status: 403))
            return
        }
        let id = nextPromptID
        nextPromptID += 1
        prompts.append(PendingPrompt(id: id, name: name, peer: peer, key: key) { allowed, always, timedOut in
            if allowed { grant(always) }
            else if timedOut { reply(.text("the user did not answer the permission prompt in time; try again", status: 408)) }
            else { reply(.text("the user declined access for “\(name)”", status: 403)) }
        })
        DispatchQueue.main.asyncAfter(deadline: .now() + Self.promptTimeout) { [weak self] in self?.expirePrompt(id) }
        showNextPrompt()
    }

    private func issueToken(name: String, key: String, peer: AIGatePeerProcess?) -> String {
        var bytes = [UInt8](repeating: 0, count: 24)
        _ = SecRandomCopyBytes(kSecRandomDefault, bytes.count, &bytes)
        let token = bytes.map { String(format: "%02x", $0) }.joined()
        sessions[token] = Session(token: token, key: key, name: name, executable: peer?.executable ?? "", app: peer?.app ?? "",
                                  created: Date(), lastUsed: Date())
        NotificationCenter.default.post(name: AIGateStore.didChange, object: nil)
        return "token \(token)\nSend it as the header `Authorization: Bearer <token>` (plus `X-Safarium-AI: 1`). Start with /v1/tabs or /v1/snapshot."
    }

    private func showNextPrompt() {
        guard promptOnScreen == nil, let p = prompts.first else { return }
        let appName = BrowserSettings.shared.effectiveAppDisplayName
        let alert = NSAlert()
        alert.alertStyle = .warning
        alert.messageText = "“\(p.name)” wants to control \(appName)"
        var who = "An AI assistant"
        if let peer = p.peer {
            who = "\((peer.executable as NSString).lastPathComponent) (\(peer.executable))"
            if !peer.app.isEmpty { who += ", running in \(peer.app)," }
        }
        let scope = AIGateStore.shared.allowPrivateWindows ? "your \(appName) windows, including Private windows" : "your \(appName) windows (not Private windows)"
        alert.informativeText = "\(who) is asking for AI access. If you allow it, it can open, read and use web pages in \(scope).\n\nIt never gets passwords, payment card fields, saved logins or extension data. You can revoke access in Settings › AI."
        alert.addButton(withTitle: "Allow")
        alert.addButton(withTitle: "Don't Allow")
        alert.showsSuppressionButton = true
        alert.suppressionButton?.title = "Always allow “\(p.name)”"
        alert.suppressionButton?.state = .off
        let win = app?.aiWindowControllers.first(where: { !$0.aiIsLocked && $0.window?.isVisible == true && $0.window?.attachedSheet == nil })?.window
        promptOnScreen = (p.id, alert, win)
        NSApp.activate(ignoringOtherApps: true)
        NSApp.requestUserAttention(.criticalRequest)
        let finish: (NSApplication.ModalResponse) -> Void = { [weak self] resp in
            guard let self else { return }
            let always = alert.suppressionButton?.state == .on
            self.promptOnScreen = nil
            self.prompts.removeAll { $0.id == p.id }
            p.reply(resp == .alertFirstButtonReturn, always && resp == .alertFirstButtonReturn, resp == .abort)
            self.showNextPrompt()
        }
        if let win {
            alert.beginSheetModal(for: win, completionHandler: finish)
        } else {
            finish(alert.runModal())
        }
    }

    private func expirePrompt(_ id: Int) {
        if let shown = promptOnScreen, shown.id == id {
            if let win = shown.window { win.endSheet(shown.alert.window, returnCode: .abort) }
            else { NSApp.abortModal() }
            return
        }
        if let i = prompts.firstIndex(where: { $0.id == id }) {
            let p = prompts.remove(at: i)
            p.reply(false, false, true)
        }
    }

    // MARK: Tabs & windows

    private func visibleWindows() -> [SafariWindowController] {
        let allowPrivate = AIGateStore.shared.allowPrivateWindows
        return (app?.aiWindowControllers ?? []).filter { !$0.aiIsLocked && (!$0.isPrivate || allowPrivate) }
    }

    private func shortID(_ tab: BrowserTabEngine) -> String {
        if let s = tabShort[tab.tabID] { return s }
        let s = "t\(nextTabNumber)"
        nextTabNumber += 1
        tabShort[tab.tabID] = s
        tabLong[s] = tab.tabID
        return s
    }

    private func shortID(_ wc: SafariWindowController) -> String {
        let k = ObjectIdentifier(wc)
        if let s = windowShort[k] { return s }
        let s = "w\(nextWindowNumber)"
        nextWindowNumber += 1
        windowShort[k] = s
        return s
    }

    private func findTab(_ a: Args) -> Result<(SafariWindowController, BrowserTabEngine), GateError> {
        let wins = visibleWindows()
        if let raw = Self.str(a["tab"]), !raw.isEmpty {
            let id = raw.hasPrefix("t") ? raw : "t" + raw
            guard let long = tabLong[id] else { return .failure(GateError(message: "no tab \(raw) — run tabs", status: 404)) }
            for wc in wins { if let t = wc.aiTabs.first(where: { $0.tabID == long }) { return .success((wc, t)) } }
            return .failure(GateError(message: "tab \(raw) is closed or not accessible", status: 404))
        }
        if let w = Self.str(a["window"]), let wc = wins.first(where: { shortID($0) == w }),
           let id = wc.aiActiveTabID, let t = wc.aiTabs.first(where: { $0.tabID == id }) {
            return .success((wc, t))
        }
        for wc in wins {
            if let id = wc.aiActiveTabID, let t = wc.aiTabs.first(where: { $0.tabID == id }) { return .success((wc, t)) }
        }
        return .failure(GateError(message: "no open window the AI may use", status: 404))
    }

    private func tabLine(_ t: BrowserTabEngine, active: Bool) -> String {
        let url = Self.displayURL(t)
        let title = t.title.isEmpty ? "(untitled)" : String(t.title.prefix(80))
        return "  \(shortID(t))\(active ? "*" : " ") \(title) — \(url)\(t.isLoading ? " (loading)" : "")"
    }

    private func listTabs(_ done: Done) {
        var lines: [String] = []
        var json: [[String: Any]] = []
        for (i, wc) in visibleWindows().enumerated() {
            let w = shortID(wc)
            lines.append("\(w)\(i == 0 ? " front" : "")\(wc.isPrivate ? " private" : "")")
            var tabs: [[String: Any]] = []
            for t in wc.aiTabs {
                let active = t.tabID == wc.aiActiveTabID
                lines.append(tabLine(t, active: active))
                tabs.append(["id": shortID(t), "title": t.title, "url": Self.displayURL(t), "active": active, "loading": t.isLoading])
            }
            json.append(["id": w, "private": wc.isPrivate, "front": i == 0, "tabs": tabs])
        }
        if lines.isEmpty { lines.append("(no windows the AI may use)") }
        done(out(lines.joined(separator: "\n"), ["windows": json]))
    }

    private func openTab(_ a: Args, _ done: @escaping Done) {
        guard let url = Self.url(a["url"]) else { done(err("url= is required")); return }
        let wins = visibleWindows()
        let wc = Self.str(a["window"]).flatMap { w in wins.first { shortID($0) == w } } ?? wins.first
        guard let wc else { done(err("no window to open the tab in (newwindow first)", 404)); return }
        let tab = wc.aiOpenTab(url: url, activate: !Self.bool(a["background"]))
        settle(tab, a, prefix: "opened \(shortID(tab)) in \(shortID(wc))", done)
    }

    private func newWindow(_ a: Args, _ done: @escaping Done) {
        let wantPrivate = Self.bool(a["private"])
        if wantPrivate && !AIGateStore.shared.allowPrivateWindows {
            done(err("Private windows are off limits (Settings > AI)", 403)); return
        }
        guard let wc = app?.openNewWindow(url: Self.url(a["url"]), isPrivate: wantPrivate) else { done(err("could not open a window", 500)); return }
        let w = shortID(wc)
        if let id = wc.aiActiveTabID, let t = wc.aiTabs.first(where: { $0.tabID == id }), Self.url(a["url"]) != nil {
            settle(t, a, prefix: "opened window \(w) with \(shortID(t))", done)
        } else {
            done(out("opened window \(w)\(wantPrivate ? " (private)" : "")", ["window": w]))
        }
    }

    private func closeWindow(_ a: Args, _ done: Done) {
        guard let w = Self.str(a["window"]), let wc = visibleWindows().first(where: { shortID($0) == w }) else {
            done(err("window= is required (see tabs)")); return
        }
        wc.window?.performClose(nil)
        done(out("closing \(w)"))
    }

    private func navigate(_ a: Args, _ done: @escaping Done) {
        guard let url = Self.url(a["url"]) else { done(err("url= is required")); return }
        switch findTab(a) {
        case .failure(let e): done(.failure(e))
        case .success(let (wc, t)):
            _ = wc.aiNavigate(tabID: t.tabID, to: url)
            settle(t, a, prefix: shortID(t), done)
        }
    }

    private func history(_ cmd: String, _ a: Args, _ done: @escaping Done) {
        switch findTab(a) {
        case .failure(let e): done(.failure(e))
        case .success(let (_, t)):
            switch cmd {
            case "back":
                guard t.canGoBack else { done(err("nothing to go back to")); return }
                t.goBack()
            case "forward":
                guard t.canGoForward else { done(err("nothing to go forward to")); return }
                t.goForward()
            case "reload": t.reload()
            default: t.stopLoading(); done(out("stopped \(shortID(t))")); return
            }
            settle(t, a, prefix: shortID(t), done)
        }
    }

    private func closeTab(_ a: Args, _ done: Done) {
        switch findTab(a) {
        case .failure(let e): done(.failure(e))
        case .success(let (wc, t)):
            let s = shortID(t)
            _ = wc.aiCloseTab(id: t.tabID)
            done(out("closed \(s)"))
        }
    }

    private func activateTab(_ a: Args, _ done: Done) {
        switch findTab(a) {
        case .failure(let e): done(.failure(e))
        case .success(let (wc, t)):
            _ = wc.aiSelectTab(id: t.tabID)
            wc.window?.makeKeyAndOrderFront(nil)
            done(out("active: " + tabLine(t, active: true).trimmingCharacters(in: .whitespaces)))
        }
    }

    private func zoom(_ a: Args, _ done: Done) {
        guard let f = Self.double(a["factor"]), f >= 0.3, f <= 5 else { done(err("factor= between 0.3 and 5")); return }
        switch findTab(a) {
        case .failure(let e): done(.failure(e))
        case .success(let (_, t)):
            t.setPageZoomFactor(f)
            done(out("zoom \(f) on \(shortID(t))"))
        }
    }

    /// Waits for a navigation the command started (unless wait=0), then reports where the tab ended up.
    private func settle(_ t: BrowserTabEngine, _ a: Args, prefix: String, _ done: @escaping Done) {
        if let w = a["wait"], !Self.bool(w), Self.str(w) == "0" {
            done(out("\(prefix): started — " + Self.displayURL(t)))
            return
        }
        let timeout = Self.double(a["timeout"]) ?? 15
        let start = Date()
        var idlePolls = 0
        func poll() {
            let elapsed = Date().timeIntervalSince(start)
            if !t.isLoading && elapsed > 0.3 { idlePolls += 1 } else { idlePolls = 0 }
            if idlePolls >= 2 || elapsed > timeout {
                let state = t.isLoading ? " (still loading after \(Int(timeout))s)" : ""
                let title = t.title.isEmpty ? "(untitled)" : t.title
                done(out("\(prefix): \(title) — \(Self.displayURL(t))\(state)",
                         ["tab": shortID(t), "title": t.title, "url": Self.displayURL(t), "loading": t.isLoading]))
                return
            }
            DispatchQueue.main.asyncAfter(deadline: .now() + 0.15, execute: poll)
        }
        poll()
    }

    // MARK: Page work

    private func webTab(_ a: Args) -> Result<(SafariWindowController, BrowserTabEngine), GateError> {
        switch findTab(a) {
        case .failure(let e): return .failure(e)
        case .success(let (wc, t)):
            if t.isStartPage || t.isHistoryPage || t.isInspectPage {
                return .failure(GateError(message: "\(shortID(t)) shows a Safarium page, not a website — navigate first"))
            }
            let scheme = t.currentURL?.scheme?.lowercased() ?? ""
            if ["chrome-extension", "chrome", "devtools", "safarium", "chrome-untrusted"].contains(scheme) {
                return .failure(GateError(message: "\(shortID(t)) shows an internal or extension page; those are private", status: 403))
            }
            return .success((wc, t))
        }
    }

    private func cdp(_ t: BrowserTabEngine, _ method: String, _ params: [String: Any]? = nil, timeout: TimeInterval = 20,
                     _ cb: @escaping (Result<[String: Any], GateError>) -> Void) {
        t.sendDevToolsMethod(method, params: params, timeout: timeout) { ok, obj in
            if ok { cb(.success(obj)) }
            else { cb(.failure(GateError(message: (obj["message"] as? String) ?? "\(method) failed", status: 500))) }
        }
    }

    /// Runs AIPageAgent in an isolated world of the tab's main frame (re-created when the document changes).
    private func agent(_ t: BrowserTabEngine, op: String, args: Args, retried: Bool = false,
                       _ cb: @escaping (Result<Any, GateError>) -> Void) {
        cdp(t, "Page.getFrameTree") { [weak self] r in
            guard let self else { return }
            guard case .success(let tree) = r,
                  let frame = (tree["frameTree"] as? [String: Any])?["frame"] as? [String: Any],
                  let frameID = frame["id"] as? String else {
                if case .failure(let e) = r { cb(.failure(e)) } else { cb(.failure(GateError(message: "page not ready", status: 409))) }
                return
            }
            let loader = (frame["loaderId"] as? String ?? "") + frameID
            let evaluate: (Int) -> Void = { ctx in
                self.cdp(t, "Runtime.evaluate", ["expression": AIPageAgent.expression(op: op, args: args), "contextId": ctx,
                                                  "returnByValue": true, "awaitPromise": true]) { r in
                    switch r {
                    case .failure(let e):
                        if !retried && e.message.lowercased().contains("context") {
                            self.agentWorlds[t.tabID] = nil
                            self.agent(t, op: op, args: args, retried: true, cb)
                        } else { cb(.failure(e)) }
                    case .success(let res):
                        if let ex = res["exceptionDetails"] as? [String: Any] {
                            let desc = ((ex["exception"] as? [String: Any])?["description"] as? String) ?? (ex["text"] as? String) ?? "script error"
                            cb(.failure(GateError(message: desc.components(separatedBy: "\n").first ?? desc)))
                        } else {
                            cb(.success(((res["result"] as? [String: Any])?["value"]) ?? NSNull()))
                        }
                    }
                }
            }
            if let w = self.agentWorlds[t.tabID], w.loader == loader { evaluate(w.context); return }
            self.cdp(t, "Page.createIsolatedWorld", ["frameId": frameID, "worldName": "safarium-ai", "grantUniveralAccess": false]) { r in
                guard case .success(let res) = r, let ctx = res["executionContextId"] as? Int else {
                    if case .failure(let e) = r { cb(.failure(e)) } else { cb(.failure(GateError(message: "could not reach the page", status: 500))) }
                    return
                }
                self.agentWorlds[t.tabID] = (loader, ctx)
                evaluate(ctx)
            }
        }
    }

    private func pageAgent(_ a: Args, op: String, args: Args, _ done: @escaping Done) {
        switch webTab(a) {
        case .failure(let e): done(.failure(e))
        case .success(let (_, t)):
            agent(t, op: op, args: args) { r in
                switch r {
                case .failure(let e): done(.failure(e))
                case .success(let v):
                    if let s = v as? String { done(self.out(s, ["result": s])) }
                    else { done(self.out(Self.compactJSON(v), v)) }
                }
            }
        }
    }

    private func targetArgs(_ a: Args) -> Args {
        var x: Args = [:]
        if let v = a["ref"] { x["ref"] = Self.str(v) ?? "" }
        if let v = Self.str(a["selector"]) { x["selector"] = v }
        if let v = Self.str(a["text"]), a["ref"] == nil, a["selector"] == nil { x["text"] = v }
        return x
    }

    private static let modifierBits: [String: Int] = ["alt": 1, "option": 1, "opt": 1, "ctrl": 2, "control": 2,
                                                      "cmd": 4, "command": 4, "meta": 4, "shift": 8]

    private func click(_ a: Args, _ done: @escaping Done) {
        switch webTab(a) {
        case .failure(let e): done(.failure(e))
        case .success(let (_, t)):
            agent(t, op: "point", args: targetArgs(a)) { [weak self] r in
                guard let self else { return }
                guard case .success(let v) = r, let p = v as? [String: Any],
                      let x = p["x"] as? Double, let y = p["y"] as? Double else {
                    if case .failure(let e) = r { done(.failure(e)) } else { done(self.err("could not locate the element")) }
                    return
                }
                let mods = (Self.str(a["modifiers"]) ?? "").lowercased().split(whereSeparator: { $0 == "+" || $0 == "," })
                    .reduce(0) { $0 | (Self.modifierBits[String($1)] ?? 0) }
                let button = Self.str(a["button"]) ?? "left"
                let count = Self.bool(a["double"]) ? 2 : 1
                let urlBefore = t.currentURL
                var steps: [[String: Any]] = [["type": "mouseMoved", "x": x, "y": y, "modifiers": mods]]
                for c in 1...count {
                    steps.append(["type": "mousePressed", "x": x, "y": y, "button": button, "clickCount": c, "modifiers": mods])
                    steps.append(["type": "mouseReleased", "x": x, "y": y, "button": button, "clickCount": c, "modifiers": mods])
                }
                self.sendSequence(t, "Input.dispatchMouseEvent", steps) { e in
                    if let e { done(.failure(e)); return }
                    var msg = "clicked " + ((p["what"] as? String) ?? "element")
                    if let c = p["covered"] as? String { msg += "\nnote: that spot was covered by \(c); the click landed on it" }
                    DispatchQueue.main.asyncAfter(deadline: .now() + 0.35) {
                        if t.isLoading || t.currentURL != urlBefore {
                            self.settle(t, a, prefix: msg + "\nnavigated", done)
                        } else {
                            done(self.out(msg))
                        }
                    }
                }
            }
        }
    }

    private func hover(_ a: Args, _ done: @escaping Done) {
        switch webTab(a) {
        case .failure(let e): done(.failure(e))
        case .success(let (_, t)):
            agent(t, op: "point", args: targetArgs(a)) { [weak self] r in
                guard let self else { return }
                guard case .success(let v) = r, let p = v as? [String: Any], let x = p["x"] as? Double, let y = p["y"] as? Double else {
                    if case .failure(let e) = r { done(.failure(e)) } else { done(self.err("could not locate the element")) }
                    return
                }
                self.cdp(t, "Input.dispatchMouseEvent", ["type": "mouseMoved", "x": x, "y": y]) { r in
                    if case .failure(let e) = r { done(.failure(e)) } else { done(self.out("hovering " + ((p["what"] as? String) ?? "element"))) }
                }
            }
        }
    }

    private func type(_ a: Args, _ done: @escaping Done) {
        guard let text = Self.str(a["text"]) ?? Self.str(a["value"]) else { done(err("text= is required")); return }
        switch webTab(a) {
        case .failure(let e): done(.failure(e))
        case .success(let (_, t)):
            var target = targetArgs(a)
            target.removeValue(forKey: "text")
            if target.isEmpty && a["ref"] == nil && a["selector"] == nil {
                // No target: type into whatever has focus.
                insert(t, text, a, what: "the focused element", done)
                return
            }
            target["clear"] = Self.bool(a["clear"])
            agent(t, op: "focus", args: target) { [weak self] r in
                guard let self else { return }
                switch r {
                case .failure(let e): done(.failure(e))
                case .success(let v):
                    let p = v as? [String: Any] ?? [:]
                    self.insert(t, text, a, what: (p["what"] as? String) ?? "field", done)
                }
            }
        }
    }

    private func insert(_ t: BrowserTabEngine, _ text: String, _ a: Args, what: String, _ done: @escaping Done) {
        cdp(t, "Input.insertText", ["text": text]) { [weak self] r in
            guard let self else { return }
            if case .failure(let e) = r { done(.failure(e)); return }
            let msg = "typed \(text.count) chars into \(what)"
            if Self.bool(a["submit"]) {
                self.pressKey(t, "Enter") { e in
                    if let e { done(.failure(e)); return }
                    DispatchQueue.main.asyncAfter(deadline: .now() + 0.35) { self.settle(t, a, prefix: msg + ", pressed Enter", done) }
                }
            } else {
                done(self.out(msg))
            }
        }
    }

    private static let keyTable: [String: (code: String, vk: Int, text: String?)] = [
        "enter": ("Enter", 13, "\r"), "return": ("Enter", 13, "\r"), "tab": ("Tab", 9, "\t"), "escape": ("Escape", 27, nil),
        "esc": ("Escape", 27, nil), "backspace": ("Backspace", 8, nil), "delete": ("Delete", 46, nil),
        "arrowleft": ("ArrowLeft", 37, nil), "arrowup": ("ArrowUp", 38, nil), "arrowright": ("ArrowRight", 39, nil),
        "arrowdown": ("ArrowDown", 40, nil), "left": ("ArrowLeft", 37, nil), "up": ("ArrowUp", 38, nil),
        "right": ("ArrowRight", 39, nil), "down": ("ArrowDown", 40, nil), "home": ("Home", 36, nil), "end": ("End", 35, nil),
        "pageup": ("PageUp", 33, nil), "pagedown": ("PageDown", 34, nil), "space": (" ", 32, " "),
    ]
    /// macOS editing shortcuts only run through Chromium's command names.
    private static let macCommands: [String: String] = ["cmd+a": "selectAll", "cmd+c": "copy", "cmd+v": "paste", "cmd+x": "cut",
                                                         "cmd+z": "undo", "cmd+shift+z": "redo"]

    private func pressKey(_ t: BrowserTabEngine, _ combo: String, _ cb: @escaping (GateError?) -> Void) {
        let parts = combo.lowercased().split(separator: "+").map(String.init)
        guard let last = parts.last else { cb(GateError(message: "key= is required")); return }
        let mods = parts.dropLast().reduce(0) { $0 | (Self.modifierBits[$1] ?? 0) }
        var key: String, code: String, vk: Int, text: String?
        if let k = Self.keyTable[last] {
            key = k.code == " " ? " " : k.code; code = k.code == " " ? "Space" : k.code; vk = k.vk; text = k.text
        } else if last.count == 1, let ch = combo.last {
            key = String(ch); let up = key.uppercased()
            code = up.first!.isLetter ? "Key" + up : (up.first!.isNumber ? "Digit" + up : key)
            vk = Int(up.unicodeScalars.first!.value); text = mods & ~8 == 0 ? key : nil
        } else {
            cb(GateError(message: "unknown key \(combo)")); return
        }
        let normalized = parts.joined(separator: "+")
        var down: [String: Any] = ["type": text == nil ? "rawKeyDown" : "keyDown", "key": key, "code": code,
                                   "windowsVirtualKeyCode": vk, "nativeVirtualKeyCode": vk, "modifiers": mods]
        if let text { down["text"] = text; down["unmodifiedText"] = text }
        if let command = Self.macCommands[normalized] { down["commands"] = [command] }
        let up: [String: Any] = ["type": "keyUp", "key": key, "code": code, "windowsVirtualKeyCode": vk, "nativeVirtualKeyCode": vk, "modifiers": mods]
        sendSequence(t, "Input.dispatchKeyEvent", [down, up], cb)
    }

    private func key(_ a: Args, _ done: @escaping Done) {
        guard let k = Self.str(a["key"]) ?? Self.str(a["keys"]) else { done(err("key= is required (Enter, Tab, Escape, ArrowDown, cmd+a …)")); return }
        switch webTab(a) {
        case .failure(let e): done(.failure(e))
        case .success(let (_, t)):
            let before = t.currentURL
            pressKey(t, k) { [weak self] e in
                guard let self else { return }
                if let e { done(.failure(e)); return }
                DispatchQueue.main.asyncAfter(deadline: .now() + 0.3) {
                    if t.isLoading || t.currentURL != before { self.settle(t, a, prefix: "pressed \(k)", done) }
                    else { done(self.out("pressed \(k)")) }
                }
            }
        }
    }

    private func sendSequence(_ t: BrowserTabEngine, _ method: String, _ steps: [[String: Any]], _ cb: @escaping (GateError?) -> Void) {
        guard let first = steps.first else { cb(nil); return }
        cdp(t, method, first) { [weak self] r in
            if case .failure(let e) = r { cb(e); return }
            self?.sendSequence(t, method, Array(steps.dropFirst()), cb)
        }
    }

    private func wait(_ a: Args, _ done: @escaping Done) {
        switch webTab(a) {
        case .failure(let e): done(.failure(e))
        case .success(let (_, t)):
            let kind = Self.str(a["for"]) ?? (a["selector"] != nil ? "selector" : (a["text"] != nil ? "text" : "load"))
            if kind == "load" { settle(t, a, prefix: "loaded \(shortID(t))", done); return }
            var probe: Args = [:]
            let value = Self.str(a["value"]) ?? Self.str(a[kind]) ?? ""
            if kind == "selector" { probe["selector"] = value } else { probe["text"] = value }
            let timeout = Self.double(a["timeout"]) ?? 10
            let start = Date()
            func poll() {
                agent(t, op: "probe", args: probe) { [weak self] r in
                    guard let self else { return }
                    if case .success(let v) = r, (v as? Bool) == true {
                        done(self.out("found \(kind) \(value) after \(String(format: "%.1f", Date().timeIntervalSince(start)))s")); return
                    }
                    if Date().timeIntervalSince(start) > timeout {
                        done(self.err("timed out after \(Int(timeout))s waiting for \(kind) \(value)", 408)); return
                    }
                    DispatchQueue.main.asyncAfter(deadline: .now() + 0.3, execute: poll)
                }
            }
            poll()
        }
    }

    private func eval(_ a: Args, _ done: @escaping Done) {
        guard AIGateStore.shared.allowPageScripts else { done(err("running scripts in pages is turned off in Settings > AI", 403)); return }
        guard var js = Self.str(a["js"]) ?? Self.str(a["script"]) ?? Self.str(a["code"]), !js.isEmpty else { done(err("js= is required")); return }
        let trimmed = js.trimmingCharacters(in: .whitespacesAndNewlines)
        if !trimmed.contains("return") && !trimmed.contains(";") && !trimmed.contains("\n") { js = "return (\(trimmed))" }
        switch webTab(a) {
        case .failure(let e): done(.failure(e))
        case .success(let (_, t)):
            cdp(t, "Runtime.evaluate", ["expression": "(async () => {\n\(js)\n})()", "returnByValue": true,
                                        "awaitPromise": true, "userGesture": true], timeout: Self.double(a["timeout"]) ?? 20) { [weak self] r in
                guard let self else { return }
                switch r {
                case .failure(let e): done(.failure(e))
                case .success(let res):
                    if let ex = res["exceptionDetails"] as? [String: Any] {
                        let desc = ((ex["exception"] as? [String: Any])?["description"] as? String) ?? (ex["text"] as? String) ?? "script error"
                        done(self.err(String(desc.prefix(2000))))
                        return
                    }
                    let result = res["result"] as? [String: Any] ?? [:]
                    let value = result["value"] ?? (result["type"] as? String == "undefined" ? "undefined" : NSNull())
                    var text = (value as? String) ?? Self.compactJSON(value)
                    // Scripts can read any field; strip what password / card fields hold before it leaves the browser.
                    self.agent(t, op: "secrets", args: [:]) { r in
                        if case .success(let v) = r, let secrets = v as? [String] {
                            for sec in secrets.sorted(by: { $0.count > $1.count }) {
                                text = text.replacingOccurrences(of: sec, with: "(hidden)")
                            }
                            let redacted = secrets.contains { (value as? String)?.contains($0) == true || Self.compactJSON(value).contains($0) }
                            done(self.out(String(text.prefix(40000)), ["result": redacted ? text : value]))
                        } else {
                            done(self.err("could not check the result for private data; not returned", 500))
                        }
                    }
                }
            }
        }
    }

    private func screenshot(_ a: Args, _ done: @escaping Done) {
        switch webTab(a) {
        case .failure(let e): done(.failure(e))
        case .success(let (_, t)):
            // Never pass clip/scale to Page.captureScreenshot (it can leave the tab at device-emulation scale).
            cdp(t, "Page.captureScreenshot", ["format": "jpeg", "quality": 80], timeout: 15) { [weak self] r in
                guard let self else { return }
                guard case .success(let res) = r, let b64 = res["data"] as? String, let data = Data(base64Encoded: b64),
                      let image = NSImage(data: data), let rep = image.representations.first else {
                    if case .failure(let e) = r { done(.failure(GateError(message: e.message + " (is the tab on screen? activate it)", status: 409))) }
                    else { done(self.err("screenshot failed", 500)) }
                    return
                }
                let maxW = CGFloat(Self.int(a["width"]) ?? 1280)
                let pxW = CGFloat(rep.pixelsWide), pxH = CGFloat(rep.pixelsHigh)
                let scale = min(1, maxW / max(1, pxW))
                let outW = Int(pxW * scale), outH = Int(pxH * scale)
                guard let bitmap = NSBitmapImageRep(bitmapDataPlanes: nil, pixelsWide: outW, pixelsHigh: outH, bitsPerSample: 8,
                                                    samplesPerPixel: 4, hasAlpha: true, isPlanar: false, colorSpaceName: .deviceRGB,
                                                    bytesPerRow: 0, bitsPerPixel: 0) else { done(self.err("screenshot failed", 500)); return }
                NSGraphicsContext.saveGraphicsState()
                NSGraphicsContext.current = NSGraphicsContext(bitmapImageRep: bitmap)
                NSGraphicsContext.current?.imageInterpolation = .high
                image.draw(in: NSRect(x: 0, y: 0, width: outW, height: outH))
                NSGraphicsContext.restoreGraphicsState()
                guard let jpeg = bitmap.representation(using: .jpeg, properties: [.compressionFactor: 0.72]) else {
                    done(self.err("screenshot encode failed", 500)); return
                }
                let dir = self.directory.appendingPathComponent("shots", isDirectory: true)
                try? FileManager.default.createDirectory(at: dir, withIntermediateDirectories: true)
                self.pruneShots(dir)
                let file = dir.appendingPathComponent("\(self.shortID(t))-\(Int(Date().timeIntervalSince1970 * 1000)).jpg")
                do { try jpeg.write(to: file) } catch { done(self.err("could not save screenshot", 500)); return }
                done(self.out("\(file.path) (\(outW)x\(outH))", ["path": file.path, "width": outW, "height": outH]))
            }
        }
    }

    private func pruneShots(_ dir: URL) {
        let fm = FileManager.default
        guard let files = try? fm.contentsOfDirectory(at: dir, includingPropertiesForKeys: [.contentModificationDateKey]) else { return }
        let sorted = files.sorted {
            let d0 = (try? $0.resourceValues(forKeys: [.contentModificationDateKey]).contentModificationDate) ?? .distantPast
            let d1 = (try? $1.resourceValues(forKeys: [.contentModificationDateKey]).contentModificationDate) ?? .distantPast
            return d0 > d1
        }
        for f in sorted.dropFirst(30) { try? fm.removeItem(at: f) }
    }

    // MARK: Helpers

    private static func str(_ v: Any?) -> String? {
        switch v {
        case let s as String: return s
        case let n as NSNumber: return n.stringValue
        default: return nil
        }
    }
    private static func bool(_ v: Any?) -> Bool {
        if let b = v as? Bool { return b }
        guard let s = str(v)?.lowercased() else { return false }
        return ["1", "true", "yes", "on"].contains(s)
    }
    private static func int(_ v: Any?) -> Int? { (v as? Int) ?? str(v).flatMap { Int($0) } }
    private static func double(_ v: Any?) -> Double? { (v as? Double) ?? str(v).flatMap { Double($0) } }
    private static func url(_ v: Any?) -> URL? {
        guard var s = str(v)?.trimmingCharacters(in: .whitespaces), !s.isEmpty else { return nil }
        if !s.contains("://") && !s.hasPrefix("about:") && !s.hasPrefix("data:") { s = "https://" + s }
        guard let u = URL(string: s), let scheme = u.scheme?.lowercased(),
              ["http", "https", "about", "data", "file"].contains(scheme) else { return nil }
        return u
    }
    private static func displayURL(_ t: BrowserTabEngine) -> String {
        if t.isStartPage { return "Start Page" }
        if t.isHistoryPage { return "History" }
        guard let u = t.currentURL else { return "about:blank" }
        if u.scheme == "chrome-extension" { return "extension page" }
        return String(u.absoluteString.prefix(160))
    }
    private static func compactJSON(_ v: Any) -> String {
        if v is NSNull { return "null" }
        if JSONSerialization.isValidJSONObject(v), let d = try? JSONSerialization.data(withJSONObject: v, options: [.sortedKeys]) {
            return String(decoding: d, as: UTF8.self)
        }
        if let d = try? JSONSerialization.data(withJSONObject: [v]), let s = String(data: d, encoding: .utf8) {
            return String(s.dropFirst().dropLast())
        }
        return String(describing: v)
    }

    // MARK: Manual

    func manual() -> String {
        let sock = socketPath.isEmpty ? directory.appendingPathComponent("gate.sock").path : socketPath
        let http = tcpPort != 0 ? "http://127.0.0.1:\(tcpPort)" : "(off)"
        return """
        # Safarium AI gate
        Control the user's Safarium browser: tabs, windows, and the web pages in them (real clicks and typing).
        Replies are short plain text (add format=json for JSON). Unix socket: \(sock)   HTTP: \(http)
        Every request to /v1/* needs the header `X-Safarium-AI: 1`.

        ## Quick start (shell)
            \(cliPath) tabs            # connects on first use; the user approves once in a popup
            SAFARIUM_AI_NAME="Your AI name" \(cliPath) snapshot
        MCP (stdio): python3 \(mcpPath)

        ## Raw HTTP
            curl -s --unix-socket '\(sock)' -H 'X-Safarium-AI: 1' 'http://safarium/v1/connect?name=Your%20AI'
            → first line `token <TOKEN>` (waits until the user answers). Then add `Authorization: Bearer <TOKEN>`.
        Args go in the query string or a JSON body. `tab` defaults to the front window's active tab.

        ## Commands (/v1/<command>)
        tabs                                list windows (w1…) and tabs (t1…; * = active)
        open url= [background=1] [window=w1]       new tab; waits for the page to load
        navigate url= [tab=]                load a URL in a tab
        back | forward | reload | stop | close | activate   [tab=]
        snapshot [tab=] [all=1] [max=6000]  visible interactive elements: [ref] role "name" (+ headings)
        text [tab=] [main=1] [selector=] [grep=word] [offset=] [max=6000]   readable page text
        click ref=|selector=|text=  [double=1] [button=right] [modifiers=cmd+shift]
        type ref=|selector= text= [clear=1] [submit=1]     (no target: types into the focused field)
        key key=Enter|Tab|Escape|ArrowDown|cmd+a …        select ref= value=        hover ref=
        scroll [dy=600 | pages=1 | to=top|bottom | ref=]
        wait [for=load|text|selector] [value=] [timeout=10]
        eval js='return document.title'     run JavaScript in the page (await allowed; result as JSON)
        screenshot [tab=] [width=1280]      saves a JPEG and returns its path
        zoom factor=1.25 | newwindow [url=] [private=1] | closewindow window=w2 | whoami | disconnect

        ## Tips
        snapshot → act on [ref] → snapshot again; refs stay valid while the page lives. Use text grep= to find
        things cheaply. Prefer snapshot/text over screenshot. Clicks and keys are real input events.

        ## Privacy
        Never returned: password, card and one-time-code field values, extension pages and their data, cookies,
        saved logins. Private windows only if the user allows it (Settings > AI). The user can revoke access anytime.
        """
    }
}
