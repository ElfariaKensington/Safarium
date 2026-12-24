import CoreGraphics
import Foundation

let key = CGKeyCode(CommandLine.arguments[1])!
let target = CommandLine.arguments.count > 2 ? Int32(CommandLine.arguments[2])! : nil
for down in [true, false] {
    let event = CGEvent(keyboardEventSource: nil, virtualKey: key, keyDown: down)!
    if let target {
        event.flags = []
        event.postToPid(target)
    } else {
        event.post(tap: .cghidEventTap)
    }
    if down { usleep(30_000) }
}
