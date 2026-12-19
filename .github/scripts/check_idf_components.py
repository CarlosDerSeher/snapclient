#!/usr/bin/env python3
"""Report newer versions of the components pinned in main/idf_component.yml.

Reads every `namespace/name: "==X.Y.Z"` line, asks the ESP Component Registry for the
component's versions and prints one Markdown line per component that has a newer release
(no pre-releases, no yanked versions). Exit code 0 always; empty output = all up to date.
Used by .github/workflows/check_dependencies.yml; can also be run locally.
"""
import json
import re
import sys
import urllib.request

MANIFEST = sys.argv[1] if len(sys.argv) > 1 else "main/idf_component.yml"
API = "https://components.espressif.com/api/components/{}"
PIN = re.compile(r'^\s*([\w.-]+/[\w.-]+):\s*"==\s*([0-9][^"]*)"')


def key(v):
    return tuple(int(p) for p in re.findall(r"\d+", v))


def latest(component):
    with urllib.request.urlopen(API.format(component), timeout=30) as r:
        data = json.load(r)
    versions = [
        v["version"]
        for v in data.get("versions", [])
        if not v.get("yanked_at") and re.fullmatch(r"\d+(\.\d+)*", v["version"])
    ]
    return max(versions, key=key) if versions else None


def main():
    lines = []
    with open(MANIFEST) as f:
        for line in f:
            m = PIN.match(line)
            if not m:
                continue
            component, pinned = m.group(1), m.group(2).strip()
            try:
                newest = latest(component)
            except Exception as e:  # report, don't fail the whole check
                lines.append(f"- `{component}`: could not ask the registry ({e})")
                continue
            if newest and key(newest) > key(pinned):
                url = f"https://components.espressif.com/components/{component}/versions/{newest}"
                lines.append(f"- `{component}`: [{newest}]({url}) available, pinned `{pinned}`")
    print("\n".join(lines))


if __name__ == "__main__":
    main()
