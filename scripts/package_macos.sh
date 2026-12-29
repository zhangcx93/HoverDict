#!/usr/bin/env bash
set -euo pipefail

# HoverDict macOS Release Build, Asset Bundling, Code Signing, Notarization & DMG Packaging Script.

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
export PATH="/opt/homebrew/bin:/usr/local/bin:$PATH"

CONFIG="Release"
TARGET_ARCH=""
SIGN_IDENTITY="${HOVERDICT_MACOS_SIGN_IDENTITY:-}"
SIGN_EXPLICIT=0
SIGN_KEYCHAIN=""
NOTARIZE_PROFILE=""
LLAMA_SERVER_PATH=""
BUNDLE_HOMEBREW_LLAMA=0
ECDICT_PATH=""
GITHUB_REPO="zhangcx93/HoverDict"
OUT_DIR="$ROOT_DIR/dist"
SKIP_DMG=0
SKIP_UPDATE_TAR=0
SKIP_TESTS=0

usage() {
    cat <<'EOF'
HoverDict macOS Packaging Script

Usage:
  ./scripts/package_macos.sh [options]

Options:
  --config <Release|Debug>       CMake build configuration (default: Release)
  --arch <arm64|x64>             Target macOS architecture (default: host architecture; supports cross-compiling arm64/x64)
  --sign <identity>              codesign identity (default: $HOVERDICT_MACOS_SIGN_IDENTITY, or
                                 auto-detected "HoverDict Open Source Signing" in Keychain, or "-"
                                 for ad-hoc signing; accepts a self-signed cert name/SHA-1 or
                                 "Developer ID Application: Name (TEAMID)")
  --keychain <path>              Keychain path containing the signing identity (for CI temp keychains)
  --notarize-profile <profile>   notarytool keychain profile name (requires Developer ID --sign)
  --llama-server <path>          Explicitly bundle Metal llama-server binary (and adjacent dylibs)
                                 into HoverDict.app/Contents/Resources/runtime/ (by default HoverDict
                                 downloads llama.cpp on demand only when Built-in Local AI is chosen)
  --bundle-homebrew-llama        Auto-detect and bundle Homebrew llama-server if installed
  --ecdict <path>                Bundle ecdict.hdict into HoverDict.app/Contents/Resources/dicts/
  --github-repo <owner/repo>     GitHub repo embedded for update checks (default: zhangcx93/HoverDict)
  --out-dir <dir>                Output directory for staged .app, .dmg & update .tar.gz (default: ./dist)
  --skip-dmg                     Stage & sign HoverDict.app only (skip .dmg creation)
  --skip-update-tar              Skip minimal update .tar.gz creation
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
        --arch)             TARGET_ARCH="${2:-}"; shift 2 ;;
        --sign)             SIGN_IDENTITY="${2:--}"; SIGN_EXPLICIT=1; shift 2 ;;
        --keychain)         SIGN_KEYCHAIN="${2:-}"; shift 2 ;;
        --notarize-profile) NOTARIZE_PROFILE="${2:-}"; shift 2 ;;
        --llama-server)           LLAMA_SERVER_PATH="${2:-}"; shift 2 ;;
        --bundle-homebrew-llama)  BUNDLE_HOMEBREW_LLAMA=1; shift ;;
        --no-llama-server)        BUNDLE_HOMEBREW_LLAMA=0; LLAMA_SERVER_PATH=""; shift ;;
        --ecdict)                 ECDICT_PATH="${2:-}"; shift 2 ;;
        --github-repo)            GITHUB_REPO="${2:-zhangcx93/HoverDict}"; shift 2 ;;
        --out-dir)                OUT_DIR="${2:-$ROOT_DIR/dist}"; shift 2 ;;
        --skip-dmg)               SKIP_DMG=1; shift ;;
        --skip-update-tar)        SKIP_UPDATE_TAR=1; shift ;;
        --skip-tests)             SKIP_TESTS=1; shift ;;
        -h|--help)          usage; exit 0 ;;
        *)                  echo "Unknown option: $1" >&2; usage >&2; exit 1 ;;
    esac
done

HOST_RAW_ARCH="$(uname -m)"
if [[ "$HOST_RAW_ARCH" == "x86_64" ]]; then
    HOST_ARCH="x64"
else
    HOST_ARCH="$HOST_RAW_ARCH"
fi

CMAKE_ARCH=""
if [[ -z "$TARGET_ARCH" ]]; then
    ARCH="$HOST_ARCH"
elif [[ "$TARGET_ARCH" == "arm64" || "$TARGET_ARCH" == "aarch64" ]]; then
    ARCH="arm64"
    CMAKE_ARCH="arm64"
elif [[ "$TARGET_ARCH" == "x64" || "$TARGET_ARCH" == "x86_64" ]]; then
    ARCH="x64"
    CMAKE_ARCH="x86_64"
else
    echo "ERROR: Unsupported --arch '$TARGET_ARCH' (expected arm64 or x64)" >&2
    exit 1
fi

CROSS_COMPILING=0
if [[ "$ARCH" != "$HOST_ARCH" ]]; then
    CROSS_COMPILING=1
fi

echo "=== 1. Building HoverDict ($CONFIG, target=$ARCH, host=$HOST_ARCH) ==="
LOWER_CFG="$(echo "$CONFIG" | tr '[:upper:]' '[:lower:]')"
BUILD_DIR="$ROOT_DIR/build/macos-${LOWER_CFG}-${ARCH}"
GEN="Unix Makefiles"
if command -v ninja >/dev/null 2>&1; then
    GEN="Ninja"
fi
BUILD_TESTS_FLAG="ON"
if [[ "$SKIP_TESTS" -eq 1 || "$CROSS_COMPILING" -eq 1 ]]; then
    BUILD_TESTS_FLAG="OFF"
fi
CMAKE_EXTRA_ARGS=()
if [[ -n "$CMAKE_ARCH" ]]; then
    CMAKE_EXTRA_ARGS+=(-DCMAKE_OSX_ARCHITECTURES="$CMAKE_ARCH")
fi
pkill -x HoverDict 2>/dev/null || true
cmake -S "$ROOT_DIR" -B "$BUILD_DIR" -G "$GEN" \
    -DCMAKE_BUILD_TYPE="$CONFIG" \
    -DHOVERDICT_BUILD_APP=ON \
    -DHOVERDICT_BUILD_TESTS="$BUILD_TESTS_FLAG" \
    -DHOVERDICT_GITHUB_REPO="$GITHUB_REPO" \
    "${CMAKE_EXTRA_ARGS[@]}"
JOBS="$(sysctl -n hw.ncpu 2>/dev/null || echo 4)"
BUILD_LOG="$BUILD_DIR/build_output.log"
set +e
cmake --build "$BUILD_DIR" --parallel "$JOBS" 2>&1 | tee "$BUILD_LOG"
BUILD_RC=${PIPESTATUS[0]}
set -e
if [[ "$BUILD_RC" -ne 0 ]]; then
    if [[ "${GITHUB_ACTIONS:-}" == "true" ]]; then
        grep -E 'error:|ld: symbol|undefined symbol' "$BUILD_LOG" | head -n 20 | while IFS= read -r line; do
            echo "::error::${line}"
        done
    fi
    exit "$BUILD_RC"
fi
if [[ -n "$CMAKE_ARCH" ]]; then
    BUILT_ARCHS="$(lipo -archs "$BUILD_DIR/HoverDict.app/Contents/MacOS/HoverDict")"
    echo "Verified Mach-O architecture(s): $BUILT_ARCHS"
    if [[ "$BUILT_ARCHS" != "$CMAKE_ARCH" ]]; then
        echo "ERROR: Expected Mach-O arch '$CMAKE_ARCH', got '$BUILT_ARCHS'" >&2
        exit 1
    fi
fi
if [[ "$SKIP_TESTS" -eq 0 && "$CROSS_COMPILING" -eq 0 ]]; then
    CTEST_LOG="$BUILD_DIR/ctest_output.log"
    set +e
    ctest --test-dir "$BUILD_DIR" --output-on-failure -V 2>&1 | tee "$CTEST_LOG"
    CTEST_RC=${PIPESTATUS[0]}
    set -e
    if [[ "$CTEST_RC" -ne 0 ]]; then
        if [[ "${GITHUB_ACTIONS:-}" == "true" ]]; then
            grep -E '\[FAIL\]|test\(s\) FAILED|SegFault|Abort|Timeout|Exception' "$CTEST_LOG" | head -n 20 | while IFS= read -r line; do
                echo "::error::${line#1: }"
            done
        fi
        exit "$CTEST_RC"
    fi
fi

SRC_APP="$BUILD_DIR/HoverDict.app"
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

echo "=== 2. Bundling Optional Offline Assets ==="
if [[ "$BUNDLE_HOMEBREW_LLAMA" -eq 1 && -z "$LLAMA_SERVER_PATH" ]]; then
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

if [[ "$SIGN_EXPLICIT" -eq 0 && -z "$SIGN_IDENTITY" ]]; then
    if [[ -n "$SIGN_KEYCHAIN" ]]; then
        AUTO_IDENT_LIST="$(security find-identity -p codesigning "$SIGN_KEYCHAIN" 2>/dev/null || true)"
    else
        AUTO_IDENT_LIST="$(security find-identity -p codesigning 2>/dev/null || true)"
    fi
    AUTO_SHA1="$(printf '%s\n' "$AUTO_IDENT_LIST" | grep -F '"HoverDict Open Source Signing"' | grep -vE 'CERT_EXPIRED|CERT_REVOKED' | awk '{print $2; exit}' || true)"
    if [[ -n "$AUTO_SHA1" ]]; then
        SIGN_IDENTITY="$AUTO_SHA1"
    else
        SIGN_IDENTITY="-"
    fi
fi
if [[ -z "$SIGN_IDENTITY" ]]; then
    SIGN_IDENTITY="-"
fi

echo "=== 3. Code Signing ($SIGN_IDENTITY) ==="
ENTITLEMENTS="$ROOT_DIR/resources/macos/entitlements.plist"
IS_DEVELOPER_ID=0
if [[ "$SIGN_IDENTITY" != "-" ]]; then
    if [[ -n "$SIGN_KEYCHAIN" ]]; then
        MATCHED_LINE="$(security find-identity -p codesigning "$SIGN_KEYCHAIN" 2>/dev/null | grep -F "$SIGN_IDENTITY" | head -n 1 || true)"
    else
        MATCHED_LINE="$(security find-identity -p codesigning 2>/dev/null | grep -F "$SIGN_IDENTITY" | head -n 1 || true)"
    fi
    if [[ "$SIGN_IDENTITY" == *"Developer ID Application"* || "$MATCHED_LINE" == *"Developer ID Application"* ]]; then
        IS_DEVELOPER_ID=1
        echo "Signing mode: Apple Developer ID (hardened runtime + secure timestamp)"
    else
        echo "Signing mode: Persistent self-signed certificate (hardened runtime, stable cert leaf hash)"
    fi
else
    echo "Signing mode: Ad-hoc local signing (-)"
fi

SIGN_BASE_OPTS=(--force --sign "$SIGN_IDENTITY")
if [[ -n "$SIGN_KEYCHAIN" ]]; then
    SIGN_BASE_OPTS+=(--keychain "$SIGN_KEYCHAIN")
fi

SIGN_LIB_OPTS=("${SIGN_BASE_OPTS[@]}")
SIGN_EXEC_OPTS=("${SIGN_BASE_OPTS[@]}")
if [[ "$SIGN_IDENTITY" != "-" ]]; then
    if [[ "$IS_DEVELOPER_ID" -eq 1 ]]; then
        SIGN_LIB_OPTS+=(--timestamp)
        SIGN_EXEC_OPTS+=(--timestamp --options runtime --entitlements "$ENTITLEMENTS")
    else
        SIGN_LIB_OPTS+=(--timestamp=none)
        SIGN_EXEC_OPTS+=(--timestamp=none --options runtime --entitlements "$ENTITLEMENTS")
    fi
fi

# Sign nested runtime binaries/dylibs/plugins first (inside-out signing requirement)
if [[ -d "$RES_DIR/runtime" ]]; then
    while IFS= read -r -d '' bin; do
        if [[ "$(basename "$bin")" == "llama-server" ]]; then
            codesign "${SIGN_EXEC_OPTS[@]}" "$bin"
        else
            codesign "${SIGN_LIB_OPTS[@]}" "$bin"
        fi
    done < <(find "$RES_DIR/runtime" -type f \( -name "*.dylib" -o -name "*.so" -o -name "llama-server" \) -print0)
fi

if [[ "$SIGN_IDENTITY" == "-" ]]; then
    # Use a bundle-identifier designated requirement for ad-hoc local builds so subsequent local
    # rebuilds keep a consistent code-signing identity instead of changing CDHash on every build.
    codesign "${SIGN_BASE_OPTS[@]}" -r='designated => identifier "com.hoverdict.app"' "$STAGED_APP"
else
    codesign "${SIGN_EXEC_OPTS[@]}" "$STAGED_APP"
fi
codesign --verify --deep --strict --verbose=2 "$STAGED_APP"
codesign -d -r- "$STAGED_APP" 2>&1 || true
echo "Code signing verified OK."

VER="$(tr -d '\r\n' < "$ROOT_DIR/VERSION" 2>/dev/null || /usr/libexec/PlistBuddy -c 'Print :CFBundleShortVersionString' "$STAGED_APP/Contents/Info.plist" 2>/dev/null || echo "1.0.0")"

if [[ "$SKIP_UPDATE_TAR" -eq 0 ]]; then
    echo "=== 4. Creating Minimal Self-Update Archive ==="
    UPD_PATH="$OUT_DIR/HoverDict-v${VER}-macos-${ARCH}-update.tar.gz"
    rm -f "$UPD_PATH"
    COPYFILE_DISABLE=1 tar -czf "$UPD_PATH" -C "$OUT_DIR" "HoverDict.app"
    echo "Created minimal update archive: $UPD_PATH"
fi

if [[ "$SKIP_DMG" -eq 0 ]]; then
    echo "=== 5. Creating Distributable DMG ==="
    DMG_STAGE="$OUT_DIR/.dmg_stage"
    DMG_PATH="$OUT_DIR/HoverDict-v${VER}-macos-${ARCH}.dmg"
    rm -rf "$DMG_STAGE" "$DMG_PATH"
    mkdir -p "$DMG_STAGE"
    cp -R "$STAGED_APP" "$DMG_STAGE/HoverDict.app"
    ln -s /Applications "$DMG_STAGE/Applications"
    if [[ -f "$ROOT_DIR/LICENSE" ]]; then
        cp "$ROOT_DIR/LICENSE" "$DMG_STAGE/LICENSE"
    fi

    DMG_OK=0
    for attempt in 1 2 3; do
        if hdiutil create -volname "HoverDict" \
            -srcfolder "$DMG_STAGE" \
            -ov -format UDZO \
            "$DMG_PATH"; then
            DMG_OK=1
            break
        fi
        echo "hdiutil create attempt $attempt failed (transient macOS busy); retrying..." >&2
        sleep 3
    done
    if [[ "$DMG_OK" -ne 1 ]]; then
        echo "ERROR: hdiutil create failed after 3 attempts" >&2
        exit 1
    fi
    rm -rf "$DMG_STAGE"

    if [[ "$SIGN_IDENTITY" != "-" && "$IS_DEVELOPER_ID" -eq 1 ]]; then
        codesign "${SIGN_LIB_OPTS[@]}" "$DMG_PATH"
    fi
    echo "Created DMG: $DMG_PATH"

    if [[ -n "$NOTARIZE_PROFILE" ]]; then
        if [[ "$IS_DEVELOPER_ID" -ne 1 ]]; then
            echo "ERROR: Notarization requires an Apple Developer ID Application --sign identity." >&2
            exit 1
        fi
        echo "=== 6. Submitting DMG for Apple Notarization ==="
        xcrun notarytool submit "$DMG_PATH" --keychain-profile "$NOTARIZE_PROFILE" --wait
        xcrun stapler staple "$DMG_PATH"
        xcrun stapler validate "$DMG_PATH"
        echo "Notarization & stapling complete."
    fi
fi

echo ""
echo "Packaging complete!"
echo "  App:            $STAGED_APP"
if [[ "$SKIP_UPDATE_TAR" -eq 0 ]]; then
    echo "  Minimal Update: $OUT_DIR/HoverDict-v${VER}-macos-${ARCH}-update.tar.gz"
fi
if [[ "$SKIP_DMG" -eq 0 ]]; then
    echo "  DMG:            $OUT_DIR/HoverDict-v${VER}-macos-${ARCH}.dmg"
fi
