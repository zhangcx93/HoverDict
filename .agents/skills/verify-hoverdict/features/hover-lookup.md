# Hover Lookup, OCR & Popup Card

## Preconditions

- `release/dictionaries/` contains the bundled offline dictionary (`ecdict.hdict` / `open-learner-dict`) so `ctx.totalLoadedEntries() > 700000`.
- Any running `HoverDict.exe` process is stopped before building.

## Actions

1. Run targeted behavioral OCR/locator/pipeline suites:
   ```powershell
   Get-Process HoverDict -ErrorAction SilentlyContinue | Stop-Process -Force; .\build.ps1 -TestFilter "Ocr,CjkGlyph,WordLocator,Popup,Lookup,Highlight"
   ```
2. Run live GUI hover + popup smoke QA on the isolated hidden desktop:
   ```powershell
   .\build.ps1 -RunQaSmoke -QaFilter "hover,popup"
   ```
3. When touching VLM prompts, multilingual OCR, or `WordHighlightOverlay` geometry, run the full OCR + VLM live suite:
   ```powershell
   .\build.ps1 -QaFilter "vlm,ocr,hover,popup"
   ```

## Expected Outcomes

- `LookupOrchestrator::onHoldTriggeredAt(wx, wy)` captures real pixels from `qa::TextWindow`, recognizes `"ephemeral"` through `WinrtOcrEngine`, displays `PopupWindow` with offline definitions (`qa_smoke_hover_popup.png`), and shows `WordHighlightOverlay` over the hovered word.
- `CjkGlyphMatcher` resolves look-alike serif (`SimSun` `未/末`, `戊/戌/戍`, `苶/茶/荼`) and dark-outlined video subtitle characters (`苶`, `熥`, `艮`, `薅`, `皴`) against the full 20,992-character BMP CJK index without matching Latin or Hangul text.
- Sense-reel VSync scrolling causes zero offline layout height jump (`h0 == hAfter`), and bilingual word-alignment hover highlights corresponding spans on both source and translation lines (`qa_42_align_hover_dark.png`).

## Edge Cases

- Pinned word/paragraph popups (`setPinned(true)`) must ignore `onPopupDismissed` until unpinned.
- Pure-Kanji words inside Japanese kana context (e.g. `"警戒"` in Japanese prose) must strip mismatched Chinese CC-CEDICT readings and route TTS to `ja-JP`.
- Dark non-outlined foreign-script ink (e.g. Arabic on white paper) must not trigger outlined-subtitle counter-space inversion and must defer cleanly to Vision fallback when its script is not in `sourceLanguages`.
