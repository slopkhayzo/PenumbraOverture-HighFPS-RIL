"""Fills the queue app's "Record a route" profile with the user's saves.

The app's drop-downs are fixed lists, so this rewrites the profile's "Save to
start from" choices: the newest save first, then every save in the game's
save folders (spot, auto, favorite), newest first. The app picks the change
up within two seconds. session.ps1 runs this after every session; the profile
"Refresh my save list" runs it on demand.

Usage: python tools/update_record_profile.py [--profile <profile.json>] [--limit 60]
"""

import argparse
import datetime
import json
import os
import sys

DEFAULT_PROFILE = r"D:\Githubs\_agents\queue_executor\profiles\penumbra-overture\record\profile.json"


def documents_dir():
    try:
        import ctypes
        from ctypes import wintypes
        buf = ctypes.create_unicode_buffer(wintypes.MAX_PATH)
        # CSIDL_PERSONAL = 5: Documents, wherever it is redirected (OneDrive).
        if ctypes.windll.shell32.SHGetFolderPathW(None, 5, None, 0, buf) == 0:
            return buf.value
    except Exception:
        pass
    return os.path.join(os.path.expanduser("~"), "Documents")


def saves(root):
    found = []
    for kind in ("spot", "auto", "favorite"):
        folder = os.path.join(root, kind)
        if not os.path.isdir(folder):
            continue
        for name in os.listdir(folder):
            if name.lower().endswith(".sav"):
                path = os.path.join(folder, name)
                found.append((os.path.getmtime(path), kind, name, path))
    found.sort(reverse=True)
    return found


def label(mtime, kind, name):
    # "Old office 2026-10-13_01.48.23_45.sav" -> "Old office"
    stem = name[:-4]
    parts = stem.rsplit(" ", 1)
    place = parts[0] if len(parts) == 2 and parts[1][:4].isdigit() else stem
    when = datetime.datetime.fromtimestamp(mtime).strftime("%d %b %Y %H:%M")
    kinds = {"spot": "saved", "auto": "autosave", "favorite": "favorite"}
    return f"{place} - {when} ({kinds.get(kind, kind)})"


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--profile", default=DEFAULT_PROFILE)
    ap.add_argument("--limit", type=int, default=60)
    args = ap.parse_args()
    root = os.path.join(documents_dir(), "Penumbra Overture", "Episode1", "save")
    with open(args.profile, encoding="utf-8") as f:
        profile = json.load(f)
    variable = next((v for v in profile.get("variables", []) if v.get("key") == "fromSave"), None)
    if variable is None:
        raise SystemExit(f"{args.profile}: no 'fromSave' variable")
    choices = [{"label": "My newest save (the game loads it by itself)", "value": "latest"}]
    for mtime, kind, name, path in saves(root)[: args.limit]:
        choices.append({"label": label(mtime, kind, name), "value": path})
    variable["type"] = "choice"
    variable["choices"] = choices
    variable["default"] = "latest"
    variable["help"] = ("The game loads the chosen save by itself from the main menu. "
                        "The list is refreshed after every session; 'Refresh my save list' updates it now.")
    variable.pop("placeholder", None)
    tmp = args.profile + ".tmp"
    with open(tmp, "w", encoding="utf-8") as f:
        json.dump(profile, f, indent=2, ensure_ascii=False)
        f.write("\n")
    os.replace(tmp, args.profile)
    print(f"{len(choices) - 1} saves listed in {args.profile}")


if __name__ == "__main__":
    sys.exit(main())
