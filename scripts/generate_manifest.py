#!/usr/bin/env python3
"""
Generates HoverDict's GitHub Releases `update-manifest.json`, `SHA256SUMS.txt`,
and `release-notes.md` from built platform artifacts and `changelogs/releases.json`.

No custom server required: the app fetches
  https://github.com/<repo>/releases/latest/download/update-manifest.json
which redirects straight to GitHub's CDN with zero API rate limits.
"""

from __future__ import annotations

import argparse
import datetime
import hashlib
import json
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        while True:
            chunk = f.read(1024 * 1024)
            if not chunk:
                break
            h.update(chunk)
    return h.hexdigest()


def format_size(n: int) -> str:
    if n >= 1024 * 1024:
        return f"{n / (1024.0 * 1024.0):.1f} MB"
    if n >= 1024:
        return f"{n / 1024.0:.1f} KB"
    return f"{n} B"


def main() -> int:
    parser = argparse.ArgumentParser(description="Generate update-manifest.json and GitHub release notes")
    parser.add_argument("--version", default=None, help="Version string (default: read from VERSION)")
    parser.add_argument("--tag", default=None, help="Git tag name (default: v<version>)")
    parser.add_argument("--repo", default="zhangcx93/HoverDict", help="GitHub owner/repo")
    parser.add_argument("--dist-dir", type=Path, required=True, help="Directory containing built release artifacts")
    parser.add_argument("--releases-json", type=Path, default=ROOT / "changelogs" / "releases.json")
    parser.add_argument("--max-releases", type=int, default=12, help="How many recent releases to include in manifest")
    args = parser.parse_args()

    version = (args.version or (ROOT / "VERSION").read_text(encoding="utf-8").strip().splitlines()[0]).strip().lstrip("vV")
    tag = args.tag or f"v{version}"
    dist_dir: Path = args.dist_dir
    if not dist_dir.is_dir():
        print(f"ERROR: dist directory not found: {dist_dir}", file=sys.stderr)
        return 1

    releases_data = json.loads(args.releases_json.read_text(encoding="utf-8"))
    all_releases = releases_data.get("releases", [])
    recent_releases = all_releases[: max(1, args.max_releases)]

    pub_date = datetime.date.today().isoformat()
    current_rel = None
    for rel in all_releases:
        if str(rel.get("version", "")).strip() == version:
            current_rel = rel
            if rel.get("date"):
                pub_date = str(rel["date"]).strip()
            break

    base_dl = f"https://github.com/{args.repo}/releases/download/{tag}"

    expected = {
        "win-x64": {
            "update": (f"HoverDict-v{version}-win-x64-update.tar.gz", "tar.gz"),
            "full": (f"HoverDict-v{version}-win-x64.zip", "zip"),
        },
        "macos-arm64": {
            "update": (f"HoverDict-v{version}-macos-arm64-update.tar.gz", "tar.gz"),
            "full": (f"HoverDict-v{version}-macos-arm64.dmg", "dmg"),
        },
        "macos-x64": {
            "update": (f"HoverDict-v{version}-macos-x64-update.tar.gz", "tar.gz"),
            "full": (f"HoverDict-v{version}-macos-x64.dmg", "dmg"),
        },
    }

    platforms: dict[str, dict] = {}
    checksums: list[tuple[str, str]] = []

    for plat_id, kinds in expected.items():
        plat_entry: dict[str, dict] = {}
        for kind, (filename, fmt) in kinds.items():
            fp = dist_dir / filename
            if not fp.is_file():
                continue
            digest = sha256_file(fp)
            size = fp.stat().st_size
            plat_entry[kind] = {
                "url": f"{base_dl}/{filename}",
                "sha256": digest,
                "size": size,
                "format": fmt,
            }
            checksums.append((digest, filename))
        if plat_entry:
            platforms[plat_id] = plat_entry

    if not platforms:
        print(f"ERROR: No HoverDict release artifacts found in {dist_dir}", file=sys.stderr)
        return 1

    manifest = {
        "schema_version": 1,
        "version": version,
        "tag": tag,
        "published_at": pub_date,
        "release_url": f"https://github.com/{args.repo}/releases/tag/{tag}",
        "platforms": platforms,
        "releases": recent_releases,
    }

    manifest_path = dist_dir / "update-manifest.json"
    manifest_path.write_text(json.dumps(manifest, ensure_ascii=False, indent=2) + "\n", encoding="utf-8", newline="\n")

    checksums.sort(key=lambda item: item[1])
    sums_path = dist_dir / "SHA256SUMS.txt"
    sums_path.write_text(
        "\n".join(f"{digest}  {name}" for digest, name in checksums) + "\n",
        encoding="utf-8",
        newline="\n",
    )

    # Human-readable GitHub Release notes (English + Simplified Chinese + Downloads table)
    md: list[str] = [f"## HoverDict {tag} ({pub_date})", ""]
    if current_rel and isinstance(current_rel.get("highlights"), dict):
        hl = current_rel["highlights"]
        if hl.get("en"):
            md.append("### What's New")
            for b in hl["en"]:
                md.append(f"- {b}")
            md.append("")
        if hl.get("zh-Hans"):
            md.append("### 更新内容")
            for b in hl["zh-Hans"]:
                md.append(f"- {b}")
            md.append("")

    md.extend([
        "### Downloads",
        "",
        "| Platform | Full Package (New Install) | Minimal Update (In-App Auto-Update) |",
        "| --- | --- | --- |",
    ])
    plat_labels = {
        "win-x64": "Windows (x64)",
        "macos-arm64": "macOS (Apple Silicon / arm64)",
        "macos-x64": "macOS (Intel / x64)",
    }
    for plat_id in ("win-x64", "macos-arm64", "macos-x64"):
        if plat_id not in platforms:
            continue
        p = platforms[plat_id]
        full_col = "—"
        upd_col = "—"
        if "full" in p:
            fname = p["full"]["url"].rsplit("/", 1)[-1]
            full_col = f"[{fname}]({p['full']['url']}) ({format_size(p['full']['size'])})"
        if "update" in p:
            fname = p["update"]["url"].rsplit("/", 1)[-1]
            upd_col = f"[{fname}]({p['update']['url']}) ({format_size(p['update']['size'])})"
        md.append(f"| {plat_labels[plat_id]} | {full_col} | {upd_col} |")

    md.extend([
        "",
        "> **Lightweight Downloads**: Offline dictionaries and the built-in `llama.cpp` AI runtime are downloaded on demand inside HoverDict only if you choose to use them — Cloud API and Offline users don't download unused binaries.",
        "> Existing users can update directly from **Settings → About → Check for Updates** using the minimal update package without overwriting configs, dictionaries, or models.",
        "",
    ])

    notes_path = dist_dir / "release-notes.md"
    notes_path.write_text("\n".join(md), encoding="utf-8", newline="\n")

    print(f"Generated {manifest_path} ({len(platforms)} platforms)")
    print(f"Generated {sums_path} ({len(checksums)} files)")
    print(f"Generated {notes_path}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
