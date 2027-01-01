#!/usr/bin/env python3
"""Stage only the native stock Safari icon renditions from the build Mac."""
import argparse
from collections import Counter
import json
import os
from pathlib import Path
import plistlib
import shutil
import subprocess
import sys
import tempfile


def source_bundle():
    override = os.environ.get("SAFARIUM_STOCK_SAFARI_BUNDLE")
    candidates = [Path(override)] if override else [
        Path("/System/Cryptexes/App/System/Applications/Safari.app"),
        Path("/System/Volumes/Preboot/Cryptexes/App/System/Applications/Safari.app"),
        Path("/Applications/Safari.app"),
        Path("/System/Applications/Safari.app"),
    ]
    for bundle in candidates:
        try:
            with (bundle / "Contents/Info.plist").open("rb") as stream:
                info = plistlib.load(stream)
        except (OSError, ValueError, plistlib.InvalidFileException):
            continue
        if info.get("CFBundleIdentifier") == "com.apple.Safari":
            return bundle / "Contents/Resources", info
    return None, {}


def tool(*args):
    return subprocess.run(["assetutil", *map(str, args)], check=True,
                          stdout=subprocess.PIPE, stderr=subprocess.PIPE).stdout


def rows(catalog):
    value = json.loads(tool("--info", catalog))
    if not isinstance(value, list):
        raise ValueError("Unexpected asset catalog metadata")
    return [row for row in value if isinstance(row, dict) and isinstance(row.get("Name"), str)]


def associated(name, root):
    name, root = name.casefold(), root.casefold()
    return name == root or name.startswith(root + "/") or name.startswith(root + "_assets/")


def rendition_ids(entries):
    # Ignore storage offsets, encoding and size, which thinning can change.
    keys = ("Name", "AssetType", "RenditionName", "Appearance", "Scale", "Idiom", "PixelWidth", "PixelHeight")
    return Counter(tuple(json.dumps(row.get(k), sort_keys=True) for k in keys) for row in entries)


def icon_filename(info):
    name = info.get("CFBundleIconFile", "")
    return Path(name).stem if isinstance(name, str) and Path(name).name == name else ""


def stage(destination, require_native=False):
    destination.mkdir(parents=True, exist_ok=True)
    staged = destination / "SafariAppIcon.car"
    marker = destination / "SafariAppIconName.txt"
    fallback = destination / "SafariAppIcon.icns"
    # A failed extraction must not silently reuse a previous OS version.
    for path in (staged, marker, fallback):
        path.unlink(missing_ok=True)

    resources, info = source_bundle()
    if resources:
        for name in (icon_filename(info), "AppIconUpdated", "AppIcon"):
            icon = resources / (name + ".icns")
            if name and icon.is_file():
                shutil.copyfile(icon, fallback)
                break
        catalog = resources / "Assets.car"
        if catalog.is_file():
            try:
                all_rows = rows(catalog)
                primary = info.get("CFBundleIcons", {}).get("CFBundlePrimaryIcon", {})
                candidates = [info.get("CFBundleIconName"), primary.get("CFBundleIconName"),
                              icon_filename(info), "AppIconUpdated", "AppIcon", "App Icon"]
                for name in candidates:
                    if not isinstance(name, str) or not name or "\n" in name or "," in name:
                        continue
                    selected = [row for row in all_rows if associated(row["Name"], name)]
                    if not selected:
                        continue
                    # macOS uses the original icon name and its layer stack.
                    # Include explicit child names for assetutil versions that
                    # compare exact names instead of prefixes.
                    if not any("layer" in str(row.get("AssetType", "")).lower() or
                               "layer" in str(row.get("RenditionType", "")).lower() or
                               "/" in row["Name"] for row in selected):
                        continue
                    names = ",".join(sorted({name, *(row["Name"] for row in selected)}))
                    with tempfile.TemporaryDirectory(dir=destination) as temp:
                        output = Path(temp) / "Assets.car"
                        tool("--preserve-assets-named", names, "--output", output, catalog)
                        tool("--validate-file", output)
                        kept = rows(output)
                        expected = rendition_ids(selected)
                        actual = rendition_ids(kept)
                        if actual != expected:
                            print(f"Icon candidate {name} ({len(selected)} source, {len(kept)} filtered)")
                            print(f"Missing renditions: {list((expected - actual).items())[:5]}")
                            print(f"Additional renditions: {list((actual - expected).items())[:5]}")
                            raise ValueError("Icon-only catalog did not preserve every selected rendition")
                        output.replace(staged)
                    marker.write_text(name + "\n", encoding="utf-8")
                    print(f"Staged {name}: {len(selected)} native icon renditions from Safari {info.get('CFBundleShortVersionString', 'unknown')}")
                    return True
            except (OSError, ValueError, subprocess.CalledProcessError) as error:
                print(f"Unable to stage Safari native icon catalog: {error}", file=sys.stderr)
    if require_native:
        raise SystemExit("Native Safari layered icon not available on this build host")
    print("Native Safari layered icon unavailable; using the legacy icon fallback", file=sys.stderr)
    return False


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("resources", type=Path)
    parser.add_argument("--require-native", action="store_true")
    args = parser.parse_args()
    stage(args.resources, args.require_native)
