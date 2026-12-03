#!/usr/bin/env python3
"""analyze_anim.py — Frame-accurate animation & layout analyzer for 120fps ScreenCaptureKit recordings.
Usage:
  analyze_anim.py summary <dir> [--roi x,y,w,h] [--thresh 0.4]
  analyze_anim.py sheet <dir> <out.png> [--start i] [--end j] [--step k] [--roi x,y,w,h] [--cols 1] [--max-rows 40]
  analyze_anim.py track-edges <dir> <y0> <y1> [--x0 0] [--x1 W]
  analyze_anim.py compare <dirA> <dirB> <out.png> [--roi x,y,w,h]
"""
import argparse, glob, json, os, sys
import numpy as np
from PIL import Image, ImageDraw

def load_times(d):
    ts = {}
    with open(os.path.join(d, "times.txt")) as f:
        for line in f:
            parts = line.split()
            if len(parts) >= 2:
                ts[int(parts[0])] = float(parts[1])
    return ts

def load_frames(d, roi=None):
    files = sorted(glob.glob(os.path.join(d, "f_*.png")))
    ts = load_times(d)
    meta_path = os.path.join(d, "meta.json")
    meta = json.load(open(meta_path)) if os.path.exists(meta_path) else {}
    scale = float(meta.get("scale", 1.0))
    frames = []
    for path in files:
        idx = int(os.path.basename(path)[2:6])
        im = Image.open(path).convert("RGB")
        if roi:
            x, y, w, h = [int(round(v * scale)) for v in roi]
            im = im.crop((x, y, min(im.width, x + w), min(im.height, y + h)))
        frames.append((idx, ts.get(idx, 0.0), np.asarray(im, dtype=np.int16)))
    return frames, meta

def cmd_summary(args):
    roi = [float(v) for v in args.roi.split(",")] if args.roi else None
    frames, meta = load_frames(args.dir, roi)
    if len(frames) < 2:
        print("Too few frames:", len(frames))
        return
    diffs = []
    for k in range(1, len(frames)):
        i0, t0, a0 = frames[k - 1]
        i1, t1, a1 = frames[k]
        d = np.abs(a1 - a0)
        mean_diff = float(d.mean())
        pct_changed = float((d.max(axis=2) > 4).mean() * 100.0)
        max_diff = int(d.max())
        diffs.append((i1, t1, t1 - t0, mean_diff, pct_changed, max_diff))

    # Find motion bursts (segments where pct_changed > thresh)
    thresh = args.thresh
    bursts = []
    cur = None
    gap = 0
    for row in diffs:
        idx, t, dt, md, pct, mx = row
        active = (pct > thresh) or (md > 0.15)
        if active:
            if cur is None:
                cur = [idx - 1, idx, t - dt, t, [row]]
            else:
                cur[1] = idx
                cur[3] = t
                cur[4].append(row)
            gap = 0
        else:
            if cur is not None:
                gap += 1
                if gap > 6:  # > ~50ms quiet ends a burst
                    bursts.append(cur)
                    cur = None
    if cur is not None:
        bursts.append(cur)

    print(f"Dir: {args.dir} | frames={len(frames)} | scale={meta.get('scale')} | total_dur={frames[-1][1]:.3f}s")
    dts = [r[2] * 1000.0 for r in diffs if r[2] > 0]
    if dts:
        print(f"Cadence: median_dt={np.median(dts):.2f}ms ({1000/np.median(dts):.1f}fps) min={min(dts):.2f}ms max={max(dts):.2f}ms")
    print(f"Detected {len(bursts)} motion burst(s):")
    for b_idx, (s_i, e_i, s_t, e_t, rows) in enumerate(bursts):
        dur_ms = (e_t - s_t) * 1000.0
        peak_pct = max(r[4] for r in rows)
        peak_md = max(r[3] for r in rows)
        print(f"  Burst {b_idx}: frames #{s_i}..#{e_i} ({e_i - s_i} frames) t={s_t:.4f}s..{e_t:.4f}s dur={dur_ms:.1f}ms peak_changed={peak_pct:.2f}% peak_mean_diff={peak_md:.2f}")
        if args.verbose:
            for r in rows[:80]:
                print(f"    #{r[0]:4d} t={r[1]:.4f} dt={r[2]*1000:5.1f}ms md={r[3]:5.2f} chg={r[4]:5.2f}% max={r[5]:3d}")

def cmd_sheet(args):
    roi = [float(v) for v in args.roi.split(",")] if args.roi else None
    ts = load_times(args.dir)
    meta_path = os.path.join(args.dir, "meta.json")
    meta = json.load(open(meta_path)) if os.path.exists(meta_path) else {}
    scale = float(meta.get("scale", 1.0))
    files = sorted(glob.glob(os.path.join(args.dir, "f_*.png")))
    all_idx = [int(os.path.basename(p)[2:6]) for p in files]
    if not all_idx:
        print("No frames")
        return
    start = args.start if args.start is not None else all_idx[0]
    end = args.end if args.end is not None else all_idx[-1]
    selected = [i for i in range(start, end + 1, args.step) if os.path.exists(os.path.join(args.dir, f"f_{i:04d}.png"))]
    if len(selected) > args.max_rows:
        # evenly sample including first and last
        idxs = np.linspace(0, len(selected) - 1, args.max_rows).round().astype(int)
        selected = [selected[k] for k in sorted(set(idxs))]

    tiles = []
    t_base = ts.get(selected[0], 0.0)
    for i in selected:
        im = Image.open(os.path.join(args.dir, f"f_{i:04d}.png")).convert("RGB")
        if roi:
            x, y, w, h = [int(round(v * scale)) for v in roi]
            im = im.crop((x, y, min(im.width, x + w), min(im.height, y + h)))
        if args.resize_w and im.width > args.resize_w:
            nh = int(round(im.height * args.resize_w / im.width))
            im = im.resize((args.resize_w, nh), Image.Resampling.LANCZOS)
        tiles.append((i, ts.get(i, 0.0), (ts.get(i, 0.0) - t_base) * 1000.0, im))

    tw, th = tiles[0][3].size
    cols = args.cols
    rows = (len(tiles) + cols - 1) // cols
    label_w = 135 if cols == 1 else 0
    label_h = 0 if cols == 1 else 18
    sheet = Image.new("RGB", (cols * (tw + label_w + 4), rows * (th + label_h + 2)), (18, 18, 18))
    draw = ImageDraw.Draw(sheet)
    for k, (idx, t, dt_ms, im) in enumerate(tiles):
        r, c = divmod(k, cols)
        ox = c * (tw + label_w + 4)
        oy = r * (th + label_h + 2)
        if cols == 1:
            sheet.paste(im, (ox + label_w, oy))
            draw.text((4, oy + max(2, th // 2 - 6)), f"#{idx:03d} +{dt_ms:5.1f}ms", fill=(255, 230, 80))
        else:
            sheet.paste(im, (ox, oy + label_h))
            draw.text((ox + 4, oy + 2), f"#{idx:03d} +{dt_ms:5.1f}ms (t={t:.3f})", fill=(255, 230, 80))
    sheet.save(args.out)
    print(f"Saved {args.out}: {len(tiles)} frames ({sheet.width}x{sheet.height})")

def main():
    p = argparse.ArgumentParser()
    sub = p.add_subparsers(dest="cmd", required=True)
    s1 = sub.add_parser("summary")
    s1.add_argument("dir")
    s1.add_argument("--roi", default=None)
    s1.add_argument("--thresh", type=float, default=0.25)
    s1.add_argument("-v", "--verbose", action="store_true")
    s2 = sub.add_parser("sheet")
    s2.add_argument("dir")
    s2.add_argument("out")
    s2.add_argument("--start", type=int, default=None)
    s2.add_argument("--end", type=int, default=None)
    s2.add_argument("--step", type=int, default=1)
    s2.add_argument("--roi", default=None)
    s2.add_argument("--cols", type=int, default=1)
    s2.add_argument("--max-rows", type=int, default=36)
    s2.add_argument("--resize-w", type=int, default=None)
    args = p.parse_args()
    if args.cmd == "summary":
        cmd_summary(args)
    elif args.cmd == "sheet":
        cmd_sheet(args)

if __name__ == "__main__":
    main()
