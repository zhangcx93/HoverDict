#!/usr/bin/env python3
"""
Validate, print, or apply declarative GitHub repository About metadata
from .github/repo-metadata.json (Python 3 stdlib only, zero external deps).

Examples:
  python3 scripts/sync_github_metadata.py --check
  python3 scripts/sync_github_metadata.py --print
  python3 scripts/sync_github_metadata.py --apply
"""

from __future__ import annotations

import argparse
import json
import os
import re
import shutil
import subprocess
import sys
import urllib.error
import urllib.request
from pathlib import Path
from typing import Any

ROOT = Path(__file__).resolve().parent.parent
METADATA_FILE = ROOT / ".github" / "repo-metadata.json"

REPO_RE = re.compile(r"^[A-Za-z0-9_.-]+/[A-Za-z0-9_.-]+$")
TOPIC_RE = re.compile(r"^[a-z0-9][a-z0-9-]{0,49}$")
HOMEPAGE_RE = re.compile(r"^https?://\S+$")


def _has_control_char(text: str) -> int | None:
    for ch in text:
        code = ord(ch)
        if code < 32 or 0x7F <= code <= 0x9F:
            return code
    return None


def load_and_validate_metadata(
    path: Path = METADATA_FILE,
    repo_override: str = "",
) -> tuple[dict[str, Any] | None, list[str]]:
    if not path.is_file():
        return None, [f"Missing metadata file: {path}"]

    try:
        raw_text = path.read_text(encoding="utf-8")
    except Exception as exc:
        return None, [f"Failed to read {path}: {exc}"]

    try:
        meta = json.loads(raw_text)
    except Exception as exc:
        return None, [f"Invalid JSON in {path}: {exc}"]

    if not isinstance(meta, dict):
        return None, [f"Root JSON value in {path} must be an object."]

    errors: list[str] = []

    # 1. repo
    repo = meta.get("repo")
    if not isinstance(repo, str) or not repo.strip():
        errors.append("'repo' must be a non-empty string in 'owner/name' format.")
    elif not REPO_RE.match(repo):
        errors.append(f"'repo' value {repo!r} is invalid (expected 'owner/name').")

    if repo_override and not REPO_RE.match(repo_override):
        errors.append(
            f"--repo override {repo_override!r} is invalid (expected 'owner/name')."
        )

    # 2. description
    desc = meta.get("description")
    if not isinstance(desc, str):
        errors.append("'description' must be a string.")
    else:
        if not desc.strip():
            errors.append("'description' must not be empty.")
        if len(desc) > 350:
            errors.append(
                f"'description' length ({len(desc)}) exceeds GitHub limit of 350 characters."
            )
        ctrl = _has_control_char(desc)
        if ctrl is not None:
            errors.append(
                f"'description' contains disallowed control character U+{ctrl:04X}."
            )

    # 3. homepage
    homepage = meta.get("homepage")
    if not isinstance(homepage, str):
        errors.append("'homepage' must be a string (use empty string if unset).")
    elif homepage:
        if len(homepage) > 255:
            errors.append(
                f"'homepage' length ({len(homepage)}) exceeds 255 characters."
            )
        if not HOMEPAGE_RE.match(homepage):
            errors.append(
                f"'homepage' value {homepage!r} must be a valid http(s) URL without whitespace."
            )
        ctrl = _has_control_char(homepage)
        if ctrl is not None:
            errors.append(
                f"'homepage' contains disallowed control character U+{ctrl:04X}."
            )

    # 4. topics
    topics = meta.get("topics")
    if not isinstance(topics, list):
        errors.append("'topics' must be a JSON array of 1..20 topic strings.")
    else:
        if not (1 <= len(topics) <= 20):
            errors.append(
                f"'topics' count ({len(topics)}) must be between 1 and 20 (GitHub maximum is 20)."
            )
        seen: set[str] = set()
        for idx, topic in enumerate(topics):
            if not isinstance(topic, str):
                errors.append(f"topics[{idx}] must be a string.")
                continue
            if not TOPIC_RE.match(topic):
                errors.append(
                    f"topics[{idx}] {topic!r} is invalid (must match ^[a-z0-9][a-z0-9-]{{0,49}}$)."
                )
            if topic in seen:
                errors.append(f"Duplicate topic {topic!r} at topics[{idx}].")
            seen.add(topic)

    if errors:
        return None, errors

    effective_repo = repo_override if repo_override else str(meta["repo"])
    return {
        "repo": effective_repo,
        "description": str(meta["description"]),
        "homepage": str(meta["homepage"]),
        "topics": [str(t) for t in meta["topics"]],
    }, []


def _find_gh_executable() -> str | None:
    home = Path.home()
    agy_script = "gh.cmd" if os.name == "nt" else "gh"
    agy_gh = home / ".gemini" / "config" / "plugins" / "github" / "skills" / "github" / "scripts" / agy_script
    if agy_gh.is_file():
        return str(agy_gh)
    found = shutil.which("gh")
    if found:
        return found
    if os.name == "nt":
        for env_key in ("ProgramFiles", "ProgramFiles(x86)", "LOCALAPPDATA"):
            base = os.environ.get(env_key, "")
            if not base:
                continue
            rel = (
                Path("Programs") / "GitHub CLI" / "gh.exe"
                if env_key == "LOCALAPPDATA"
                else Path("GitHub CLI") / "gh.exe"
            )
            candidate = Path(base) / rel
            if candidate.is_file():
                return str(candidate)
    return None


def _is_gh_authenticated(gh_exe: str, token: str) -> bool:
    if token:
        return True
    try:
        res = subprocess.run(
            [gh_exe, "auth", "status"],
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
            check=False,
        )
        return res.returncode == 0
    except OSError:
        return False


def _apply_via_gh(
    gh_exe: str,
    target_repo: str,
    patch_bytes: bytes,
    topics_bytes: bytes,
) -> int:
    print(f"Applying metadata to {target_repo} via GitHub CLI ({gh_exe})...")
    for method, endpoint, payload in (
        ("PATCH", f"repos/{target_repo}", patch_bytes),
        ("PUT", f"repos/{target_repo}/topics", topics_bytes),
    ):
        proc = subprocess.run(
            [
                gh_exe,
                "api",
                "--method",
                method,
                endpoint,
                "-H",
                "Accept: application/vnd.github+json",
                "-H",
                "X-GitHub-Api-Version: 2022-11-28",
                "--input",
                "-",
            ],
            input=payload,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            check=False,
        )
        if proc.returncode != 0:
            err_msg = proc.stderr.decode("utf-8", errors="replace").strip()
            print(
                f"[ERROR] gh api {method} {endpoint} failed (exit {proc.returncode}): {err_msg}",
                file=sys.stderr,
            )
            return 1
    return 0


def _apply_via_urllib(
    token: str,
    target_repo: str,
    patch_bytes: bytes,
    topics_bytes: bytes,
) -> int:
    print(f"Applying metadata to {target_repo} via GitHub REST API (urllib)...")
    headers = {
        "Accept": "application/vnd.github+json",
        "Authorization": f"Bearer {token}",
        "Content-Type": "application/json; charset=utf-8",
        "X-GitHub-Api-Version": "2022-11-28",
        "User-Agent": "HoverDict-Metadata-Sync",
    }
    for method, url, payload in (
        ("PATCH", f"https://api.github.com/repos/{target_repo}", patch_bytes),
        ("PUT", f"https://api.github.com/repos/{target_repo}/topics", topics_bytes),
    ):
        req = urllib.request.Request(url, data=payload, headers=headers, method=method)
        try:
            with urllib.request.urlopen(req, timeout=30) as resp:
                resp.read()
        except urllib.error.HTTPError as exc:
            body = exc.read().decode("utf-8", errors="replace").strip()
            print(
                f"[ERROR] GitHub REST API {method} {url} failed (HTTP {exc.code}): {body}",
                file=sys.stderr,
            )
            return 1
        except urllib.error.URLError as exc:
            print(
                f"[ERROR] GitHub REST API {method} {url} network error: {exc.reason}",
                file=sys.stderr,
            )
            return 1
    return 0


def main() -> int:
    parser = argparse.ArgumentParser(
        description="Validate, print, or sync GitHub repository About metadata (.github/repo-metadata.json)."
    )
    parser.add_argument(
        "--check",
        action="store_true",
        help="Validate .github/repo-metadata.json and exit 0 on pass, 1 on error.",
    )
    parser.add_argument(
        "--print",
        dest="do_print",
        action="store_true",
        help="Validate and print description, homepage, topics, and gh CLI commands (default).",
    )
    parser.add_argument(
        "--apply",
        action="store_true",
        help="Validate and apply description, homepage, and topics to the live GitHub repository.",
    )
    parser.add_argument(
        "--repo",
        default="",
        help="Optional owner/repo override (defaults to 'repo' in .github/repo-metadata.json).",
    )
    args = parser.parse_args()

    do_print = args.do_print or (not args.check and not args.apply)

    data, errors = load_and_validate_metadata(METADATA_FILE, repo_override=args.repo)
    if errors or data is None:
        for err in errors:
            print(f"[ERROR] {err}", file=sys.stderr)
        return 1

    target_repo: str = data["repo"]
    desc: str = data["description"]
    homepage: str = data["homepage"]
    topics: list[str] = data["topics"]

    if args.check:
        print(
            f"[OK] .github/repo-metadata.json is valid "
            f"({target_repo}, description: {len(desc)}/350 chars, topics: {len(topics)}/20)."
        )

    patch_json = json.dumps(
        {"description": desc, "homepage": homepage},
        ensure_ascii=False,
        separators=(",", ":"),
    )
    topics_json = json.dumps(
        {"names": topics},
        ensure_ascii=False,
        separators=(",", ":"),
    )

    if do_print:
        print("=== GitHub Repository Metadata (.github/repo-metadata.json) ===")
        print(f"Repository : {target_repo}")
        print(f"Description: {desc} ({len(desc)}/350 chars)")
        print(f"Homepage   : {homepage}")
        print(f"Topics ({len(topics)}/20): {', '.join(topics)}")
        print()
        print("=== Ready-to-Run gh CLI Commands ===")
        print("Direct sync helper:")
        print("  python3 scripts/sync_github_metadata.py --apply")
        print()
        print("GitHub CLI (gh api):")
        ascii_patch = json.dumps(
            {"description": desc, "homepage": homepage},
            ensure_ascii=True,
            separators=(",", ":"),
        ).replace("'", "'\"'\"'")
        escaped_topics = topics_json.replace("'", "'\"'\"'")
        print(
            f"  printf '%s' '{ascii_patch}' | gh api --method PATCH repos/{target_repo} "
            f"-H 'Accept: application/vnd.github+json' --input -"
        )
        print(
            f"  printf '%s' '{escaped_topics}' | gh api --method PUT repos/{target_repo}/topics "
            f"-H 'Accept: application/vnd.github+json' --input -"
        )

    if args.apply:
        patch_bytes = patch_json.encode("utf-8")
        topics_bytes = topics_json.encode("utf-8")
        token = (
            os.environ.get("GH_TOKEN", "").strip()
            or os.environ.get("GITHUB_TOKEN", "").strip()
        )
        gh_exe = _find_gh_executable()
        if gh_exe and _is_gh_authenticated(gh_exe, token):
            rc = _apply_via_gh(gh_exe, target_repo, patch_bytes, topics_bytes)
            if rc != 0:
                return rc
            print(
                f"[OK] Updated GitHub About description, homepage, and {len(topics)} topics for {target_repo}."
            )
            return 0

        if token:
            rc = _apply_via_urllib(token, target_repo, patch_bytes, topics_bytes)
            if rc != 0:
                return rc
            print(
                f"[OK] Updated GitHub About description, homepage, and {len(topics)} topics for {target_repo}."
            )
            return 0

        print(
            "[ERROR] Cannot apply GitHub repository metadata: no authenticated GitHub CLI or API token found.",
            file=sys.stderr,
        )
        print("Action required — choose one of the following:", file=sys.stderr)
        print(
            "  1. Connect the Antigravity GitHub plugin or sign in with GitHub CLI: gh auth login",
            file=sys.stderr,
        )
        print(
            "  2. Or export GITHUB_TOKEN (or GH_TOKEN) with repository administration write access, then re-run:",
            file=sys.stderr,
        )
        print("     python3 scripts/sync_github_metadata.py --apply", file=sys.stderr)
        return 1

    return 0


if __name__ == "__main__":
    sys.exit(main())
