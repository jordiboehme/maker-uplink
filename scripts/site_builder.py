#!/usr/bin/env python3
"""Builds the website: the pages in web/ plus the firmware of one release.

usage: site_builder.py --out DIR [--release DIR --version X.Y.Z]

Without a release the page says that there is no firmware yet. One
manifest.json per board serves both the browser installer and the update
check of the box.
"""

import argparse
import hashlib
import json
from pathlib import Path
import shutil

ROOT = Path(__file__).resolve().parent.parent
REPO = "https://github.com/jordiboehme/maker-uplink"


def released_boards(boards_file=ROOT / "boards" / "boards.json"):
    return [b for b in json.loads(boards_file.read_text()) if b["release"]]


def read_sums(release):
    sums = {}
    for line in (release / "SHA256SUMS").read_text().splitlines():
        digest, name = line.split(maxsplit=1)
        sums[name.lstrip("*")] = digest
    return sums


def manifest(board, version, ota_md5):
    release_url = f"{REPO}/releases/tag/v{version}"
    return {
        "name": "Maker Uplink",
        "version": version,
        "home_assistant_domain": "esphome",
        "new_install_prompt_erase": True,
        "builds": [
            {
                "chipFamily": board["chip"],
                "parts": [{"path": "factory.bin", "offset": 0}],
                "ota": {"path": "ota.bin", "md5": ota_md5, "release_url": release_url},
            }
        ],
    }


def build(out, release=None, version=None, web=ROOT / "web", boards=None):
    if out.exists():
        raise SystemExit(f"{out} exists already")
    shutil.copytree(web, out)
    boards = released_boards() if boards is None else boards
    info = {"version": None, "boards": []}
    if release is not None:
        sums = read_sums(release)
        info["version"] = version
        info["source"] = f"{REPO}/tree/v{version}"
        info["notes"] = f"{REPO}/releases/tag/v{version}"
        for board in boards:
            target = out / "firmware" / board["id"]
            target.mkdir(parents=True)
            for kind in ("factory", "ota"):
                name = f"maker-uplink-{board['id']}-{kind}.bin"
                data = (release / name).read_bytes()
                if hashlib.sha256(data).hexdigest() != sums.get(name):
                    raise SystemExit(f"{name}: checksum does not match SHA256SUMS")
                (target / f"{kind}.bin").write_bytes(data)
            md5 = hashlib.md5((target / "ota.bin").read_bytes()).hexdigest()
            (target / "manifest.json").write_text(json.dumps(manifest(board, version, md5), indent=2) + "\n")
            info["boards"].append({k: board[k] for k in ("id", "name", "description", "port")})
    (out / "release.json").write_text(json.dumps(info, indent=2) + "\n")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--out", type=Path, required=True)
    parser.add_argument("--release", type=Path)
    parser.add_argument("--version")
    args = parser.parse_args()
    if (args.release is None) != (args.version is None):
        parser.error("--release and --version belong together")
    build(args.out, args.release, args.version)


if __name__ == "__main__":
    main()
