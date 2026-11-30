import CoreGraphics; import Foundation
let kc = CGKeyCode(Int(CommandLine.arguments[1])!)
let d = CGEvent(keyboardEventSource: nil, virtualKey: kc, keyDown: true)!; d.post(tap: .cghidEventTap)
usleep(30000)
let u = CGEvent(keyboardEventSource: nil, virtualKey: kc, keyDown: false)!; u.post(tap: .cghidEventTap)
