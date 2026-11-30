// Replays a trackpad pinch in Safarium (app must run with SAFARIUM_SCROLL_DEBUG=1).
// Usage: swift scripts/flicker/pinch.swift "<totalMagnification> <seconds> [holdSec] [xf] [yf]"   (negative = pinch in)
import Foundation
let spec = CommandLine.arguments.count > 1 ? CommandLine.arguments[1] : "-1.2 0.45"
DistributedNotificationCenter.default().postNotificationName(Notification.Name("SafariumDebugPinch"), object: spec, userInfo: nil, deliverImmediately: true)
