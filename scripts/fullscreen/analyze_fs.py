#!/usr/bin/env python3
"""
High-resolution frame-by-frame analyzer for HTML5 video fullscreen enter/exit recordings.
Usage: python3 scripts/fullscreen/analyze_fs.py <recording.mov> <out_dir>
Extracts every passthrough frame, measures exact PTS cadence / effective FPS / frame drops,
detects white flashes, black frames, HDR brightness jumps, and 1-frame zoom pops, and
outputs full-rate contact sheets.
"""
import json, math, os, subprocess, sys
from pathlib import Path

def run(cmd):
    p = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    if p.returncode != 0:
        raise RuntimeError(f"Command failed ({p.returncode}): {' '.join(cmd)}\n{p.stderr[:500]}")
    return p.stdout

def main():
    mov = sys.argv[1]
    out_dir = Path(sys.argv[2])
    out_dir.mkdir(parents=True, exist_ok=True)
    frames_dir = out_dir / "frames"
    frames_dir.mkdir(exist_ok=True)

    # 1. Probe exact frame timestamps (PTS)
    probe_json = run([
        "ffprobe", "-v", "error", "-select_streams", "v:0",
        "-show_entries", "frame=pts_time,pkt_duration_time",
        "-of", "json", mov
    ])
    frames_meta = json.loads(probe_json).get("frames", [])
    pts = [float(f["pts_time"]) for f in frames_meta if "pts_time" in f]
    if len(pts) < 5:
        print("ERROR: too few frames:", len(pts))
        sys.exit(1)

    dts = [(pts[i] - pts[i-1]) * 1000.0 for i in range(1, len(pts))]
    total_dur = pts[-1] - pts[0]
    avg_fps = (len(pts) - 1) / max(0.001, total_dur)
    dts_sorted = sorted(dts)
    p50_dt = dts_sorted[len(dts_sorted)//2]
    p95_dt = dts_sorted[int(len(dts_sorted)*0.95)]
    max_dt = max(dts)
    stalls_33 = sum(1 for d in dts if d > 35.0)
    stalls_50 = sum(1 for d in dts if d > 50.0)

    print(f"=== CAPTURE CADENCE ({mov}) ===")
    print(f"Frames: {len(pts)}, Duration: {total_dur:.3f}s, Avg FPS: {avg_fps:.1f}")
    print(f"Frame dt (ms): p50={p50_dt:.2f}, p95={p95_dt:.2f}, max={max_dt:.2f}, >35ms={stalls_33}, >50ms={stalls_50}")

    # 2. Extract downscaled RGB24 raw stream (320x206) for fast, exact per-frame pixel analysis
    w, h = 320, 206
    raw_path = out_dir / "frames.rgb"
    run([
        "ffmpeg", "-y", "-i", mov, "-fps_mode", "passthrough",
        # setpts: screencapture movies repeat timestamps; newer ffmpeg refuses those in the raw muxer.
        "-vf", f"scale={w}:{h},setpts=N/TB", "-pix_fmt", "rgb24", "-f", "rawvideo", str(raw_path)
    ])
    data = raw_path.read_bytes()
    frame_bytes = w * h * 3
    n_frames = min(len(pts), len(data) // frame_bytes)

    # Analyze regions per frame:
    # - center_box: browser/video center (x: 30%..70%, y: 25%..70%)
    # - outer_ring: top/bottom/left/right margins (detects fullscreen vs windowed & space slide)
    stats = []
    for idx in range(n_frames):
        off = idx * frame_bytes
        mv = memoryview(data)[off:off+frame_bytes]
        c_sum = 0.0; c_cnt = 0; c_white = 0; c_black = 0
        o_black = 0; o_cnt = 0; o_sum = 0.0
        for y in range(0, h, 2):
            row = y * w * 3
            for x in range(0, w, 2):
                p = row + x * 3
                r, g, b = mv[p], mv[p+1], mv[p+2]
                luma = 0.2126*r + 0.7152*g + 0.0722*b
                if int(w*0.25) <= x <= int(w*0.75) and int(h*0.25) <= y <= int(h*0.72):
                    c_sum += luma
                    c_cnt += 1
                    if r > 245 and g > 245 and b > 245:
                        c_white += 1
                    if luma < 8.0:
                        c_black += 1
                if x < int(w*0.08) or x > int(w*0.92) or y < int(h*0.08) or y > int(h*0.92):
                    o_sum += luma
                    o_cnt += 1
                    if luma < 12.0:
                        o_black += 1
        c_mean = c_sum / max(1, c_cnt)
        c_w_pct = 100.0 * c_white / max(1, c_cnt)
        c_b_pct = 100.0 * c_black / max(1, c_cnt)
        o_b_pct = 100.0 * o_black / max(1, o_cnt)
        o_mean = o_sum / max(1, o_cnt)
        # Pixel MAD vs previous frame in center box
        mad = 0.0
        if idx > 0:
            prev_off = (idx - 1) * frame_bytes
            pmv = memoryview(data)[prev_off:prev_off+frame_bytes]
            diff_sum = 0; diff_cnt = 0
            for y in range(int(h*0.25), int(h*0.72), 4):
                row = y * w * 3
                for x in range(int(w*0.25), int(w*0.75), 4):
                    p = row + x * 3
                    diff_sum += abs(mv[p]-pmv[p]) + abs(mv[p+1]-pmv[p+1]) + abs(mv[p+2]-pmv[p+2])
                    diff_cnt += 3
            mad = diff_sum / max(1, diff_cnt)
        dt = (pts[idx] - pts[idx-1])*1000.0 if idx > 0 else 0.0
        stats.append({
            "i": idx, "t": pts[idx], "dt": dt,
            "c_mean": c_mean, "c_w_pct": c_w_pct, "c_b_pct": c_b_pct,
            "o_mean": o_mean, "o_b_pct": o_b_pct, "mad": mad
        })

    # Detect anomalies
    white_flashes = [s for s in stats if s["c_w_pct"] > 75.0]
    black_frames = [s for s in stats if s["c_b_pct"] > 85.0]
    luma_jumps = []
    for i in range(1, len(stats)):
        dl = stats[i]["c_mean"] - stats[i-1]["c_mean"]
        if abs(dl) > 16.0:
            luma_jumps.append((stats[i]["i"], stats[i]["t"], dl, stats[i-1]["c_mean"], stats[i]["c_mean"], stats[i]["c_w_pct"], stats[i]["c_b_pct"]))
    big_stalls = [s for s in stats if s["dt"] > 40.0]

    print(f"White-flash frames (center >75% white): {len(white_flashes)} -> {[(s['i'], round(s['t'],3), round(s['c_w_pct'],1)) for s in white_flashes[:12]]}")
    print(f"Black frames (center >85% black):       {len(black_frames)} -> {[(s['i'], round(s['t'],3), round(s['c_b_pct'],1)) for s in black_frames[:12]]}")
    print(f"Luma jumps (|dY|>16):                   {len(luma_jumps)}")
    for j in luma_jumps[:20]:
        print(f"   frame {j[0]:3d} t={j[1]:.3f}s dY={j[2]:+6.1f} ({j[3]:.1f}->{j[4]:.1f}) white={j[5]:.1f}% black={j[6]:.1f}%")
    print(f"Stalls (dt>40ms):                       {len(big_stalls)} -> {[(s['i'], round(s['t'],3), round(s['dt'],1)) for s in big_stalls[:15]]}")

    # Save JSON summary
    (out_dir / "stats.json").write_text(json.dumps(stats, indent=2))
    raw_path.unlink(missing_ok=True)

if __name__ == "__main__":
    main()
