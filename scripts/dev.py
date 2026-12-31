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
import re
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


def pick_windows_generator(vcvars: Path | None) -> str:
    if shutil.which("ninja"):
        return "Ninja"
    if vcvars is not None:
        vs_root = vcvars.parent.parent.parent.parent
        vs_ninja = vs_root / "Common7" / "IDE" / "CommonExtensions" / "Microsoft" / "CMake" / "Ninja" / "ninja.exe"
        if vs_ninja.exists():
            return "Ninja"
    return "NMake Makefiles"


def reset_cmake_metadata_if_generator_changed(build_dir: Path, generator: str) -> bool:
    """Return True if configure is required; wipe stale CMake cache metadata on generator switch."""
    cache_path = build_dir / "CMakeCache.txt"
    if not cache_path.exists():
        return True
    cache_text = cache_path.read_text(encoding="utf-8", errors="replace")
    m = re.search(r"^CMAKE_GENERATOR:INTERNAL=(.+)$", cache_text, flags=re.MULTILINE)
    cached_gen = m.group(1).strip() if m else ""
    if cached_gen and cached_gen != generator:
        print(f"Switching CMake generator ({cached_gen} -> {generator})...")
        for name in ("CMakeCache.txt", "CMakeFiles", "Makefile", "cmake_install.cmake", "build.ninja", ".ninja_deps", ".ninja_log", "CTestTestfile.cmake"):
            p = build_dir / name
            if p.is_dir():
                shutil.rmtree(p, ignore_errors=True)
            elif p.exists():
                p.unlink(missing_ok=True)
        return True
    return False


def is_cmake_already_configured(build_dir: Path, generator: str, config: str, app_flag: str) -> bool:
    cache_path = build_dir / "CMakeCache.txt"
    manifest = build_dir / ("build.ninja" if generator == "Ninja" else "Makefile")
    if not cache_path.exists() or not manifest.exists():
        return False
    cache_text = cache_path.read_text(encoding="utf-8", errors="replace")
    return (
        re.search(rf"^CMAKE_GENERATOR:INTERNAL={re.escape(generator)}\r?$", cache_text, re.MULTILINE) is not None
        and re.search(rf"^CMAKE_BUILD_TYPE:STRING={re.escape(config)}\r?$", cache_text, re.MULTILINE) is not None
        and re.search(rf"^HOVERDICT_BUILD_APP:BOOL={re.escape(app_flag)}\r?$", cache_text, re.MULTILINE) is not None
    )


def pick_unix_generator() -> str:
    return "Ninja" if shutil.which("ninja") else "Unix Makefiles"


def detect_macos_sign_identity() -> tuple[str, str, bool]:
    """Return (codesign_identity_arg, human_label, is_developer_id) for local macOS builds."""
    out = ""
    res = subprocess.run(
        ["security", "find-identity", "-p", "codesigning"],
        capture_output=True,
        text=True,
        check=False,
    )
    if res.returncode == 0:
        out = res.stdout

    line_re = re.compile(r'^\s*\d+\)\s+([0-9A-Fa-f]{40})\s+"([^"]+)"(.*)$')
    entries: list[tuple[str, str, str]] = []
    for raw_line in out.splitlines():
        m = line_re.match(raw_line)
        if not m:
            continue
        sha1, cn, suffix = m.group(1).upper(), m.group(2), m.group(3)
        if "CSSMERR_TP_CERT_EXPIRED" in suffix or "CSSMERR_TP_CERT_REVOKED" in suffix:
            continue
        entries.append((sha1, cn, suffix))

    env_id = os.environ.get("HOVERDICT_MACOS_SIGN_IDENTITY", "").strip()
    if env_id:
        if env_id == "-":
            return ("-", "ad-hoc (- via HOVERDICT_MACOS_SIGN_IDENTITY)", False)
        for sha1, cn, _ in entries:
            if env_id.upper() == sha1 or env_id in cn:
                is_dev_id = "Developer ID Application" in cn
                return (sha1, f'"{cn}" ({sha1})', is_dev_id)
        is_dev_id = "Developer ID Application" in env_id
        return (env_id, env_id, is_dev_id)

    for preferred in ("HoverDict Open Source Signing", "Developer ID Application"):
        for sha1, cn, _ in entries:
            if preferred in cn:
                is_dev_id = "Developer ID Application" in cn
                return (sha1, f'"{cn}" ({sha1})', is_dev_id)

    return ("-", "ad-hoc (-, no HoverDict signing certificate in Keychain)", False)


def sign_macos_app_bundle(app_bundle: Path, config: str) -> int:
    """Sign macOS .app bundle so TCC permissions persist across local recompiles."""
    sign_id, label, is_dev_id = detect_macos_sign_identity()
    entitlements = ROOT / "resources" / "macos" / "entitlements.plist"
    print(f"Code signing {app_bundle.name} with {label}...")

    base_opts = ["codesign", "--force", "--sign", sign_id]
    lib_opts = list(base_opts)
    exec_opts = list(base_opts)

    if sign_id != "-":
        ts_flag = "--timestamp" if is_dev_id else "--timestamp=none"
        lib_opts.append(ts_flag)
        exec_opts.append(ts_flag)
        if config.lower() != "debug":
            exec_opts.extend(["--options", "runtime"])
        if entitlements.exists():
            exec_opts.extend(["--entitlements", str(entitlements)])

    runtime_dir = app_bundle / "Contents" / "Resources" / "runtime"
    if runtime_dir.is_dir():
        for item in sorted(runtime_dir.rglob("*")):
            if not item.is_file():
                continue
            if item.name == "llama-server":
                if subprocess.run(exec_opts + [str(item)]).returncode != 0:
                    return 1
            elif item.suffix in (".dylib", ".so"):
                if subprocess.run(lib_opts + [str(item)]).returncode != 0:
                    return 1

    if sign_id == "-":
        app_cmd = base_opts + ["-r=designated => identifier \"com.hoverdict.app\"", str(app_bundle)]
    else:
        app_cmd = exec_opts + [str(app_bundle)]

    if subprocess.run(app_cmd).returncode != 0:
        return 1
    return subprocess.run(["codesign", "--verify", "--deep", "--strict", str(app_bundle)]).returncode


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
            run_windows_vcvars(["cmake --version", "where cl", "where ninja"])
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
        _, sign_label, _ = detect_macos_sign_identity()
        print(f"codesign id:  {sign_label}")
        print("\nmacOS runtime notes:")
        print("  - Grant Screen Recording + Accessibility / Input Monitoring to HoverDict (or Terminal during dev).")
        print("  - Recommended Day-1 verification: ./build.sh --core-only --test")
        print("  - Full macOS bundle build:        ./build.sh --test")
    else:
        print("Unsupported host OS (HoverDict targets Windows and macOS).")
        ok = False

    return 0 if ok else 1


def do_build(config: str, build_dir: Path, clean: bool, core_only: bool, stage: bool, include_tests: bool = False) -> int:
    stop_running_hoverdict()

    if clean and build_dir.exists():
        print(f"Cleaning build directory: {build_dir}")
        shutil.rmtree(build_dir, ignore_errors=True)

    app_flag = "OFF" if core_only else "ON"

    if SYSTEM == "Windows":
        vcvars = find_vs_vcvars()
        gen = pick_windows_generator(vcvars)
        reset_cmake_metadata_if_generator_changed(build_dir, gen)
        if gen == "NMake Makefiles":
            clean_stale_msvc_objects(build_dir)
        targets = "hoverdict_tests" if core_only else ("HoverDict hoverdict_tests" if include_tests else "HoverDict")
        cmds: list[str] = []
        if not is_cmake_already_configured(build_dir, gen, config, app_flag):
            cmds.append(
                f'cmake -S "{ROOT}" -B "{build_dir}" -G "{gen}" '
                f'-DCMAKE_BUILD_TYPE={config} -DHOVERDICT_BUILD_APP={app_flag}'
            )
        cmds.append(f'cmake --build "{build_dir}" --target {targets}')
        print_banner(f"Building ({config}, {gen}, core_only={core_only})")
        rc = run_windows_vcvars(cmds)
        if rc != 0:
            return rc
        if stage and not core_only:
            stage_windows_release(build_dir)
        return 0

    if SYSTEM == "Darwin":
        gen = pick_unix_generator()
        reset_cmake_metadata_if_generator_changed(build_dir, gen)
        print_banner(f"Building macOS ({config}, {gen}, core_only={core_only})")
        if not is_cmake_already_configured(build_dir, gen, config, app_flag):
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
        targets = ["hoverdict_tests"] if core_only else (["HoverDict", "hoverdict_tests"] if include_tests else ["HoverDict"])
        bld_cmd = ["cmake", "--build", str(build_dir), "--parallel", jobs, "--target"] + targets
        if subprocess.run(bld_cmd, cwd=str(ROOT)).returncode != 0:
            return 1
        app_bundle = build_dir / "HoverDict.app"
        if not core_only and app_bundle.exists():
            if sign_macos_app_bundle(app_bundle, config) != 0:
                print(f"ERROR: Failed to code-sign {app_bundle}", file=sys.stderr)
                return 1
            print(f"\nBuilt & signed macOS bundle: {app_bundle}")
        return 0

    print(f"Unsupported OS: {SYSTEM}", file=sys.stderr)
    return 1


def do_test(build_dir: Path, test_filter: str = "") -> int:
    if test_filter:
        print_banner(f"Running Filtered HoverDict Tests (--filter={test_filter})")
        exe_name = "hoverdict_tests.exe" if SYSTEM == "Windows" else "hoverdict_tests"
        proc = subprocess.run([str(build_dir / exe_name), f"--filter={test_filter}"], cwd=str(ROOT))
        return proc.returncode
    print_banner("Running HoverDict Unit Tests (CTest)")
    if SYSTEM == "Windows":
        rc = run_windows_vcvars([f'ctest --test-dir "{build_dir}" --output-on-failure -V'])
        return rc
    proc = subprocess.run(["ctest", "--test-dir", str(build_dir), "--output-on-failure", "-V"], cwd=str(ROOT))
    return proc.returncode


def do_qa(build_dir: Path, smoke: bool = False, qa_filter: str = "") -> int:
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
    cmd = [str(rel_exe), "--qa-test", str(qa_dir)]
    if smoke:
        cmd.append("--qa-smoke")
    if qa_filter:
        cmd.append(f"--qa-filter={qa_filter}")
    print_banner("Running Fast Smoke QA" if smoke else "Running Live QA & Anti-Freeze Suite")
    proc = subprocess.run(cmd, cwd=str(rel_dir))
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
            p.add_argument("--filter", default="", help="Substring filter passed to hoverdict_tests --filter=")
        if name == "all":
            p.add_argument("--filter", default="", help="Substring filter passed to hoverdict_tests --filter=")
        if name == "qa":
            p.add_argument("--smoke", action="store_true", help="Run fast isolated hidden-desktop smoke QA (~2-3s)")
            p.add_argument("--filter", default="", help="Comma-separated QA section filter")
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
        return do_build(args.config, build_dir, args.clean, args.core_only, not args.no_stage, include_tests=False)

    if args.command == "test":
        if not args.no_build:
            rc = do_build(args.config, build_dir, args.clean, args.core_only, stage=False, include_tests=True)
            if rc != 0:
                return rc
        return do_test(build_dir, args.filter)

    if args.command == "all":
        rc = do_build(args.config, build_dir, args.clean, args.core_only, not args.no_stage, include_tests=True)
        if rc != 0:
            return rc
        return do_test(build_dir, args.filter)

    if args.command == "qa":
        return do_qa(build_dir, args.smoke, args.filter)

    return 1


if __name__ == "__main__":
    raise SystemExit(main())
