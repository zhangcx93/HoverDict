#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

CONFIG="Release"
RUN_TESTS=0
CORE_ONLY=0
CLEAN=0
DOCTOR=0

usage() {
    cat <<'EOF'
HoverDict macOS / POSIX all-in-one build & test script.

Usage:
  ./build.sh [options]

Options:
  --config <Release|Debug>  Build configuration (default: Release)
  --test                    Run unit tests via CTest after building
  --core-only               Build hoverdict_core + hoverdict_tests only (skip GUI app)
  --clean                   Delete build directory before configuring
  --doctor                  Check toolchain & macOS setup prerequisites
  -h, --help                Show this help

Examples:
  ./build.sh --doctor
  ./build.sh --core-only --test
  ./build.sh --config Debug --test
EOF
}

while [[ $# -gt 0 ]]; do
    case "$1" in
        --config)
            CONFIG="${2:-Release}"
            shift 2
            ;;
        --test)
            RUN_TESTS=1
            shift
            ;;
        --core-only)
            CORE_ONLY=1
            shift
            ;;
        --clean)
            CLEAN=1
            shift
            ;;
        --doctor)
            DOCTOR=1
            shift
            ;;
        -h|--help)
            usage
            exit 0
            ;;
        *)
            echo "Unknown option: $1" >&2
            usage >&2
            exit 1
            ;;
    esac
done

if command -v python3 >/dev/null 2>&1; then
    if [[ "$DOCTOR" -eq 1 ]]; then
        exec python3 "$ROOT_DIR/scripts/dev.py" doctor
    fi
    CMD="build"
    if [[ "$RUN_TESTS" -eq 1 ]]; then
        CMD="all"
    fi
    PY_ARGS=("$CMD" "--config" "$CONFIG")
    if [[ "$CORE_ONLY" -eq 1 ]]; then
        PY_ARGS+=("--core-only")
    fi
    if [[ "$CLEAN" -eq 1 ]]; then
        PY_ARGS+=("--clean")
    fi
    exec python3 "$ROOT_DIR/scripts/dev.py" "${PY_ARGS[@]}"
fi

# Fallback when python3 is unavailable
if [[ "$DOCTOR" -eq 1 ]]; then
    echo "clang++: $(command -v clang++ || echo MISSING)"
    echo "cmake:   $(command -v cmake || echo MISSING)"
    echo "ctest:   $(command -v ctest || echo MISSING)"
    echo "ninja:   $(command -v ninja || echo optional)"
    exit 0
fi

GEN="Unix Makefiles"
if command -v ninja >/dev/null 2>&1; then
    GEN="Ninja"
fi

LOWER_CFG="$(echo "$CONFIG" | tr '[:upper:]' '[:lower:]')"
SUFFIX="macos-${LOWER_CFG}"
APP_FLAG="ON"
if [[ "$CORE_ONLY" -eq 1 ]]; then
    SUFFIX="${SUFFIX}-core"
    APP_FLAG="OFF"
fi
BUILD_DIR="$ROOT_DIR/build/$SUFFIX"

pkill -x HoverDict 2>/dev/null || true

if [[ "$CLEAN" -eq 1 && -d "$BUILD_DIR" ]]; then
    rm -rf "$BUILD_DIR"
fi

cmake -S "$ROOT_DIR" -B "$BUILD_DIR" -G "$GEN" \
    -DCMAKE_BUILD_TYPE="$CONFIG" \
    -DHOVERDICT_BUILD_APP="$APP_FLAG"

JOBS="$(sysctl -n hw.ncpu 2>/dev/null || echo 4)"
cmake --build "$BUILD_DIR" --parallel "$JOBS"

if [[ "$APP_FLAG" == "ON" && -d "$BUILD_DIR/HoverDict.app" ]]; then
    SIGN_ID="${HOVERDICT_MACOS_SIGN_IDENTITY:-}"
    if [[ -z "$SIGN_ID" ]]; then
        SIGN_ID="$(security find-identity -p codesigning 2>/dev/null | grep -F '"HoverDict Open Source Signing"' | grep -vE 'CERT_EXPIRED|CERT_REVOKED' | awk '{print $2; exit}' || true)"
    fi
    if [[ -n "$SIGN_ID" && "$SIGN_ID" != "-" ]]; then
        codesign --force --sign "$SIGN_ID" --timestamp=none --options runtime \
            --entitlements "$ROOT_DIR/resources/macos/entitlements.plist" "$BUILD_DIR/HoverDict.app"
    else
        codesign --force --sign - -r='designated => identifier "com.hoverdict.app"' "$BUILD_DIR/HoverDict.app"
    fi
fi

if [[ "$RUN_TESTS" -eq 1 ]]; then
    ctest --test-dir "$BUILD_DIR" --output-on-failure -V
fi
