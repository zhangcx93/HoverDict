#!/usr/bin/env python3
"""
HoverDict cross-platform all-in-one build, test, doctor, and QA helper.

Works identically on Windows (PowerShell/cmd via `uv run python scripts/dev.py` or `python`)
and macOS (`python3 scripts/dev.py`).

Examples:
    python3 scripts/dev.py doctor
    python3 scripts/dev.py all
    python3 scripts/dev.py build --config Debug --core-only
    python3 scripts/dev.py test --config Release
    python3 scripts/dev.py qa
    python3 scripts/dev.py clean
"""

from __future__ import annotations

import argparse
import os
import platform
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
SYSTEM = platform.system()  # "Windows", "Darwin", "Linux"


def print_banner(title: str) -> None:
    print(f"\n=== {title} ===", flush=True)


def find_vs_vcvars() -> Path | None:
    if SYSTEM != "Windows":
        return None
    pf86 = os.environ.get("ProgramFiles(x86)", r"C:\Program Files (x86)")
    vswhere = Path(pf86) / "Microsoft Visual Studio" / "Installer" / "vswhere.exe"
    if not vswhere.exists():
        return None
    res = subprocess.run(
        [str(vswhere), "-products", "*", "-latest", "-property", "installationPath"],
        capture_output=True,
        text=True,
        check=False,
    )
    vs_path = res.stdout.strip()
    if not vs_path:
        return None
    vcvars = Path(vs_path) / "VC" / "Auxiliary" / "Build" / "vcvars64.bat"
    return vcvars if vcvars.exists() else None


def stop_running_hoverdict() -> None:
    if SYSTEM == "Windows":
        subprocess.run(
            ["taskkill", "/F", "/IM", "HoverDict.exe"],
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
            check=False,
        )
    elif SYSTEM == "Darwin":
        subprocess.run(
            ["pkill", "-x", "HoverDict"],
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
            check=False,
        )


def clean_stale_msvc_objects(build_dir: Path) -> None:
    """Guard against CMake/NMake keeping stale .obj files without .obj.d."""
    cmake_files = build_dir / "CMakeFiles"
    if not cmake_files.exists():
        return
    removed = 0
    for obj in cmake_files.rglob("*.obj"):
        dep = Path(str(obj) + ".d")
        if not dep.exists():
            try:
                obj.unlink()
                removed += 1
            except OSError:
                pass
    if removed:
        print(f"Removed {removed} stale .obj file(s) without .obj.d")


def default_build_dir(config: str, core_only: bool) -> Path:
    if SYSTEM == "Windows":
        if config.lower() == "release" and not core_only:
            return ROOT / "build"
        suffix = f"win-{config.lower()}" + ("-core" if core_only else "")
        return ROOT / "build" / suffix
    if SYSTEM == "Darwin":
        suffix = f"macos-{config.lower()}" + ("-core" if core_only else "")
        return ROOT / "build" / suffix
    return ROOT / "build" / f"host-{config.lower()}"


def run_windows_vcvars(commands: list[str], cwd: Path = ROOT) -> int:
    vcvars = find_vs_vcvars()
    if not vcvars:
        print("ERROR: Visual Studio / Build Tools (vcvars64.bat) not found.", file=sys.stderr)
        return 1
    chained = f'call "{vcvars}" >nul && ' + " && ".join(commands)
    sys.stdout.flush()
    proc = subprocess.run(chained, shell=True, cwd=str(cwd))
    return proc.returncode


def pick_unix_generator() -> str:
    return "Ninja" if shutil.which("ninja") else "Unix Makefiles"


def stage_windows_release(build_dir: Path) -> None:
    exe = build_dir / "HoverDict.exe"
    rel_dir = ROOT / "release"
    if not exe.exists() or not rel_dir.exists():
        return
    stop_running_hoverdict()
    dst = rel_dir / "HoverDict.exe"
    shutil.copy2(exe, dst)
    size_kb = exe.stat().st_size / 1024.0
    print(f"Staged {dst} ({size_kb:.1f} KB)")


def cmd_doctor(_args: argparse.Namespace) -> int:
    print_banner("HoverDict Environment Doctor")
    print(f"OS:           {SYSTEM} ({platform.platform()})")
    print(f"Arch:         {platform.machine()}")
    print(f"Python:       {sys.version.split()[0]} ({sys.executable})")
    print(f"Repo root:    {ROOT}")

    ok = True
    if SYSTEM == "Windows":
        vcvars = find_vs_vcvars()
        print(f"VS vcvars64:  {vcvars if vcvars else 'MISSING'}")
        if not vcvars:
            ok = False
        else:
            run_windows_vcvars(["cmake --version", "where cl", "where nmake"])
        rel_dir = ROOT / "release"
        print(f"release/:     {'present' if rel_dir.exists() else 'not created'}")
        print(f"  ecdict:     {'OK' if (rel_dir / 'dicts' / 'ecdict.hdict').exists() else 'missing'}")
        print(f"  llama:      {'OK' if (rel_dir / 'runtime' / 'llama-server.exe').exists() else 'missing'}")
    elif SYSTEM == "Darwin":
        for tool in ("clang++", "cmake", "ctest", "ninja", "xcode-select"):
            path = shutil.which(tool)
            print(f"{tool:12s}: {path if path else 'MISSING'}")
            if tool in ("clang++", "cmake") and not path:
                ok = False
        mac_ver = subprocess.run(["sw_vers", "-productVersion"], capture_output=True, text=True, check=False)
        if mac_ver.returncode == 0:
            print(f"macOS ver:    {mac_ver.stdout.strip()}")
        print("\nmacOS runtime notes:")
        print("  - Grant Screen Recording + Accessibility / Input Monitoring to HoverDict (or Terminal during dev).")
        print("  - Recommended Day-1 verification: ./build.sh --core-only --test")
        print("  - Full macOS bundle build:        ./build.sh --test")
    else:
        print("Unsupported host OS (HoverDict targets Windows and macOS).")
        ok = False

    return 0 if ok else 1


def do_build(config: str, build_dir: Path, clean: bool, core_only: bool, stage: bool) -> int:
    stop_running_hoverdict()

    if clean and build_dir.exists():
        print(f"Cleaning build directory: {build_dir}")
        shutil.rmtree(build_dir, ignore_errors=True)

    app_flag = "OFF" if core_only else "ON"

    if SYSTEM == "Windows":
        clean_stale_msvc_objects(build_dir)
        configure = (
            f'cmake -S "{ROOT}" -B "{build_dir}" -G "NMake Makefiles" '
            f'-DCMAKE_BUILD_TYPE={config} -DHOVERDICT_BUILD_APP={app_flag}'
        )
        build_cmd = f'cmake --build "{build_dir}"'
        print_banner(f"Configuring & Building ({config}, core_only={core_only})")
        rc = run_windows_vcvars([configure, build_cmd])
        if rc != 0:
            return rc
        if stage and not core_only:
            stage_windows_release(build_dir)
        return 0

    if SYSTEM == "Darwin":
        gen = pick_unix_generator()
        print_banner(f"Configuring & Building macOS ({config}, {gen}, core_only={core_only})")
        cfg_cmd = [
            "cmake",
            "-S", str(ROOT),
            "-B", str(build_dir),
            "-G", gen,
            f"-DCMAKE_BUILD_TYPE={config}",
            f"-DHOVERDICT_BUILD_APP={app_flag}",
        ]
        if subprocess.run(cfg_cmd, cwd=str(ROOT)).returncode != 0:
            return 1
        jobs = str(max(2, os.cpu_count() or 4))
        bld_cmd = ["cmake", "--build", str(build_dir), "--parallel", jobs]
        if subprocess.run(bld_cmd, cwd=str(ROOT)).returncode != 0:
            return 1
        app_bundle = build_dir / "HoverDict.app"
        if not core_only and app_bundle.exists():
            print(f"\nBuilt macOS bundle: {app_bundle}")
        return 0

    print(f"Unsupported OS: {SYSTEM}", file=sys.stderr)
    return 1


def do_test(build_dir: Path) -> int:
    print_banner("Running HoverDict Unit Tests (CTest)")
    if SYSTEM == "Windows":
        rc = run_windows_vcvars([f'ctest --test-dir "{build_dir}" --output-on-failure -V'])
        return rc
    proc = subprocess.run(["ctest", "--test-dir", str(build_dir), "--output-on-failure", "-V"], cwd=str(ROOT))
    return proc.returncode


def do_qa(build_dir: Path) -> int:
    if SYSTEM != "Windows":
        print("Live GUI QA runner is currently implemented for Windows only; run `test` for cross-platform core tests.")
        return 0
    stop_running_hoverdict()
    rel_dir = ROOT / "release"
    rel_exe = rel_dir / "HoverDict.exe"
    if not rel_exe.exists():
        print(f"ERROR: {rel_exe} not found. Run `build` first.", file=sys.stderr)
        return 1
    qa_dir = build_dir / "qa_out"
    qa_dir.mkdir(parents=True, exist_ok=True)
    print_banner("Running Live QA & Anti-Freeze Suite")
    proc = subprocess.run([str(rel_exe), "--qa-test", str(qa_dir)], cwd=str(rel_dir))
    report = qa_dir / "qa_report.txt"
    if report.exists():
        print(report.read_text(encoding="utf-8", errors="replace"))
    return proc.returncode


def main() -> int:
    parser = argparse.ArgumentParser(description="HoverDict cross-platform build & test runner")
    sub = parser.add_subparsers(dest="command", required=True)

    sub.add_parser("doctor", help="Inspect host toolchain and runtime assets")

    for name, help_text in (
        ("build", "Configure and compile HoverDict"),
        ("test", "Build (unless --no-build) and run CTest unit tests"),
        ("all", "Build, run unit tests, and stage release binary"),
        ("qa", "Run live GUI QA suite (Windows)"),
        ("clean", "Remove build artifacts"),
    ):
        p = sub.add_parser(name, help=help_text)
        p.add_argument("--config", default="Release", choices=["Release", "Debug"])
        p.add_argument("--build-dir", type=Path, default=None)
        p.add_argument("--core-only", action="store_true", help="Build hoverdict_core + tests only")
        p.add_argument("--clean", action="store_true", help="Remove build directory before configuring")
        if name == "test":
            p.add_argument("--no-build", action="store_true", help="Skip build step before running tests")
        if name in ("build", "all"):
            p.add_argument("--no-stage", action="store_true", help="Do not copy HoverDict.exe into release/")

    args = parser.parse_args()
    if args.command == "doctor":
        return cmd_doctor(args)

    build_dir = args.build_dir or default_build_dir(args.config, args.core_only)

    if args.command == "clean":
        stop_running_hoverdict()
        if build_dir.exists():
            print(f"Removing {build_dir}...")
            shutil.rmtree(build_dir, ignore_errors=True)
        else:
            print(f"Nothing to clean at {build_dir}")
        return 0

    if args.command == "build":
        return do_build(args.config, build_dir, args.clean, args.core_only, not args.no_stage)

    if args.command == "test":
        if not args.no_build:
            rc = do_build(args.config, build_dir, args.clean, args.core_only, stage=False)
            if rc != 0:
                return rc
        return do_test(build_dir)

    if args.command == "all":
        rc = do_build(args.config, build_dir, args.clean, args.core_only, not args.no_stage)
        if rc != 0:
            return rc
        return do_test(build_dir)

    if args.command == "qa":
        return do_qa(build_dir)

    return 1


if __name__ == "__main__":
    raise SystemExit(main())
