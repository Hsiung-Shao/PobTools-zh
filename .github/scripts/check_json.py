#!/usr/bin/env python3
"""PR check for translation dictionaries and runtime data.

Run from the repository root:  python .github/scripts/check_json.py

Checks every tracked *.json under the data roots below:
  * the file is UTF-8 without a BOM
  * it parses as JSON
  * no object repeats a key (json.load keeps the last one silently,
    so a duplicated key is a translation that quietly disappears)
  * a language meta.json has the required fields, its "locale" matches its
    folder name, and every file in "load_order" exists beside it
It also fails if an editor backup (*.bak) is tracked.

Exit code 0 = all good; 1 = at least one problem (each printed as
::error file=...:: so GitHub shows it on the PR diff).
"""
import json
import subprocess
import sys
from pathlib import Path

ROOTS = ("pob-zh-engine/dist/Data/", "pob-zh-engine/host/data/")
META_REQUIRED = ("locale", "load_order")


def tracked_files():
    out = subprocess.run(["git", "ls-files", "-z"], check=True,
                         capture_output=True).stdout.decode("utf-8")
    return [p for p in out.split("\0") if p]


class DuplicateKey(ValueError):
    pass


def no_dupes(pairs):
    seen = {}
    for k, v in pairs:
        if k in seen:
            raise DuplicateKey(k)
        seen[k] = v
    return seen


def main():
    problems = []

    def report(path, msg):
        problems.append((path, msg))
        print(f"::error file={path}::{msg}")

    files = tracked_files()
    for path in files:
        if path.endswith(".bak"):
            report(path, "editor backup (*.bak) must not be committed")

    checked = 0
    for path in files:
        if not path.endswith(".json") or not path.startswith(ROOTS):
            continue
        checked += 1
        raw = Path(path).read_bytes()
        if raw.startswith(b"\xef\xbb\xbf"):
            report(path, "file starts with a UTF-8 BOM; save as UTF-8 without BOM")
            raw = raw[3:]
        try:
            text = raw.decode("utf-8")
        except UnicodeDecodeError as e:
            report(path, f"not valid UTF-8 (byte {e.start}); save the file as UTF-8")
            continue
        try:
            data = json.loads(text, object_pairs_hook=no_dupes)
        except DuplicateKey as e:
            report(path, f"duplicate key: {e.args[0]!r}")
            continue
        except json.JSONDecodeError as e:
            print(f"::error file={path},line={e.lineno},col={e.colno}::invalid JSON: {e.msg}")
            problems.append((path, e.msg))
            continue

        p = Path(path)
        if p.name == "meta.json" and p.parent.parent.name in ("poe1", "poe2", "launcher"):
            if not isinstance(data, dict):
                report(path, "meta.json must be a JSON object")
                continue
            for field in META_REQUIRED:
                if field not in data:
                    report(path, f"meta.json is missing \"{field}\"")
            if "locale" in data and data["locale"] != p.parent.name:
                report(path, f"locale \"{data['locale']}\" does not match folder \"{p.parent.name}\"")
            for name in data.get("load_order", []) or []:
                if not (p.parent / name).is_file():
                    report(path, f"load_order lists \"{name}\" but that file does not exist")

    print(f"checked {checked} JSON file(s), {len(problems)} problem(s)")
    return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main())
