#!/bin/bash
# soft-edge-band.sh <app> <port> <label>: Soft Edge frost profile over a 2px stripe page; prints per-pt contrast
# (1 = sharp page, 0 = fully frosted) and the visible edge. Needs: mkdir /tmp/sxstripes with a stripe index.html
# served by `python3 -m http.server 8799 --bind 127.0.0.1` (see below), Soft Edge on, a test app bundle.
#   <!doctype html><style>html,body{margin:0}body{height:4000px;background:repeating-linear-gradient(90deg,#000 0 2px,#fff 2px 4px)}</style>
# Uses its own profile and kill -9 (no session write to the shared defaults).
S=$(mktemp -d)
APP=$1; PORT=$2; L=$3
rm -rf /tmp/sx-band-$L
open -g -n --env SAFARIUM_USER_DATA_DIR=/tmp/sx-band-$L --env SAFARIUM_INITIAL_URL=http://127.0.0.1:8799/index.html --env SAFARIUM_REMOTE_DEBUGGING_PORT=$PORT "$APP"
sleep 9
P=$(pgrep -nf "$APP/Contents/MacOS/Safarium$")
W=$(./scripts/sweep/.bin/winhelper windows $P | python3 -c "import json,sys; print([w['id'] for w in json.load(sys.stdin)['windows'] if w['onscreen'] and w['h']>300][0])")
node "$(dirname "$0")/cdp-eval.mjs" $PORT "scrollTo(0, 600), [scrollY, getComputedStyle(document.documentElement).borderTopWidth]"
sleep 1.2
screencapture -x -o -l $W $S/band-$L.png
kill -9 $P
python3 - "$S/band-$L.png" <<'EOF'
import sys
from PIL import Image
import numpy as np
a = np.asarray(Image.open(sys.argv[1]).convert('L')).astype(float)
ref = a[300:340, 340:880].std(axis=1).mean()          # sharp page well below the toolbar
c = a[:, 340:880].std(axis=1) / ref
print('pt:contrast', ' '.join(f'{y}:{c[y*2]:.2f}' for y in range(40, 62)))
half = next(y for y in range(0, 160) if c[y] >= 0.5) / 2
print(f'visible frost edge (50% contrast) at {half:.1f} pt; controls end at 44 -> bottom gap {half-44:.1f} pt (top gap 8)')
EOF
