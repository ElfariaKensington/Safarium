"""Undo what the sweep instance did to the app's defaults domain.

python3 -I defaults_restore.py <bundleId> <backup.plist> <outDir> <clean|concurrent> <urls.json>...

clean       no other Safarium ran during the sweep: every key that differs from the backup goes back (== defaults import backup).
concurrent  another instance shares the domain: same, except the session keys, which are only reverted when they hold
            exactly the sweep instance's own tabs (the app writes its session only when it quits), so a session another
            instance or session wrote meanwhile is never clobbered. <urls.json> files hold the URLs the sweep instance's
            tabs showed (seen-urls.json from sweep.mjs, final-tabs.json from run.sh); the saved session is "ours" when
            every saved URL is among them.
Prints one JSON line: {"mode", "reverted", "kept", "verified"}.
"""
import json
import plistlib
import subprocess
import sys

bid, backup, out, mode = sys.argv[1:5]
url_files = sys.argv[5:]
SESSION_KEYS = {"Safarium.Session.SavedTabs.v1", "Safarium.Session.ActiveIndex.v1"}


def export(path):
    subprocess.run(["defaults", "export", bid, path], check=True)
    with open(path, "rb") as f:
        return plistlib.load(f)


with open(backup, "rb") as f:
    before = plistlib.load(f)
after = export(f"{out}/defaults-after-quit.plist")
seen = set()
for uf in url_files:
    try:
        with open(uf) as f:
            seen.update(json.load(f))
    except Exception:
        pass

changed = sorted(k for k in set(before) | set(after) if before.get(k, None) != after.get(k, None))
kept = []
if mode == "concurrent":
    saved = after.get("Safarium.Session.SavedTabs.v1")
    ours = isinstance(saved, list) and bool(seen) and all(str(u) in seen for u in saved)
    if not ours:
        kept = [k for k in changed if k in SESSION_KEYS]
revert = [k for k in changed if k not in kept]

merged = dict(after)
for k in revert:
    if k in before:
        merged[k] = before[k]
    else:
        merged.pop(k, None)
with open(f"{out}/defaults-merged.plist", "wb") as f:
    plistlib.dump(merged, f, fmt=plistlib.FMT_BINARY)
verified = True
if revert:
    subprocess.run(["defaults", "import", bid, f"{out}/defaults-merged.plist"], check=True)
    for k in revert:  # `defaults import` merges: keys the sweep added have to be deleted explicitly
        if k not in before:
            subprocess.run(["defaults", "delete", bid, k], check=False, capture_output=True)
    verified = export(f"{out}/defaults-after.plist") == merged
print(json.dumps({"mode": mode, "reverted": revert, "kept": kept, "verified": verified,
                  "identicalToBackup": (merged == before)}))
