#!/usr/bin/env python3
"""
HoverDict version bump, 13-locale changelog manager, and release commit helper.

Examples:
  python scripts/bump_version.py --check
  python scripts/bump_version.py --sync-changelog
  python scripts/bump_version.py patch --notes-file release_notes.json --commit
  python scripts/bump_version.py minor --note-en "Added feature X" --note-zh-Hans "新增功能 X" --commit --tag
  python scripts/bump_version.py --set 1.2.0 --notes-file notes.json --commit
"""

from __future__ import annotations

import argparse
import datetime
import json
import re
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
VERSION_FILE = ROOT / "VERSION"
RELEASES_JSON = ROOT / "changelogs" / "releases.json"
CHANGELOG_MD = ROOT / "CHANGELOG.md"

UI_LOCALES = [
    "en",
    "zh-Hans",
    "zh-Hant",
    "tr",
    "ja",
    "ko",
    "es",
    "fr",
    "de",
    "ru",
    "ar",
    "pt",
    "it",
]

SEMVER_RE = re.compile(r"^(\d+)\.(\d+)\.(\d+)(?:-([0-9A-Za-z.-]+))?$")


def parse_semver(raw: str) -> tuple[int, int, int, str]:
    m = SEMVER_RE.match(raw.strip())
    if not m:
        raise ValueError(f"Invalid semantic version: {raw!r}")
    return int(m.group(1)), int(m.group(2)), int(m.group(3)), m.group(4) or ""


def semver_sort_key(raw: str) -> tuple[int, int, int, int, str]:
    maj, min_, pat, pre = parse_semver(raw)
    # Stable (empty prerelease) sorts higher than prerelease
    return (maj, min_, pat, 1 if not pre else 0, pre)


def read_current_version() -> str:
    if not VERSION_FILE.exists():
        raise FileNotFoundError(f"Missing {VERSION_FILE}")
    ver = VERSION_FILE.read_text(encoding="utf-8").strip().splitlines()[0].strip()
    parse_semver(ver)
    return ver


def load_releases() -> dict:
    if not RELEASES_JSON.exists():
        return {"schema_version": 1, "releases": []}
    return json.loads(RELEASES_JSON.read_text(encoding="utf-8"))


def save_releases(data: dict) -> None:
    RELEASES_JSON.parent.mkdir(parents=True, exist_ok=True)
    RELEASES_JSON.write_text(
        json.dumps(data, ensure_ascii=False, indent=2) + "\n",
        encoding="utf-8",
        newline="\n",
    )


def render_changelog_md(data: dict) -> str:
    lines = [
        "# Changelog",
        "",
        "All notable changes to HoverDict are documented here.",
        "This file is automatically synchronized from `changelogs/releases.json` (which powers the in-app 13-language What's New view).",
        "",
    ]
    for rel in data.get("releases", []):
        ver = rel.get("version", "").strip()
        date = rel.get("date", "").strip()
        hdr = f"## v{ver}" + (f" ({date})" if date else "")
        lines.append(hdr)
        lines.append("")
        hl = rel.get("highlights", {})
        en_items = hl.get("en", [])
        for item in en_items:
            lines.append(f"- {item}")
        lines.append("")
    return "\n".join(lines).rstrip() + "\n"


def validate_repo_state() -> list[str]:
    errors: list[str] = []
    try:
        cur_ver = read_current_version()
    except Exception as e:
        return [str(e)]

    if not RELEASES_JSON.exists():
        return [f"Missing {RELEASES_JSON}"]

    data = load_releases()
    releases = data.get("releases", [])
    if not releases:
        errors.append("changelogs/releases.json has no release entries")
        return errors

    top_ver = str(releases[0].get("version", "")).strip()
    if top_ver != cur_ver:
        errors.append(
            f"VERSION ({cur_ver}) does not match top entry in changelogs/releases.json ({top_ver})"
        )

    prev_key = None
    seen: set[str] = set()
    for idx, rel in enumerate(releases):
        v = str(rel.get("version", "")).strip()
        try:
            k = semver_sort_key(v)
        except ValueError as e:
            errors.append(f"releases[{idx}]: {e}")
            continue
        if v in seen:
            errors.append(f"Duplicate release version in changelogs/releases.json: {v}")
        seen.add(v)
        if prev_key is not None and k >= prev_key:
            errors.append(f"changelogs/releases.json is not strictly descending at v{v}")
        prev_key = k

        hl = rel.get("highlights", {})
        if not isinstance(hl, dict) or not hl.get("en"):
            errors.append(f"v{v}: missing non-empty 'en' highlights")
        else:
            missing_locales = [loc for loc in UI_LOCALES if not hl.get(loc)]
            if missing_locales:
                errors.append(f"v{v}: missing localized highlights for: {', '.join(missing_locales)}")

    expected_md = render_changelog_md(data)
    if not CHANGELOG_MD.exists():
        errors.append("CHANGELOG.md is missing (run `python scripts/bump_version.py --sync-changelog`)")
    else:
        actual_md = CHANGELOG_MD.read_text(encoding="utf-8").replace("\r\n", "\n")
        if actual_md != expected_md:
            errors.append("CHANGELOG.md is out of sync with changelogs/releases.json (run `--sync-changelog`)")

    return errors


def compute_next_version(current: str, bump: str | None, explicit: str | None) -> str:
    if explicit:
        ver = explicit.lstrip("vV").strip()
        parse_semver(ver)
        return ver
    maj, min_, pat, _ = parse_semver(current)
    if bump == "major":
        return f"{maj + 1}.0.0"
    if bump == "minor":
        return f"{maj}.{min_ + 1}.0"
    if bump == "patch":
        return f"{maj}.{min_}.{pat + 1}"
    raise ValueError("Specify bump kind (major|minor|patch) or --set X.Y.Z")


def run_git(args: list[str]) -> None:
    res = subprocess.run(["git", *args], cwd=str(ROOT))
    if res.returncode != 0:
        raise SystemExit(res.returncode)


def main() -> int:
    parser = argparse.ArgumentParser(description="HoverDict version bump & i18n changelog manager")
    parser.add_argument("bump", nargs="?", choices=["major", "minor", "patch"], help="SemVer component to increment")
    parser.add_argument("--set", dest="explicit_version", default=None, help="Set explicit SemVer (e.g. 1.2.0)")
    parser.add_argument("--date", default=None, help="Release date YYYY-MM-DD (default: today)")
    parser.add_argument("--notes-file", type=Path, default=None,
                        help="JSON file mapping locale codes ('en', 'zh-Hans', ...) to arrays of bullet strings")
    for loc in UI_LOCALES:
        parser.add_argument(f"--note-{loc}", dest=f"note_{loc.replace('-', '_')}", action="append", default=None,
                            help=f"Add a changelog bullet for locale '{loc}' (repeatable)")
    parser.add_argument("--check", action="store_true", help="Validate VERSION, releases.json, and CHANGELOG.md")
    parser.add_argument("--sync-changelog", action="store_true", help="Regenerate CHANGELOG.md from releases.json")
    parser.add_argument("--commit", action="store_true", help="Commit VERSION, changelogs/releases.json, and CHANGELOG.md")
    parser.add_argument("--commit-all", action="store_true", help="Stage all working-tree changes along with version bump and commit")
    parser.add_argument("--message", default=None, help="Custom git commit message")
    parser.add_argument("--tag", action="store_true", help="Create annotated git tag v<VERSION>")
    parser.add_argument("--push", action="store_true", help="Push current branch (and tag if --tag) to origin")
    args = parser.parse_args()

    if args.check:
        errs = validate_repo_state()
        if errs:
            for e in errs:
                print(f"ERROR: {e}", file=sys.stderr)
            return 1
        print(f"OK: VERSION v{read_current_version()}, changelogs/releases.json (13 locales), and CHANGELOG.md are valid.")
        return 0

    if args.sync_changelog:
        data = load_releases()
        CHANGELOG_MD.write_text(render_changelog_md(data), encoding="utf-8", newline="\n")
        print(f"Synchronized {CHANGELOG_MD}")
        return 0

    current = read_current_version()
    next_ver = compute_next_version(current, args.bump, args.explicit_version)
    if next_ver == current:
        print(f"ERROR: New version ({next_ver}) equals current version ({current}).", file=sys.stderr)
        return 1

    highlights: dict[str, list[str]] = {}
    if args.notes_file:
        raw_notes = json.loads(args.notes_file.read_text(encoding="utf-8"))
        if isinstance(raw_notes, dict) and "highlights" in raw_notes and isinstance(raw_notes["highlights"], dict):
            raw_notes = raw_notes["highlights"]
        for k, v in raw_notes.items():
            if isinstance(v, list):
                cleaned = [str(x).strip() for x in v if str(x).strip()]
                if cleaned:
                    highlights[k] = cleaned

    for loc in UI_LOCALES:
        cli_items = getattr(args, f"note_{loc.replace('-', '_')}", None)
        if cli_items:
            highlights.setdefault(loc, [])
            for item in cli_items:
                s = item.strip()
                if s:
                    highlights[loc].append(s)

    if not highlights.get("en"):
        print("ERROR: At least one English highlight is required (via --notes-file or --note-en).", file=sys.stderr)
        return 1

    # Fill any omitted locales cleanly with English fallback while warning clearly
    missing = [loc for loc in UI_LOCALES if not highlights.get(loc)]
    if missing:
        print(f"WARNING: Falling back to English for unspecified locales: {', '.join(missing)}", file=sys.stderr)
        for loc in missing:
            highlights[loc] = list(highlights["en"])

    ordered_hl = {loc: highlights[loc] for loc in UI_LOCALES if loc in highlights}
    rel_date = args.date or datetime.date.today().isoformat()

    data = load_releases()
    releases = [r for r in data.get("releases", []) if str(r.get("version", "")).strip() != next_ver]
    releases.insert(0, {
        "version": next_ver,
        "date": rel_date,
        "highlights": ordered_hl,
    })
    data["schema_version"] = 1
    data["releases"] = releases

    VERSION_FILE.write_text(f"{next_ver}\n", encoding="utf-8", newline="\n")
    save_releases(data)
    CHANGELOG_MD.write_text(render_changelog_md(data), encoding="utf-8", newline="\n")

    print(f"Bumped HoverDict version: v{current} -> v{next_ver} ({rel_date})")
    print(f"Updated VERSION, changelogs/releases.json, and CHANGELOG.md")

    if args.commit or args.commit_all:
        if args.commit_all:
            run_git(["add", "-A"])
        else:
            run_git(["add", "VERSION", "changelogs/releases.json", "CHANGELOG.md"])
        summary = ordered_hl["en"][0]
        commit_msg = args.message or f"Release v{next_ver}: {summary}"
        run_git(["commit", "-m", commit_msg])

    if args.tag:
        tag = f"v{next_ver}"
        run_git(["tag", "-a", tag, "-m", f"HoverDict {tag}"])
        print(f"Created annotated tag {tag}")

    if args.push:
        run_git(["push"])
        if args.tag:
            run_git(["push", "origin", f"v{next_ver}"])

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
