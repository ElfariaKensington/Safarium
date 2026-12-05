#!/bin/bash
# Replays a docked Web Inspector splitter drag in a SAFARIUM_SCROLL_DEBUG=1 instance (see SXRunDevToolsDragDebug).
#   scripts/flicker/dtdrag.sh "<delta pt> <frames>"   (bottom dock: delta > 0 grows the inspector; 120 Hz steps)
D=$(cd "$(dirname "$0")" && pwd)
if [[ ! -x $D/.dtdrag ]]; then
  printf '%s\n' 'import Foundation' \
    'DistributedNotificationCenter.default().postNotificationName(Notification.Name("SafariumDebugDevToolsDrag"), object: CommandLine.arguments[1], userInfo: nil, deliverImmediately: true)' \
    'RunLoop.main.run(until: Date().addingTimeInterval(0.05))' > "$D/.dtdrag.swift"
  swiftc -O "$D/.dtdrag.swift" -o "$D/.dtdrag" 2>/dev/null
fi
exec "$D/.dtdrag" "${1:--120 30}"
