# Stacks the toolbar band of frames <a>..<b> from a tbrec.sh recording into one tall image, each row labelled.
#   python3 scripts/flicker/tbsheet.py /tmp/safarium-rec/<name> <first> <last> <out.png> [step]
import sys
from PIL import Image, ImageDraw
d, a, b, out = sys.argv[1], int(sys.argv[2]), int(sys.argv[3]), sys.argv[4]
step = int(sys.argv[5]) if len(sys.argv) > 5 else 1
ts = {int(l.split()[0]): float(l.split()[1]) for l in open(d + '/times.txt')}
rows = []
for i in range(a, b + 1, step):
    try:
        im = Image.open(d + '/f_%04d.png' % i).convert('RGB')
    except FileNotFoundError:
        continue
    W = im.size[0]
    band = im.crop((0, 0, W, int(W * 54 / 800)))
    rows.append((i, band))
W, h = rows[0][1].size
S = Image.new('RGB', (W + 110, len(rows) * (h + 2)), 'black')
for k, (i, band) in enumerate(rows):
    S.paste(band, (110, k * (h + 2)))
    ImageDraw.Draw(S).text((4, k * (h + 2) + h // 3), '#%d %.3f' % (i, ts.get(i, 0)), fill='yellow')
S.save(out)
