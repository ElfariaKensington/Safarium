// Window ids / pid-targeted quit for the sweep. Built by run.sh into .bin/winhelper.
//   windows <pid> | main <pid> | quit <pid> [timeoutSec] | running <bundleId>   -> one JSON line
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
default: fail("unknown subcommand \(a[1])")
}
