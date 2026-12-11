#!/usr/bin/env bash
set -euo pipefail

# Generates a persistent 10-year self-signed macOS code-signing certificate (.p12) for
# HoverDict open-source releases and local builds.
#
# Signing every build with the same certificate gives HoverDict a stable Designated Requirement
# (certificate leaf hash) instead of a changing ad-hoc binary CDHash on every update.
# NEVER commit the generated .p12 file to git!

CERT_NAME="HoverDict Open Source Signing"
OUT_P12="${HOME}/HoverDict-signing.p12"
DAYS=3650
IMPORT_LOCAL=0

usage() {
    cat <<'EOF'
Generate a persistent self-signed macOS Code Signing certificate (.p12)

Usage:
  ./scripts/create_macos_self_signed_cert.sh [options]

Options:
  --name <CN>       Certificate Common Name (default: "HoverDict Open Source Signing")
  --out <path>      Output .p12 path outside the repo (default: ~/HoverDict-signing.p12)
  --days <n>        Validity in days (default: 3650 / 10 years)
  --import-local    Also import the certificate into ~/Library/Keychains/login.keychain-db
  -h, --help        Show this help
EOF
}

while [[ $# -gt 0 ]]; do
    case "$1" in
        --name)         CERT_NAME="${2:-}"; shift 2 ;;
        --out)          OUT_P12="${2:-}"; shift 2 ;;
        --days)         DAYS="${2:-3650}"; shift 2 ;;
        --import-local) IMPORT_LOCAL=1; shift ;;
        -h|--help)      usage; exit 0 ;;
        *)              echo "Unknown option: $1" >&2; usage >&2; exit 1 ;;
    esac
done

if [[ -z "$CERT_NAME" ]]; then
    echo "ERROR: --name cannot be empty" >&2
    exit 1
fi

if [[ -e "$OUT_P12" ]]; then
    echo "ERROR: Output file already exists: $OUT_P12" >&2
    echo "Move/delete it or pass --out <other-path> so an existing signing identity isn't overwritten." >&2
    exit 1
fi

TMPD="$(mktemp -d)"
trap 'rm -rf "$TMPD"' EXIT

# Generate a strong random export password for the .p12 bundle
P12_PASS="$(/usr/bin/openssl rand -base64 24 | tr -d '\r\n')"

cat > "$TMPD/ext.cnf" <<EOF
[req]
distinguished_name = dn
x509_extensions = v3_cs
prompt = no

[dn]
CN = ${CERT_NAME}

[v3_cs]
basicConstraints = critical,CA:FALSE
keyUsage = critical,digitalSignature
extendedKeyUsage = codeSigning
EOF

# Always use macOS system /usr/bin/openssl (LibreSSL) so the exported PKCS#12 uses ciphers
# guaranteed to import cleanly into macOS Keychain and GitHub Actions macOS runners.
/usr/bin/openssl req -x509 -newkey rsa:2048 -nodes -days "$DAYS" \
    -config "$TMPD/ext.cnf" \
    -keyout "$TMPD/cert.key" \
    -out "$TMPD/cert.crt" 2>/dev/null

/usr/bin/openssl pkcs12 -export \
    -in "$TMPD/cert.crt" \
    -inkey "$TMPD/cert.key" \
    -name "$CERT_NAME" \
    -out "$OUT_P12" \
    -passout "pass:${P12_PASS}"

chmod 600 "$OUT_P12"
SHA1="$(/usr/bin/openssl x509 -in "$TMPD/cert.crt" -noout -fingerprint -sha1 | sed 's/^.*=//; s/://g')"

if [[ "$IMPORT_LOCAL" -eq 1 ]]; then
    security import "$OUT_P12" -k "${HOME}/Library/Keychains/login.keychain-db" \
        -P "$P12_PASS" -T /usr/bin/codesign
    echo "Imported '${CERT_NAME}' into ~/Library/Keychains/login.keychain-db."
    echo "Tip: In Keychain Access -> login -> My Certificates -> double-click '${CERT_NAME}'"
    echo "     -> Trust -> Code Signing -> 'Always Trust' for frictionless local builds."
    echo ""
fi

cat <<EOF
Created persistent self-signed macOS code-signing certificate:
  Common Name: ${CERT_NAME}
  SHA-1 Hash:  ${SHA1}
  PKCS#12:     ${OUT_P12} (chmod 600 — keep private, NEVER commit to git!)

1) Add these two Repository Secrets in GitHub (Settings -> Secrets and variables -> Actions):
   - MACOS_CERT_P12_BASE64:
       base64 -i "${OUT_P12}" | tr -d '\n' | pbcopy
     (runs the above to copy the base64 string straight to your clipboard)
   - MACOS_CERT_PASSWORD:
       ${P12_PASS}

2) For local builds with the same identity (after --import-local):
   ./scripts/package_macos.sh --bundle-homebrew-llama --sign "${CERT_NAME}"
   (or: export HOVERDICT_MACOS_SIGN_IDENTITY="${CERT_NAME}")
EOF
