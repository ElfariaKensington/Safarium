#!/usr/bin/env python3
import json, sys

d = json.load(open(sys.argv[1]))
wf = d["winFrame"]
print(f"WIN: x={wf['x']} y={wf['y']} w={wf['w']} h={wf['h']}")
if d.get("otherWindows"):
    print("OTHER WINDOWS:", d["otherWindows"])

def walk(n):
    r = n.get("rel", {})
    role = n["role"]
    if "subrole" in n:
        role += "/" + n["subrole"]
    bits = [role]
    for k in ("id", "title", "desc", "help", "value"):
        if k in n:
            bits.append(f"{k}={n[k]!r}")
    if "enabled" in n:
        bits.append("DISABLED")
    if "focused" in n:
        bits.append("FOCUSED")
    if "selected" in n:
        bits.append("SELECTED")
    pos = f"@({r['x']},{r['y']}) {r['w']}x{r['h']}" if r else ""
    print("  " * n["depth"] + " ".join(bits) + "  " + pos)
    for c in n.get("children", []):
        walk(c)

walk(d["tree"])
