// Window ids / pid-targeted quit for the sweep. Built by run.sh into .bin/winhelper.
//   windows <pid> | main <pid> | quit <pid> [timeoutSec] | running <bundleId> | menu <pid> <menu> <item>  -> one JSON line
import AppKit
import CoreGraphics
func out(_ o: Any) { let d = try! JSONSerialization.data(withJSONObject: o); print(String(data: d, encoding: .utf8)!) }
func fail(_ m: String) -> Never { out(["error": m]); exit(1) }
let a = CommandLine.arguments
guard a.count >= 3 else { fail("usage: windows|main|quit <pid> | running <bundleId>") }
func wins(_ pid: Int) -> [[String: Any]] {
  let list = CGWindowListCopyWindowInfo([.optionAll, .excludeDesktopElements], kCGNullWindowID) as? [[String: Any]] ?? []
  return list.compactMap { w in
    guard (w[kCGWindowOwnerPID as String] as? Int) == pid, (w[kCGWindowLayer as String] as? Int) == 0,
          let b = w[kCGWindowBounds as String] as? [String: Double] else { return nil }
    return ["id": w[kCGWindowNumber as String] as? Int ?? 0, "name": w[kCGWindowName as String] as? String ?? "",
            "onscreen": w[kCGWindowIsOnscreen as String] as? Bool ?? false, "x": b["X"] ?? 0, "y": b["Y"] ?? 0,
            "w": b["Width"] ?? 0, "h": b["Height"] ?? 0, "alpha": w[kCGWindowAlpha as String] as? Double ?? 1]
  }.sorted { ($0["w"] as! Double) * ($0["h"] as! Double) > ($1["w"] as! Double) * ($1["h"] as! Double) }
}
switch a[1] {
case "windows": out(["windows": wins(Int(a[2]) ?? -1)])
case "main":
  guard let w = wins(Int(a[2]) ?? -1).first(where: { ($0["onscreen"] as! Bool) && ($0["w"] as! Double) >= 300 && ($0["h"] as! Double) >= 200 }) else { fail("no onscreen window") }
  out(["id": w["id"]!, "w": w["w"]!, "h": w["h"]!])
case "running": out(["pids": NSRunningApplication.runningApplications(withBundleIdentifier: a[2]).map { Int($0.processIdentifier) }])
case "quit":
  let pid = pid_t(Int(a[2]) ?? -1), timeout = a.count > 3 ? Double(a[3]) ?? 15 : 15
  guard let app = NSRunningApplication(processIdentifier: pid) else { out(["quit": "notrunning"]); exit(0) }
  let gone = { app.isTerminated || kill(pid, 0) != 0 }
  _ = app.terminate()
  var t = 0.0
  while !gone() && t < timeout { RunLoop.current.run(until: Date().addingTimeInterval(0.2)); t += 0.2 }
  if gone() { out(["quit": "clean"]); exit(0) }
  _ = app.forceTerminate(); t = 0
  while !gone() && t < 3 { RunLoop.current.run(until: Date().addingTimeInterval(0.2)); t += 0.2 }
  out(["quit": "forced"])
case "menu":  // menu <pid> <Top Menu> <Item Title>: AXPress a menu item without activating the app
  guard a.count >= 5 else { fail("usage: menu <pid> <menu> <item>") }
  let app = AXUIElementCreateApplication(pid_t(Int(a[2]) ?? -1))
  func attr(_ e: AXUIElement, _ k: String) -> AnyObject? { var v: AnyObject?; AXUIElementCopyAttributeValue(e, k as CFString, &v); return v }
  func kids(_ e: AXUIElement) -> [AXUIElement] { attr(e, kAXChildrenAttribute) as? [AXUIElement] ?? [] }
  func title(_ e: AXUIElement) -> String { attr(e, kAXTitleAttribute) as? String ?? "" }
  guard let barObj = attr(app, kAXMenuBarAttribute) else { fail("no menu bar (accessibility permission?)") }
  let bar = barObj as! AXUIElement
  guard let top = kids(bar).first(where: { title($0) == a[3] }) else { fail("no menu \(a[3])") }
  guard let item = kids(top).flatMap({ kids($0) }).first(where: { title($0) == a[4] }) else { fail("no item \(a[4])") }
  out(["press": AXUIElementPerformAction(item, kAXPressAction as CFString).rawValue])
case "buttons", "press":  // buttons <pid> <windowTitleSubstr> | press <pid> <windowTitleSubstr> <buttonDescSubstr>
  guard a.count >= 4 else { fail("usage: buttons <pid> <win> | press <pid> <win> <desc>") }
  let app = AXUIElementCreateApplication(pid_t(Int(a[2]) ?? -1))
  func attr(_ e: AXUIElement, _ k: String) -> AnyObject? { var v: AnyObject?; AXUIElementCopyAttributeValue(e, k as CFString, &v); return v }
  func label(_ e: AXUIElement) -> String {
    [kAXDescriptionAttribute, kAXTitleAttribute, kAXHelpAttribute, kAXIdentifierAttribute].compactMap { attr(e, $0) as? String }.filter { !$0.isEmpty }.joined(separator: " | ")
  }
  guard let win = (attr(app, kAXWindowsAttribute) as? [AXUIElement] ?? []).first(where: { (attr($0, kAXTitleAttribute) as? String ?? "").contains(a[3]) }) else { fail("no window \(a[3])") }
  var found: [String] = []; var target: AXUIElement?
  func walk(_ e: AXUIElement, _ depth: Int) {
    if depth > 12 { return }
    if (attr(e, kAXRoleAttribute) as? String) == kAXButtonRole as String {
      let l = label(e); found.append(l)
      if a[1] == "press", a.count > 4, target == nil, l.localizedCaseInsensitiveContains(a[4]) { target = e }
    }
    for c in attr(e, kAXChildrenAttribute) as? [AXUIElement] ?? [] { walk(c, depth + 1) }
  }
  walk(win, 0)
  if a[1] == "buttons" { out(["buttons": found]) }
  else if let t = target { out(["press": AXUIElementPerformAction(t, kAXPressAction as CFString).rawValue]) }
  else { fail("no button matching \(a.count > 4 ? a[4] : "")") }
default: fail("unknown subcommand \(a[1])")
}
