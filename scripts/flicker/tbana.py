# Per-frame toolbar metrics for tbrec.sh. badgeX = centroid x of saturated red badge pixels (extension group position),
# right = mean luma of the right action capsule. Prints only frames where something changed.
import sys, glob, numpy as np
from PIL import Image
d = sys.argv[1]
ts = {int(l.split()[0]): float(l.split()[1]) for l in open(d + '/times.txt')}
fs = sorted(glob.glob(d + '/f_*.png'))
prev = None
for f in fs:
    i = int(f[-8:-4])
    a = np.asarray(Image.open(f).convert('RGB'), dtype=np.int16)
    H, W, _ = a.shape
    tb = a[: int(W * 52 / 800 * 1.0)]           # toolbar band (52 pt at window width 800 pt)
    r, g, b = tb[..., 0], tb[..., 1], tb[..., 2]
    red = (r > 200) & (g < 90) & (b < 90)
    bx = float(np.nonzero(red)[1].mean()) if red.sum() > 20 else -1
    right = float(tb[:, int(W * 0.80):].mean())
    mid = float(tb[:, int(W * 0.30):int(W * 0.80)].mean())
    cur = (bx, right, mid)
    if prev is None or abs(cur[0] - prev[0]) > 1 or abs(cur[1] - prev[1]) > 0.6 or abs(cur[2] - prev[2]) > 0.6:
        print(f"{i:4d} t={ts.get(i, 0):.3f} badgeX={bx:7.1f} right={right:6.1f} mid={mid:6.1f}")
    prev = cur
