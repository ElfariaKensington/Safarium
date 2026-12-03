// axdump.swift — Precision AXUIElement geometry inspector, window placer, event driver, and high-rate motion sampler.
// Build: swiftc -O scripts/safari-audit/axdump.swift -o scripts/safari-audit/.axdump
// Usage:
//   .axdump tree <AppName> [winIndex]           — dump full AX tree with window-relative & screen frames (JSON)
//   .axdump windows <AppName>                   — list all CG windows + AX windows (JSON)
//   .axdump setframe <AppName> <x> <y> <w> <h>  — move/resize front window precisely
//   .axdump activate <AppName>                  — bring app to front
//   .axdump menu <AppName> <Menu> <Item> [Sub]  — press menu item via AX
//   .axdump menus <AppName> [MenuName]          — list menu bar items (and submenu items if MenuName given)
//   .axdump key <keycode> [cmd,shift,opt,ctrl]  — post HID key event
//   .axdump click <x> <y> [right|double]        — post mouse click at screen pt (x,y)
//   .axdump move <x> <y> [durationMs]           — move mouse cursor (optionally smooth ramp)
//   .axdump drag <x1> <y1> <x2> <y2> <ms>       — drag from (x1,y1) to (x2,y2)
//   .axdump poll <AppName> <secs> <intervalMs>  — poll AX frames of toolbar/tabs/sidebar/popovers at high rate
import AppKit
import ApplicationServices
import CoreGraphics
import Foundation

func jsonOut(_ obj: Any) {
    let data = try! JSONSerialization.data(withJSONObject: obj, options: [.sortedKeys])
    print(String(data: data, encoding: .utf8)!)
}

func fail(_ msg: String) -> Never {
    jsonOut(["error": msg])
    exit(1)
}

func findApp(_ name: String) -> NSRunningApplication {
    if let pid = pid_t(name), let byPid = NSRunningApplication(processIdentifier: pid) {
        return byPid
    }
    let apps = NSWorkspace.shared.runningApplications
    if let exact = apps.first(where: { $0.localizedName == name || $0.bundleIdentifier == name }) {
        return exact
    }
    if let partial = apps.first(where: { ($0.localizedName ?? "").localizedCaseInsensitiveContains(name) }) {
        return partial
    }
    fail("App not running: \(name)")
}

func axAttr(_ el: AXUIElement, _ key: String) -> AnyObject? {
    var val: AnyObject?
    let err = AXUIElementCopyAttributeValue(el, key as CFString, &val)
    return err == .success ? val : nil
}

func axPoint(_ el: AXUIElement, _ key: String) -> CGPoint? {
    guard let val = axAttr(el, key), CFGetTypeID(val) == AXValueGetTypeID() else { return nil }
    var p = CGPoint.zero
    if AXValueGetValue(val as! AXValue, .cgPoint, &p) { return p }
    return nil
}

func axSize(_ el: AXUIElement, _ key: String) -> CGSize? {
    guard let val = axAttr(el, key), CFGetTypeID(val) == AXValueGetTypeID() else { return nil }
    var s = CGSize.zero
    if AXValueGetValue(val as! AXValue, .cgSize, &s) { return s }
    return nil
}

func axFrame(_ el: AXUIElement) -> CGRect? {
    guard let p = axPoint(el, kAXPositionAttribute), let s = axSize(el, kAXSizeAttribute) else { return nil }
    return CGRect(origin: p, size: s)
}

func axString(_ el: AXUIElement, _ key: String) -> String? {
    axAttr(el, key) as? String
}

func axBool(_ el: AXUIElement, _ key: String) -> Bool? {
    (axAttr(el, key) as? NSNumber)?.boolValue
}

func cgWindows(pid: pid_t) -> [[String: Any]] {
    let list = CGWindowListCopyWindowInfo([.optionAll, .excludeDesktopElements], kCGNullWindowID) as? [[String: Any]] ?? []
    return list.compactMap { w in
        guard (w[kCGWindowOwnerPID as String] as? Int) == Int(pid),
              let b = w[kCGWindowBounds as String] as? [String: Double] else { return nil }
        return [
            "id": w[kCGWindowNumber as String] as? Int ?? 0,
            "layer": w[kCGWindowLayer as String] as? Int ?? 0,
            "name": w[kCGWindowName as String] as? String ?? "",
            "onscreen": w[kCGWindowIsOnscreen as String] as? Bool ?? false,
            "alpha": w[kCGWindowAlpha as String] as? Double ?? 1.0,
            "x": b["X"] ?? 0, "y": b["Y"] ?? 0,
            "w": b["Width"] ?? 0, "h": b["Height"] ?? 0
        ]
    }
}

func round1(_ v: CGFloat) -> Double {
    (Double(v) * 100.0).rounded() / 100.0
}

func dumpNode(_ el: AXUIElement, winOrigin: CGPoint, depth: Int, maxDepth: Int, skipWebArea: Bool) -> [String: Any] {
    let role = axString(el, kAXRoleAttribute) ?? ""
    let subrole = axString(el, kAXSubroleAttribute) ?? ""
    let ident = axString(el, kAXIdentifierAttribute) ?? ""
    let title = axString(el, kAXTitleAttribute) ?? ""
    let desc = axString(el, kAXDescriptionAttribute) ?? ""
    let help = axString(el, kAXHelpAttribute) ?? ""
    let roleDesc = axString(el, kAXRoleDescriptionAttribute) ?? ""
    let enabled = axBool(el, kAXEnabledAttribute)
    let focused = axBool(el, kAXFocusedAttribute)
    let selected = axBool(el, kAXSelectedAttribute)

    var node: [String: Any] = ["depth": depth, "role": role]
    if !subrole.isEmpty { node["subrole"] = subrole }
    if !ident.isEmpty { node["id"] = ident }
    if !title.isEmpty { node["title"] = String(title.prefix(80)) }
    if !desc.isEmpty { node["desc"] = String(desc.prefix(80)) }
    if !help.isEmpty { node["help"] = String(help.prefix(80)) }
    if !roleDesc.isEmpty { node["roleDesc"] = roleDesc }
    if let e = enabled, !e { node["enabled"] = false }
    if let f = focused, f { node["focused"] = true }
    if let s = selected, s { node["selected"] = true }
    if let valStr = axAttr(el, kAXValueAttribute) as? String, !valStr.isEmpty {
        node["value"] = String(valStr.prefix(80))
    } else if let valNum = axAttr(el, kAXValueAttribute) as? NSNumber {
        node["value"] = valNum
    }

    if let f = axFrame(el) {
        node["rel"] = [
            "x": round1(f.origin.x - winOrigin.x),
            "y": round1(f.origin.y - winOrigin.y),
            "w": round1(f.size.width),
            "h": round1(f.size.height)
        ]
        node["abs"] = [
            "x": round1(f.origin.x),
            "y": round1(f.origin.y),
            "w": round1(f.size.width),
            "h": round1(f.size.height)
        ]
    }

    if depth < maxDepth && !(skipWebArea && role == "AXWebArea") {
        let kids = axAttr(el, kAXChildrenAttribute) as? [AXUIElement] ?? []
        if !kids.isEmpty {
            node["children"] = kids.map { dumpNode($0, winOrigin: winOrigin, depth: depth + 1, maxDepth: maxDepth, skipWebArea: skipWebArea) }
        }
    }
    return node
}

func flattenChrome(_ el: AXUIElement, winOrigin: CGPoint, depth: Int, out: inout [[String: Any]]) {
    let role = axString(el, kAXRoleAttribute) ?? ""
    if role == "AXWebArea" || depth > 10 { return }
    let subrole = axString(el, kAXSubroleAttribute) ?? ""
    let ident = axString(el, kAXIdentifierAttribute) ?? ""
    let title = axString(el, kAXTitleAttribute) ?? ""
    let desc = axString(el, kAXDescriptionAttribute) ?? ""
    if let f = axFrame(el) {
        var entry: [String: Any] = [
            "d": depth, "r": role,
            "x": round1(f.origin.x - winOrigin.x),
            "y": round1(f.origin.y - winOrigin.y),
            "w": round1(f.size.width),
            "h": round1(f.size.height)
        ]
        if !subrole.isEmpty { entry["sr"] = subrole }
        if !ident.isEmpty { entry["id"] = ident }
        if !title.isEmpty { entry["t"] = String(title.prefix(40)) }
        if !desc.isEmpty { entry["desc"] = String(desc.prefix(40)) }
        if let v = axAttr(el, kAXValueAttribute) as? NSNumber { entry["v"] = v }
        if let e = axBool(el, kAXEnabledAttribute), !e { entry["en"] = false }
        out.append(entry)
    }
    let kids = axAttr(el, kAXChildrenAttribute) as? [AXUIElement] ?? []
    for k in kids { flattenChrome(k, winOrigin: winOrigin, depth: depth + 1, out: &out) }
}

func parseFlags(_ s: String) -> CGEventFlags {
    var f: CGEventFlags = []
    for part in s.split(separator: ",") {
        switch part.lowercased() {
        case "cmd", "command": f.insert(.maskCommand)
        case "shift": f.insert(.maskShift)
        case "opt", "alt", "option": f.insert(.maskAlternate)
        case "ctrl", "control": f.insert(.maskControl)
        default: break
        }
    }
    return f
}

let args = CommandLine.arguments
guard args.count >= 2 else { fail("missing subcommand") }

switch args[1] {
case "windows":
    guard args.count >= 3 else { fail("usage: windows <AppName>") }
    let app = findApp(args[2])
    let axApp = AXUIElementCreateApplication(app.processIdentifier)
    let axWins = (axAttr(axApp, kAXWindowsAttribute) as? [AXUIElement] ?? []).enumerated().map { (i, w) -> [String: Any] in
        var info: [String: Any] = [
            "index": i,
            "title": axString(w, kAXTitleAttribute) ?? "",
            "subrole": axString(w, kAXSubroleAttribute) ?? "",
            "main": axBool(w, kAXMainAttribute) ?? false
        ]
        if let f = axFrame(w) {
            info["x"] = round1(f.origin.x); info["y"] = round1(f.origin.y)
            info["w"] = round1(f.size.width); info["h"] = round1(f.size.height)
        }
        return info
    }
    jsonOut(["pid": app.processIdentifier, "cg": cgWindows(pid: app.processIdentifier), "ax": axWins])

case "tree":
    guard args.count >= 3 else { fail("usage: tree <AppName> [winIndex] [maxDepth]") }
    let app = findApp(args[2])
    let winIdx = args.count > 3 ? (Int(args[3]) ?? 0) : 0
    let maxDepth = args.count > 4 ? (Int(args[4]) ?? 14) : 14
    let axApp = AXUIElementCreateApplication(app.processIdentifier)
    let wins = axAttr(axApp, kAXWindowsAttribute) as? [AXUIElement] ?? []
    guard winIdx < wins.count else { fail("window index \(winIdx) out of range (\(wins.count))") }
    let win = wins[winIdx]
    let wf = axFrame(win) ?? .zero
    let tree = dumpNode(win, winOrigin: wf.origin, depth: 0, maxDepth: maxDepth, skipWebArea: true)
    // Also dump any popovers/sheets/extra windows (e.g., address bar popover, hover preview)
    var extras: [[String: Any]] = []
    for (i, w) in wins.enumerated() where i != winIdx {
        let f = axFrame(w) ?? .zero
        extras.append([
            "index": i,
            "title": axString(w, kAXTitleAttribute) ?? "",
            "subrole": axString(w, kAXSubroleAttribute) ?? "",
            "relToMain": [
                "x": round1(f.origin.x - wf.origin.x),
                "y": round1(f.origin.y - wf.origin.y),
                "w": round1(f.size.width),
                "h": round1(f.size.height)
            ]
        ])
    }
    jsonOut(["pid": app.processIdentifier, "winFrame": ["x": wf.origin.x, "y": wf.origin.y, "w": wf.size.width, "h": wf.size.height], "tree": tree, "otherWindows": extras])

case "setframe":
    guard args.count >= 7 else { fail("usage: setframe <AppName> <x> <y> <w> <h>") }
    let app = findApp(args[2])
    let axApp = AXUIElementCreateApplication(app.processIdentifier)
    let wins = axAttr(axApp, kAXWindowsAttribute) as? [AXUIElement] ?? []
    guard let win = wins.first else { fail("no window") }
    var pos = CGPoint(x: Double(args[3])!, y: Double(args[4])!)
    var size = CGSize(width: Double(args[5])!, height: Double(args[6])!)
    let posVal = AXValueCreate(.cgPoint, &pos)!
    let sizeVal = AXValueCreate(.cgSize, &size)!
    AXUIElementSetAttributeValue(win, kAXPositionAttribute as CFString, posVal)
    AXUIElementSetAttributeValue(win, kAXSizeAttribute as CFString, sizeVal)
    AXUIElementSetAttributeValue(win, kAXPositionAttribute as CFString, posVal)
    usleep(80_000)
    let actual = axFrame(win) ?? .zero
    jsonOut(["x": actual.origin.x, "y": actual.origin.y, "w": actual.size.width, "h": actual.size.height])

case "activate":
    guard args.count >= 3 else { fail("usage: activate <AppName>") }
    let app = findApp(args[2])
    let ok = app.activate(options: [.activateAllWindows])
    jsonOut(["activated": ok, "pid": app.processIdentifier])

case "menus":
    guard args.count >= 3 else { fail("usage: menus <AppName> [MenuName]") }
    let app = findApp(args[2])
    let axApp = AXUIElementCreateApplication(app.processIdentifier)
    guard let bar = axAttr(axApp, kAXMenuBarAttribute) else { fail("no menu bar") }
    let topItems = axAttr(bar as! AXUIElement, kAXChildrenAttribute) as? [AXUIElement] ?? []
    if args.count >= 4 {
        let target = args[3]
        guard let top = topItems.first(where: { axString($0, kAXTitleAttribute) == target }) else { fail("no menu \(target)") }
        let submenus = axAttr(top, kAXChildrenAttribute) as? [AXUIElement] ?? []
        var list: [[String: Any]] = []
        for sm in submenus {
            for item in axAttr(sm, kAXChildrenAttribute) as? [AXUIElement] ?? [] {
                let t = axString(item, kAXTitleAttribute) ?? ""
                if !t.isEmpty {
                    var d: [String: Any] = ["title": t, "enabled": axBool(item, kAXEnabledAttribute) ?? true]
                    if let cmd = axString(item, "AXMenuItemCmdChar"), !cmd.isEmpty { d["cmd"] = cmd }
                    if let mark = axString(item, "AXMenuItemMarkChar"), !mark.isEmpty { d["mark"] = mark }
                    list.append(d)
                }
            }
        }
        jsonOut(["menu": target, "items": list])
    } else {
        jsonOut(["menus": topItems.compactMap { axString($0, kAXTitleAttribute) }])
    }

case "menu":
    guard args.count >= 5 else { fail("usage: menu <AppName> <Menu> <Item> [SubItem]") }
    let app = findApp(args[2])
    let axApp = AXUIElementCreateApplication(app.processIdentifier)
    guard let bar = axAttr(axApp, kAXMenuBarAttribute) else { fail("no menu bar") }
    let topItems = axAttr(bar as! AXUIElement, kAXChildrenAttribute) as? [AXUIElement] ?? []
    guard let top = topItems.first(where: { axString($0, kAXTitleAttribute) == args[3] }) else { fail("no menu \(args[3])") }
    let sm = (axAttr(top, kAXChildrenAttribute) as? [AXUIElement] ?? []).first
    let items = sm.flatMap { axAttr($0, kAXChildrenAttribute) as? [AXUIElement] } ?? []
    guard let item = items.first(where: { (axString($0, kAXTitleAttribute) ?? "") == args[4] }) ??
                     items.first(where: { (axString($0, kAXTitleAttribute) ?? "").localizedCaseInsensitiveContains(args[4]) }) else {
        fail("no item \(args[4])")
    }
    var targetEl = item
    if args.count >= 6 {
        let subSM = (axAttr(item, kAXChildrenAttribute) as? [AXUIElement] ?? []).first
        let subItems = subSM.flatMap { axAttr($0, kAXChildrenAttribute) as? [AXUIElement] } ?? []
        guard let sub = subItems.first(where: { (axString($0, kAXTitleAttribute) ?? "").localizedCaseInsensitiveContains(args[5]) }) else {
            fail("no subitem \(args[5])")
        }
        targetEl = sub
    }
    let err = AXUIElementPerformAction(targetEl, kAXPressAction as CFString)
    jsonOut(["pressed": axString(targetEl, kAXTitleAttribute) ?? args[4], "status": err.rawValue])

case "key":
    guard args.count >= 3 else { fail("usage: key <keycode> [flags]") }
    let code = CGKeyCode(Int(args[2])!)
    let flags = args.count > 3 ? parseFlags(args[3]) : []
    let src = CGEventSource(stateID: .hidSystemState)
    let down = CGEvent(keyboardEventSource: src, virtualKey: code, keyDown: true)!
    let up = CGEvent(keyboardEventSource: src, virtualKey: code, keyDown: false)!
    down.flags = flags; up.flags = flags
    down.post(tap: .cghidEventTap)
    usleep(20_000)
    up.post(tap: .cghidEventTap)
    jsonOut(["key": Int(code)])

case "type":
    guard args.count >= 3 else { fail("usage: type <text>") }
    let text = args[2]
    let src = CGEventSource(stateID: .hidSystemState)
    for u in text.utf16 {
        var ch = u
        let down = CGEvent(keyboardEventSource: src, virtualKey: 0, keyDown: true)!
        let up = CGEvent(keyboardEventSource: src, virtualKey: 0, keyDown: false)!
        down.keyboardSetUnicodeString(stringLength: 1, unicodeString: &ch)
        up.keyboardSetUnicodeString(stringLength: 1, unicodeString: &ch)
        down.post(tap: .cghidEventTap)
        up.post(tap: .cghidEventTap)
        usleep(12_000)
    }
    jsonOut(["typed": text])

case "move":
    guard args.count >= 4 else { fail("usage: move <x> <y> [durationMs]") }
    let tx = Double(args[2])!, ty = Double(args[3])!
    let durMs = args.count > 4 ? (Int(args[4]) ?? 0) : 0
    let src = CGEventSource(stateID: .hidSystemState)
    if durMs <= 0 {
        let ev = CGEvent(mouseEventSource: src, mouseType: .mouseMoved, mouseCursorPosition: CGPoint(x: tx, y: ty), mouseButton: .left)!
        ev.post(tap: .cghidEventTap)
    } else {
        let start = CGEvent(source: nil)?.location ?? CGPoint(x: tx, y: ty)
        let steps = max(4, durMs / 8)
        for i in 1...steps {
            let t = Double(i) / Double(steps)
            let p = CGPoint(x: start.x + (tx - start.x) * t, y: start.y + (ty - start.y) * t)
            CGEvent(mouseEventSource: src, mouseType: .mouseMoved, mouseCursorPosition: p, mouseButton: .left)?.post(tap: .cghidEventTap)
            usleep(UInt32((durMs * 1000) / steps))
        }
    }
    jsonOut(["moved": [tx, ty]])

case "click":
    guard args.count >= 4 else { fail("usage: click <x> <y> [right|double]") }
    let p = CGPoint(x: Double(args[2])!, y: Double(args[3])!)
    let mode = args.count > 4 ? args[4] : "left"
    let src = CGEventSource(stateID: .hidSystemState)
    CGEvent(mouseEventSource: src, mouseType: .mouseMoved, mouseCursorPosition: p, mouseButton: .left)?.post(tap: .cghidEventTap)
    usleep(20_000)
    if mode == "right" {
        CGEvent(mouseEventSource: src, mouseType: .rightMouseDown, mouseCursorPosition: p, mouseButton: .right)?.post(tap: .cghidEventTap)
        usleep(25_000)
        CGEvent(mouseEventSource: src, mouseType: .rightMouseUp, mouseCursorPosition: p, mouseButton: .right)?.post(tap: .cghidEventTap)
    } else {
        let count = mode == "double" ? 2 : 1
        for c in 1...count {
            let d = CGEvent(mouseEventSource: src, mouseType: .leftMouseDown, mouseCursorPosition: p, mouseButton: .left)!
            let u = CGEvent(mouseEventSource: src, mouseType: .leftMouseUp, mouseCursorPosition: p, mouseButton: .left)!
            d.setIntegerValueField(.mouseEventClickState, value: Int64(c))
            u.setIntegerValueField(.mouseEventClickState, value: Int64(c))
            d.post(tap: .cghidEventTap)
            usleep(25_000)
            u.post(tap: .cghidEventTap)
            if c < count { usleep(35_000) }
        }
    }
    jsonOut(["clicked": [p.x, p.y], "mode": mode])

case "poll":
    guard args.count >= 5 else { fail("usage: poll <AppName> <secs> <intervalMs>") }
    let app = findApp(args[2])
    let secs = Double(args[3])!
    let intervalUs = UInt32(max(4, Int(args[4])!) * 1000)
    let axApp = AXUIElementCreateApplication(app.processIdentifier)
    let t0 = CFAbsoluteTimeGetCurrent()
    var samples: [[String: Any]] = []
    while true {
        let now = CFAbsoluteTimeGetCurrent() - t0
        if now >= secs { break }
        if let wins = axAttr(axApp, kAXWindowsAttribute) as? [AXUIElement], let win = wins.first {
            let wf = axFrame(win) ?? .zero
            var items: [[String: Any]] = []
            flattenChrome(win, winOrigin: wf.origin, depth: 0, out: &items)
            samples.append(["t": (now * 10000).rounded() / 10000, "win": [wf.origin.x, wf.origin.y, wf.size.width, wf.size.height], "n": items.count, "items": items])
        }
        usleep(intervalUs)
    }
    jsonOut(["samples": samples])

default:
    fail("unknown command \(args[1])")
}
