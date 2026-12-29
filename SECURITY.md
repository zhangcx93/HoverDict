# Security & Privacy Policy

## Supported Versions

Security fixes are released on the latest `1.x` release line. Please keep HoverDict updated to the newest release via the built-in updater or [GitHub Releases](https://github.com/zhangcx93/HoverDict/releases).

| Version | Supported |
| --- | --- |
| Latest `1.6.x` release | Yes |
| Older `< 1.6` releases | Please upgrade to latest |

## Local-First Privacy Model

HoverDict is designed around strict local-first defaults:

- **Zero Telemetry or Analytics**: HoverDict contains no analytics SDKs, usage tracking, or crash-reporting beacons. Background network requests occur only when checking GitHub Releases for app updates (disable via `auto_check_updates: false`) or when downloading dictionaries, GGUF models, or `llama.cpp` runtimes explicitly chosen by the user.
- **Screen Captures & Audio Stay Local by Default**:
  - Offline dictionary lookups, OS Accessibility/UI Automation text pickup, and OS OCR (WinRT / Apple Vision) run 100% locally on your device.
  - Built-in Local AI launches `llama-server` bound strictly to loopback (`127.0.0.1`) so visual crops, sentences, and Live Caption audio never leave your machine.
  - Screen regions, extracted text, or Live Caption audio streams are sent over the network **only** when you explicitly enable and configure a Cloud API provider (such as Gemini, OpenAI, or a custom endpoint) or a remote server URL.
- **Local-Only Credential & History Storage**:
  - API keys and Hugging Face tokens are stored solely in your local `config.json` (portable app folder on Windows; `~/Library/Application Support/HoverDict/config.json` on macOS), are never written to diagnostic logs, and are transmitted exclusively over HTTPS/WSS to the endpoint you configured.
  - Lookup history is stored locally on disk and can be turned off completely at any time (`history_enabled: false`).
- **Verified Self-Updates & Downloads**:
  - In-app updates are fetched over HTTPS from official GitHub Releases and verified against SHA-256 digests in `update-manifest.json` before staging or replacing the executable.

## Reporting a Vulnerability

Please **do not** open a public GitHub issue for suspected security vulnerabilities.

Instead, report vulnerabilities privately through one of these channels:

1. **GitHub Private Vulnerability Reporting** (preferred): Use [Report a vulnerability](https://github.com/zhangcx93/HoverDict/security/advisories/new) under the repository's **Security** tab.
2. **Email**: Contact **`zhangcx93@gmail.com`** with `[HoverDict Security]` in the subject line.

When reporting, please include:
- HoverDict version and operating system (Windows 10/11 x64 or macOS arm64/x64)
- Minimal reproduction steps or proof-of-concept details
- Potential impact and any suggested remediation

We aim to acknowledge reports within **72 hours** and coordinate a fix and disclosure timeline with you.
