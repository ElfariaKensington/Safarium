// rec120.swift — Pixel-exact 120fps ScreenCaptureKit recorder for Safari vs Safarium comparison.
// Build: swiftc -O scripts/safari-audit/rec120.swift -o scripts/safari-audit/.rec120
// Usage:
//   .rec120 window <AppName|WindowID> <seconds> <outDir> [scale:1|2] [cropX,cropY,cropW,cropH_in_pt]
//   .rec120 display <x> <y> <w> <h> <seconds> <outDir> [scale:1|2]
// Saves: f_0000.png .., times.txt (index relTimeSec), meta.json (window frame, scale, fps, crop)
import Foundation
import ScreenCaptureKit
import CoreImage
import ImageIO
import UniformTypeIdentifiers

let args = CommandLine.arguments
guard args.count >= 5 else {
    fputs("usage: rec120 window <App|WID> <secs> <outDir> [scale] [cx,cy,cw,ch]\n       rec120 display <x> <y> <w> <h> <secs> <outDir> [scale]\n", stderr)
    exit(1)
}

final class Recorder: NSObject, SCStreamOutput {
    var frames: [(Double, CGImage)] = []
    let ctx = CIContext(options: [.useSoftwareRenderer: false])
    var t0: Double = -1
    var cropPx: CGRect? = nil

    func stream(_ s: SCStream, didOutputSampleBuffer sb: CMSampleBuffer, of type: SCStreamOutputType) {
        guard type == .screen, let pb = sb.imageBuffer else { return }
        if let att = (CMSampleBufferGetSampleAttachmentsArray(sb, createIfNecessary: false) as? [[SCStreamFrameInfo: Any]])?.first,
           let st = att[.status] as? Int, st != SCFrameStatus.complete.rawValue { return }
        let t = CMSampleBufferGetPresentationTimeStamp(sb).seconds
        if t0 < 0 { t0 = t }
        var ci = CIImage(cvPixelBuffer: pb)
        if let cp = cropPx {
            // CIImage origin is bottom-left; convert top-left cropPx to bottom-left
            let fullH = ci.extent.height
            let rect = CGRect(x: cp.origin.x, y: fullH - cp.origin.y - cp.size.height, width: cp.size.width, height: cp.size.height)
                .intersection(ci.extent)
            if !rect.isEmpty { ci = ci.cropped(to: rect) }
        }
        if let cg = ctx.createCGImage(ci, from: ci.extent) {
            frames.append((t - t0, cg))
        }
    }
}

let mode = args[1]
let sem = DispatchSemaphore(value: 0)
let rec = Recorder()
var streamRef: SCStream?
var outDir = ""
var meta: [String: Any] = [:]

Task {
    do {
        let content = try await SCShareableContent.excludingDesktopWindows(false, onScreenWindowsOnly: false)
        let filter: SCContentFilter
        let cfg = SCStreamConfiguration()
        let secs: Double
        let scale: Double

        if mode == "window" {
            let target = args[2]
            secs = Double(args[3])!
            outDir = args[4]
            scale = args.count > 5 ? (Double(args[5]) ?? 1.0) : 1.0
            let cands = content.windows.filter { w in
                if let n = UInt32(target) { return w.windowID == n }
                return w.owningApplication?.applicationName == target && w.windowLayer == 0 && w.frame.width > 300
            }.sorted { $0.frame.width * $0.frame.height > $1.frame.width * $1.frame.height }
            guard let w = cands.first else { fputs("no matching window for \(target)\n", stderr); exit(1) }
            filter = SCContentFilter(desktopIndependentWindow: w)
            cfg.width = Int((w.frame.width * scale).rounded())
            cfg.height = Int((w.frame.height * scale).rounded())
            cfg.scalesToFit = true
            if args.count > 6 {
                let parts = args[6].split(separator: ",").compactMap { Double($0) }
                if parts.count == 4 {
                    rec.cropPx = CGRect(x: parts[0] * scale, y: parts[1] * scale, width: parts[2] * scale, height: parts[3] * scale)
                }
            }
            meta = [
                "mode": "window", "windowID": w.windowID,
                "app": w.owningApplication?.applicationName ?? "",
                "frame": ["x": w.frame.origin.x, "y": w.frame.origin.y, "w": w.frame.width, "h": w.frame.height],
                "scale": scale
            ]
        } else if mode == "display" {
            guard args.count >= 8 else { fputs("display args missing\n", stderr); exit(1) }
            let rx = Double(args[2])!, ry = Double(args[3])!, rw = Double(args[4])!, rh = Double(args[5])!
            secs = Double(args[6])!
            outDir = args[7]
            scale = args.count > 8 ? (Double(args[8]) ?? 1.0) : 1.0
            guard let disp = content.displays.first(where: { $0.frame.contains(CGPoint(x: rx + rw/2, y: ry + rh/2)) }) ?? content.displays.first else {
                fputs("no display\n", stderr); exit(1)
            }
            filter = SCContentFilter(display: disp, excludingWindows: [])
            cfg.sourceRect = CGRect(x: rx - disp.frame.origin.x, y: ry - disp.frame.origin.y, width: rw, height: rh)
            cfg.width = Int((rw * scale).rounded())
            cfg.height = Int((rh * scale).rounded())
            meta = [
                "mode": "display",
                "rect": ["x": rx, "y": ry, "w": rw, "h": rh],
                "scale": scale
            ]
        } else {
            fputs("unknown mode \(mode)\n", stderr); exit(1)
        }

        try FileManager.default.createDirectory(atPath: outDir, withIntermediateDirectories: true)
        cfg.minimumFrameInterval = CMTime(value: 1, timescale: 120)
        cfg.queueDepth = 8
        cfg.showsCursor = false
        let s = SCStream(filter: filter, configuration: cfg, delegate: nil)
        try s.addStreamOutput(rec, type: .screen, sampleHandlerQueue: DispatchQueue(label: "rec120"))
        try await s.startCapture()
        streamRef = s
        print("REC_STARTED"); fflush(stdout)
        try await Task.sleep(nanoseconds: UInt64(secs * 1e9))
        try await s.stopCapture()
        sem.signal()
    } catch {
        fputs("error: \(error)\n", stderr)
        exit(1)
    }
}

sem.wait()
var log = ""
for (i, (t, img)) in rec.frames.enumerated() {
    let url = URL(fileURLWithPath: String(format: "%@/f_%04d.png", outDir, i))
    if let d = CGImageDestinationCreateWithURL(url as CFURL, UTType.png.identifier as CFString, 1, nil) {
        CGImageDestinationAddImage(d, img, nil)
        CGImageDestinationFinalize(d)
    }
    log += String(format: "%d %.5f\n", i, t)
}
try? log.write(toFile: outDir + "/times.txt", atomically: true, encoding: .utf8)
meta["frameCount"] = rec.frames.count
meta["t0"] = rec.t0
if let last = rec.frames.last { meta["duration"] = last.0 }
if let d = try? JSONSerialization.data(withJSONObject: meta, options: [.prettyPrinted, .sortedKeys]) {
    try? d.write(to: URL(fileURLWithPath: outDir + "/meta.json"))
}
print("frames:", rec.frames.count)
