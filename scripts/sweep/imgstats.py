"""python3 -I imgstats.py <png> [topCropPx] -> JSON stats of a window capture (blank / black page detection)."""
import json
import sys
from collections import Counter

from PIL import Image

try:
    im = Image.open(sys.argv[1]).convert("RGB")
    w, h = im.size
    crop = min(int(sys.argv[2]) if len(sys.argv) > 2 else 0, h - 1)
    im = im.crop((0, crop, w, h))
    if im.width > 200:
        im = im.resize((200, max(1, round(im.height * 200 / im.width))), Image.NEAREST)
    raw = im.tobytes()
    px = list(zip(raw[0::3], raw[1::3], raw[2::3]))
    buckets = Counter((r // 8, g // 8, b // 8) for r, g, b in px)
    (dom, n), = buckets.most_common(1)
    lum = [0.2126 * r + 0.7152 * g + 0.0722 * b for r, g, b in px]
    print(json.dumps({"w": w, "h": h, "dominant": "#%02x%02x%02x" % tuple(c * 8 + 4 for c in dom),
                      "dominantShare": round(n / len(px), 3), "meanLum": round(sum(lum) / len(lum), 1),
                      "darkShare": round(sum(1 for v in lum if v < 16) / len(lum), 3), "distinct": len(buckets)}))
except Exception as e:  # noqa: BLE001
    print(json.dumps({"error": str(e)}))
    sys.exit(1)
