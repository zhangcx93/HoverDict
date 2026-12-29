## Summary

- 

## Related Issue

Closes #

## Feature Area & Platforms Tested

- **Area**: <!-- Hover Lookup / Paragraph Snip / Live Caption / Local AI (llama.cpp) / Cloud API / Offline Dictionaries / UI -->
- **Tested on**:
  - [ ] Windows 11 / 10 (x64) — `.\build.ps1 -RunTests`
  - [ ] macOS Apple Silicon (`arm64`) — `./build.sh --test`
  - [ ] macOS Intel (`x64`) — `./build.sh --test`

## Checklist

- [ ] Unit tests and codebase invariant checks pass (`ctest --output-on-failure`).
- [ ] Shared `src/` code remains OS-neutral (Win32/macOS calls routed through `src/platform/`, and `src/**/*.mm` callers checked if shared headers changed).
- [ ] UI and input hook paths introduce zero blocking calls, sync disk scans, or detached threads.
- [ ] If UI strings changed, `src/common/i18n_en.inc` and all sorted 13-locale tables are updated with zero unused `StrId` keys.
- [ ] `VERSION`, `CHANGELOG.md`, and `changelogs/releases.json` are untouched (unless explicitly cutting a release).
