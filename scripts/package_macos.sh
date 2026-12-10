#!/usr/bin/env bash
set -euo pipefail

# HoverDict macOS Release Build, Asset Bundling, Code Signing, Notarization & DMG Packaging Script.

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
export PATH="/opt/homebrew/bin:/usr/local/bin:$PATH"

CONFIG="Release"
SIGN_IDENTITY="-"
NOTARIZE_PROFILE=""
LLAMA_SERVER_PATH=""
NO_LLAMA_SERVER=0
ECDICT_PATH=""
OUT_DIR="$ROOT_DIR/dist"
SKIP_DMG=0
SKIP_TESTS=0

usage() {
    cat <<'EOF'
HoverDict macOS Packaging Script

Usage:
  ./scripts/package_macos.sh [options]

Options:
  --config <Release|Debug>       CMake build configuration (default: Release)
  --sign <identity>              codesign identity (default: "-" for ad-hoc local signing,
                                 or "Developer ID Application: Name (TEAMID)" for release)
  --notarize-profile <profile>   notarytool keychain profile name (requires Developer ID --sign)
  --llama-server <path>          Bundle Metal llama-server binary (and adjacent dylibs/metal libs)
                                 into HoverDict.app/Contents/Resources/runtime/
  --ecdict <path>                Bundle ecdict.hdict into HoverDict.app/Contents/Resources/dicts/
  --out-dir <dir>                Output directory for staged .app & .dmg (default: ./dist)
  --skip-dmg                     Stage & sign HoverDict.app only (skip .dmg creation)
  --skip-tests                   Skip running CTest before packaging
  -h, --help                     Show this help

Examples:
  ./scripts/package_macos.sh
  ./scripts/package_macos.sh --llama-server /opt/homebrew/bin/llama-server --ecdict ./dicts/ecdict.hdict
  ./scripts/package_macos.sh --sign "Developer ID Application: Example (TEAMID)" --notarize-profile AC_PASSWORD
EOF
}

while [[ $# -gt 0 ]]; do
    case "$1" in
        --config)           CONFIG="${2:-Release}"; shift 2 ;;
        --sign)             SIGN_IDENTITY="${2:--}"; shift 2 ;;
        --notarize-profile) NOTARIZE_PROFILE="${2:-}"; shift 2 ;;
        --llama-server)     LLAMA_SERVER_PATH="${2:-}"; shift 2 ;;
        --no-llama-server)  NO_LLAMA_SERVER=1; shift ;;
        --ecdict)           ECDICT_PATH="${2:-}"; shift 2 ;;
        --out-dir)          OUT_DIR="${2:-$ROOT_DIR/dist}"; shift 2 ;;
        --skip-dmg)         SKIP_DMG=1; shift ;;
        --skip-tests)       SKIP_TESTS=1; shift ;;
        -h|--help)          usage; exit 0 ;;
        *)                  echo "Unknown option: $1" >&2; usage >&2; exit 1 ;;
    esac
done

echo "=== 1. Building HoverDict ($CONFIG) ==="
BUILD_ARGS=("--config" "$CONFIG")
if [[ "$SKIP_TESTS" -eq 0 ]]; then
    BUILD_ARGS+=("--test")
fi
"$ROOT_DIR/build.sh" "${BUILD_ARGS[@]}"

LOWER_CFG="$(echo "$CONFIG" | tr '[:upper:]' '[:lower:]')"
SRC_APP="$ROOT_DIR/build/macos-${LOWER_CFG}/HoverDict.app"
if [[ ! -d "$SRC_APP" ]]; then
    echo "ERROR: Built app bundle not found at $SRC_APP" >&2
    exit 1
fi

mkdir -p "$OUT_DIR"
STAGED_APP="$OUT_DIR/HoverDict.app"
rm -rf "$STAGED_APP"
cp -R "$SRC_APP" "$STAGED_APP"

RES_DIR="$STAGED_APP/Contents/Resources"
mkdir -p "$RES_DIR"

echo "=== 2. Bundling Offline Assets & Metal llama-server Runtime ==="
if [[ "$NO_LLAMA_SERVER" -eq 0 && -z "$LLAMA_SERVER_PATH" ]]; then
    if [[ -x "/opt/homebrew/bin/llama-server" ]]; then
        LLAMA_SERVER_PATH="/opt/homebrew/bin/llama-server"
    elif [[ -x "/usr/local/bin/llama-server" ]]; then
        LLAMA_SERVER_PATH="/usr/local/bin/llama-server"
    fi
fi

if [[ -n "$LLAMA_SERVER_PATH" ]]; then
    if [[ ! -x "$LLAMA_SERVER_PATH" ]]; then
        echo "ERROR: --llama-server path is not an executable: $LLAMA_SERVER_PATH" >&2
        exit 1
    fi
    RUNTIME_DIR="$RES_DIR/runtime"
    mkdir -p "$RUNTIME_DIR"
    python3 - "$LLAMA_SERVER_PATH" "$RUNTIME_DIR" <<'PYEOF'
import os, re, shutil, subprocess, sys
from pathlib import Path

llama_bin = Path(os.path.realpath(sys.argv[1]))
runtime_dir = Path(sys.argv[2])
runtime_dir.mkdir(parents=True, exist_ok=True)

# Search roots for @rpath libs and ggml backend plugins
search_dirs = [
    llama_bin.parent,
    llama_bin.parent.parent / "lib",
    Path("/opt/homebrew/opt/llama.cpp/lib"),
    Path("/opt/homebrew/opt/ggml/lib"),
    Path("/opt/homebrew/opt/libomp/lib"),
    Path("/opt/homebrew/opt/openssl@4/lib"),
    Path("/opt/homebrew/opt/openssl@3/lib"),
    Path("/opt/homebrew/lib"),
    Path("/usr/local/opt/llama.cpp/lib"),
    Path("/usr/local/opt/ggml/lib"),
    Path("/usr/local/lib"),
]
plugin_dirs = [
    llama_bin.parent,
    llama_bin.parent.parent / "libexec",
    Path("/opt/homebrew/opt/ggml/libexec"),
    Path("/usr/local/opt/ggml/libexec"),
]

def list_deps(path: Path):
    out = subprocess.check_output(["otool", "-L", str(path)], text=True)
    deps = []
    for line in out.splitlines()[1:]:
        m = re.match(r"^\s*(\S+)\s+\(", line)
        if m:
            deps.append(m.group(1))
    return deps

def resolve_dep(dep: str, referrer: Path):
    if dep.startswith("/System/") or dep.startswith("/usr/lib/"):
        return None
    if dep.startswith("@rpath/"):
        name = dep[len("@rpath/"):]
        for d in [referrer.parent] + search_dirs:
            cand = d / name
            if cand.exists():
                return Path(os.path.realpath(cand))
        return None
    if dep.startswith("@loader_path/") or dep.startswith("@executable_path/"):
        name = dep.split("/", 1)[1]
        cand = referrer.parent / name
        if cand.exists():
            return Path(os.path.realpath(cand))
        return None
    p = Path(dep)
    if p.exists():
        return Path(os.path.realpath(p))
    return None

copied = {} # dst_name -> real_src_path
queue = []

def enqueue_copy(src: Path, dst_name: str):
    if dst_name in copied:
        return
    dst = runtime_dir / dst_name
    shutil.copy2(src, dst)
    os.chmod(dst, 0o755 if dst_name == "llama-server" else 0o644)
    copied[dst_name] = src
    queue.append((dst, src))

enqueue_copy(llama_bin, "llama-server")

# Bundle ggml dynamic backend plugins (Metal GPU, Accelerate BLAS, Apple M1/M2/M3/M4 CPU)
for pdir in plugin_dirs:
    if pdir.is_dir():
        for so in sorted(pdir.glob("libggml-*.so")):
            enqueue_copy(Path(os.path.realpath(so)), so.name)
        for metal in sorted(pdir.glob("*.metal")):
            dst = runtime_dir / metal.name
            if not dst.exists():
                shutil.copy2(metal, dst)

# Recursively copy all non-system dylib dependencies
while queue:
    dst, orig_src = queue.pop(0)
    for dep in list_deps(orig_src):
        real_dep = resolve_dep(dep, orig_src)
        if real_dep is None:
            continue
        dep_name = Path(dep).name
        enqueue_copy(real_dep, dep_name)

# Rewrite install names to @loader_path so runtime/ is 100% self-contained & relocatable
for dst_name, orig_src in copied.items():
    dst = runtime_dir / dst_name
    os.chmod(dst, 0o755)
    if dst_name != "llama-server":
        subprocess.run(["install_name_tool", "-id", f"@loader_path/{dst_name}", str(dst)],
                       stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    for dep in list_deps(dst):
        if dep.startswith("/System/") or dep.startswith("/usr/lib/"):
            continue
        dep_name = Path(dep).name
        if dep_name in copied and dep != f"@loader_path/{dep_name}":
            subprocess.run(["install_name_tool", "-change", dep, f"@loader_path/{dep_name}", str(dst)],
                           check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    subprocess.run(["install_name_tool", "-add_rpath", "@loader_path", str(dst)],
                   stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)

print(f"Bundled self-contained llama-server runtime ({len(copied)} Mach-O files) -> {runtime_dir}")
PYEOF
fi

if [[ -n "$ECDICT_PATH" ]]; then
    if [[ ! -f "$ECDICT_PATH" ]]; then
        echo "ERROR: --ecdict file not found: $ECDICT_PATH" >&2
        exit 1
    fi
    mkdir -p "$RES_DIR/dicts"
    cp "$ECDICT_PATH" "$RES_DIR/dicts/ecdict.hdict"
    echo "Bundled offline dictionary -> $RES_DIR/dicts/ecdict.hdict"
fi

echo "=== 3. Code Signing ($SIGN_IDENTITY) ==="
ENTITLEMENTS="$ROOT_DIR/resources/macos/entitlements.plist"
SIGN_OPTS=(--force --sign "$SIGN_IDENTITY")
if [[ "$SIGN_IDENTITY" != "-" ]]; then
    SIGN_OPTS+=(--timestamp --options runtime --entitlements "$ENTITLEMENTS")
fi

# Sign nested runtime binaries/dylibs/plugins first (inside-out signing requirement)
if [[ -d "$RES_DIR/runtime" ]]; then
    while IFS= read -r -d '' bin; do
        codesign "${SIGN_OPTS[@]}" "$bin"
    done < <(find "$RES_DIR/runtime" -type f \( -name "*.dylib" -o -name "*.so" -o -name "llama-server" \) -print0)
fi

if [[ "$SIGN_IDENTITY" == "-" ]]; then
    # Use a bundle-identifier designated requirement for ad-hoc local builds so subsequent local
    # rebuilds keep a consistent code-signing identity instead of changing CDHash on every build.
    codesign "${SIGN_OPTS[@]}" -r='designated => identifier "com.hoverdict.app"' "$STAGED_APP"
else
    codesign "${SIGN_OPTS[@]}" "$STAGED_APP"
fi
codesign --verify --deep --strict --verbose=2 "$STAGED_APP"
echo "Code signing verified OK."

ARCH="$(uname -m)"
VER="$(/usr/libexec/PlistBuddy -c 'Print :CFBundleShortVersionString' "$STAGED_APP/Contents/Info.plist" 2>/dev/null || echo "1.0.0")"

if [[ "$SKIP_DMG" -eq 0 ]]; then
    echo "=== 4. Creating Distributable DMG ==="
    DMG_STAGE="$OUT_DIR/.dmg_stage"
    DMG_PATH="$OUT_DIR/HoverDict-${VER}-macos-${ARCH}.dmg"
    rm -rf "$DMG_STAGE" "$DMG_PATH"
    mkdir -p "$DMG_STAGE"
    cp -R "$STAGED_APP" "$DMG_STAGE/HoverDict.app"
    ln -s /Applications "$DMG_STAGE/Applications"

    hdiutil create -volname "HoverDict" \
        -srcfolder "$DMG_STAGE" \
        -ov -format UDZO \
        "$DMG_PATH"
    rm -rf "$DMG_STAGE"

    if [[ "$SIGN_IDENTITY" != "-" ]]; then
        codesign --force --sign "$SIGN_IDENTITY" --timestamp "$DMG_PATH"
    fi
    echo "Created DMG: $DMG_PATH"

    if [[ -n "$NOTARIZE_PROFILE" ]]; then
        if [[ "$SIGN_IDENTITY" == "-" ]]; then
            echo "ERROR: Notarization requires a Developer ID --sign identity (not ad-hoc '-')." >&2
            exit 1
        fi
        echo "=== 5. Submitting DMG for Apple Notarization ==="
        xcrun notarytool submit "$DMG_PATH" --keychain-profile "$NOTARIZE_PROFILE" --wait
        xcrun stapler staple "$DMG_PATH"
        xcrun stapler validate "$DMG_PATH"
        echo "Notarization & stapling complete."
    fi
fi

echo ""
echo "Packaging complete!"
echo "  App: $STAGED_APP"
if [[ "$SKIP_DMG" -eq 0 ]]; then
    echo "  DMG: $OUT_DIR/HoverDict-${VER}-macos-${ARCH}.dmg"
fi
