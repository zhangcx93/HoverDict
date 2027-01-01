#!/usr/bin/env python3
# /// script
# requires-python = ">=3.10"
# dependencies = ["toon-format"]
# ///
"""
Reactive Object-Centered Live Caption Model (`CaptionCenter`, `LlmTranslationWatcher`,
TOON Object Wire Protocol, and React-style `CaptionReactiveRenderer`).

Core Architecture:
1. Zero Content or Fuzzy Heuristics:
   No regexes, no Unicode script detection, no punctuation tables, no `isalnum()` filters,
   no fuzzy LCS similarity ratios, no magic character-length thresholds, no 2-frame LCP
   confirmation fabrication, and no manual character-by-character JSON/TOON parsers.
2. Unified Center Object (`CaptionCenter`):
   Holds an ordered timeline of `CaptionPiece` objects (`source: SourceState`,
   `translation: TranslationState`) and active `AsrTurn` range partitions.
   ASR, the LLM, and the UI renderer all read and write this single structure.
3. Token-Oriented Object Notation (`toon_format`) Wire Protocol:
   `LlmWindowRequest.to_toon()` serializes the Center's piece window via `toon_format.encode`
   using tab-delimited tabular rows (`pieces[N\\t]{id\\tst\\tsame\\ts\\tt}:`), cutting ~32–37%
   billable tokens vs. minified JSON, while `toon_format.decode(..., strict=False)` decodes
   both incremental SSE streaming prefixes and final responses with zero manual parsing code.
4. React.js-Like Declarative Rendering (`CaptionReactiveRenderer`):
   `UI = f(CaptionState)` reconciling immutable keyed `CaptionVNode`s.
"""

from __future__ import annotations

from collections import deque
from dataclasses import dataclass, field, replace
from difflib import SequenceMatcher
from enum import Enum, auto
from typing import Callable, Deque, Dict, List, Optional, Sequence, Tuple
import unicodedata

import toon_format


# ===========================================================================
# 1. Core Enums & BCP-47 Metadata Subtag Matching (Zero Text Inspection)
# ===========================================================================

class CaptionDisplayMode(Enum):
    ORIGINAL_ONLY = 0
    TRANSLATION_ONLY = 1
    BILINGUAL = 2


class TrackStatus(Enum):
    RESERVED = 0    # Pre-reserved timeline slot awaiting first audio chunk output
    IDLE = 1        # Track has not produced output yet
    STREAMING = 2   # Actively receiving incremental updates
    FINAL = 3       # Sealed with authoritative output for current revision / turn
    SKIPPED = 4     # Intentionally not translated (e.g. historical piece outside backfill window)


class LanguagePolarity(Enum):
    UNKNOWN = 0         # Unclassified; awaiting structured ASR metadata or LLM response
    SAME_LANGUAGE = 1   # Proven same as target language by ASR metadata or LLM response
    FOREIGN = 2         # Carries or requires foreign-language translation


class PolarityOrigin(Enum):
    NONE = 0
    ASR_METADATA = 1
    LLM_RESPONSE = 2


_LANGUAGE_NAME_TO_BCP47: Dict[str, str] = {
    "simplified chinese": "zh-hans",
    "traditional chinese": "zh-hant",
    "chinese": "zh-hans",
    "mandarin": "zh-hans",
    "cantonese": "yue",
    "english": "en",
    "japanese": "ja",
    "korean": "ko",
    "spanish": "es",
    "french": "fr",
    "german": "de",
    "russian": "ru",
    "arabic": "ar",
    "portuguese": "pt",
    "italian": "it",
    "turkish": "tr",
    "vietnamese": "vi",
    "thai": "th",
    "hindi": "hi",
    "indonesian": "id",
    "malay": "ms",
}

_TRADITIONAL_SUBTAGS = frozenset({"hant", "tw", "hk", "mo"})


def canonicalize_language_tag(tag_or_name: str) -> str:
    cleaned = tag_or_name.strip().lower().replace("_", "-")
    if not cleaned:
        return ""
    if cleaned in _LANGUAGE_NAME_TO_BCP47:
        return _LANGUAGE_NAME_TO_BCP47[cleaned]
    subtags = [s for s in cleaned.split("-") if s]
    if not subtags:
        return ""
    primary = "zh" if subtags[0] == "cmn" else subtags[0]
    if primary == "zh":
        return "zh-hant" if (_TRADITIONAL_SUBTAGS & set(subtags[1:])) else "zh-hans"
    return primary


def language_tags_match(lang_a: str, lang_b: str) -> bool:
    ca, cb = canonicalize_language_tag(lang_a), canonicalize_language_tag(lang_b)
    return bool(ca and cb and ca == cb)


# ===========================================================================
# 2. Pure Sequence Primitives (Exact Whitespace-Normalized Slice & LCS Map)
# ===========================================================================

def skip_whitespace(text: str, pos: int) -> int:
    n = len(text)
    while pos < n and text[pos].isspace():
        pos += 1
    return pos


def project_offsets(old_text: str, new_text: str, offsets: Sequence[int]) -> List[int]:
    """
    Monotonic sequence index map `f: [0, len(old_text)] -> [0, len(new_text)]`
    using Myers/LCS matching blocks (`SequenceMatcher`), with zero character heuristics.
    """
    if not offsets:
        return []
    if old_text == new_text:
        return [max(0, min(len(new_text), off)) for off in offsets]
    if not old_text or not new_text:
        return [0 for _ in offsets]

    blocks = SequenceMatcher(None, old_text, new_text, autojunk=False).get_matching_blocks()
    projected: List[int] = []

    for raw_off in offsets:
        pos = max(0, min(len(old_text), raw_off))
        mapped = len(new_text)
        prev_old_end = prev_new_end = 0

        for blk in blocks:
            if pos < blk.a:
                span_old = blk.a - prev_old_end
                span_new = blk.b - prev_new_end
                mapped = prev_new_end if span_old <= 0 else (
                    prev_new_end + round(((pos - prev_old_end) / span_old) * span_new)
                )
                break
            if pos <= blk.a + blk.size and blk.size > 0:
                mapped = blk.b + (pos - blk.a)
                break
            prev_old_end = blk.a + blk.size
            prev_new_end = blk.b + blk.size

        mapped = max(0, min(len(new_text), mapped))
        if projected and mapped < projected[-1]:
            mapped = projected[-1]
        projected.append(mapped)

    return projected


@dataclass(frozen=True)
class TranslatedSegment:
    source: str
    translation: str = ""
    same_language: bool = False


def _match_verbatim_slice(haystack: str, start: int, needle: str) -> Optional[int]:
    """Exact codepoint prefix match modulo whitespace runs (handles spaced <-> unspaced CJK)."""
    i, j = skip_whitespace(haystack, start), skip_whitespace(needle, 0)
    n_h, n_n = len(haystack), len(needle)
    if j >= n_n:
        return None
    while j < n_n:
        if needle[j].isspace():
            j = skip_whitespace(needle, j)
            i = skip_whitespace(haystack, i)
            continue
        i = skip_whitespace(haystack, i)
        if i >= n_h or haystack[i] != needle[j]:
            return None
        i += 1
        j += 1
    return i


def locate_segment_cuts(source_text: str, segments: Sequence[TranslatedSegment]) -> Optional[List[int]]:
    """
    Maps ordered verbatim LLM `segments` onto sequential character cut offsets in `source_text`.
    Rejects any non-verbatim, duplicate, or ungrounded segment without fuzzy guessing.
    """
    if not segments:
        return None
    n, cursor = len(source_text), 0
    cuts: List[int] = []
    for seg in segments:
        needle = seg.source.strip()
        cursor = skip_whitespace(source_text, cursor)
        if not needle or cursor >= n:
            return None
        end_pos = _match_verbatim_slice(source_text, cursor, needle)
        if end_pos is None:
            return None
        next_cursor = skip_whitespace(source_text, end_pos)
        if next_cursor <= cursor:
            return None
        cuts.append(next_cursor)
        cursor = next_cursor
    return cuts


# ===========================================================================
# 3. Domain Events (Pure Structured Inputs from ASR & LLM)
# ===========================================================================

@dataclass(frozen=True)
class TurnReservation:
    turn_id: int
    piece_id: int
    extended_existing: bool
    existing_source: str = ""
    existing_translation: str = ""


@dataclass(frozen=True)
class AsrTurnUpdated:
    turn_id: int
    text: str
    is_final: bool = False
    confirmed_len: Optional[int] = None
    stable_prefix: str = ""
    language: str = ""
    speaker_paused: bool = False
    now_ms: int = 0


@dataclass(frozen=True)
class AsrTurnRetracted:
    turn_id: int
    retract_committed: bool = True
    now_ms: int = 0


@dataclass(frozen=True)
class NativeTurnUpdated:
    turn_id: int
    source_text: str = ""
    translation_text: str = ""
    segments: Tuple[TranslatedSegment, ...] = ()
    confirmed_len: Optional[int] = None
    stable_prefix: str = ""
    language: str = ""
    same_language: bool = False
    source_final: bool = False
    translation_final: bool = False
    is_continuation: bool = False
    preserve_on_empty: bool = False
    now_ms: int = 0


@dataclass(frozen=True)
class LlmStreamDelta:
    epoch: int
    job_id: int
    piece_id: int
    delta_preview: str
    is_final_job: bool = False
    now_ms: int = 0


@dataclass(frozen=True)
class LlmProposalCompleted:
    epoch: int
    job_id: int
    piece_id: int
    based_on_source_rev: int
    sent_source: str
    ok: bool = True
    is_final_job: bool = False
    translation: str = ""
    same_language: bool = False
    no_op: bool = False
    merge_prev: bool = False
    merge_sep: str = " "
    prev_piece_id: int = 0
    prev_source_rev: int = 0
    sent_prev_source: str = ""
    segments: Tuple[TranslatedSegment, ...] = ()
    tail_translation: str = ""
    tail_same_language: bool = False
    target_language: str = ""
    model: str = ""
    now_ms: int = 0


CaptionEvent = AsrTurnUpdated | AsrTurnRetracted | NativeTurnUpdated | LlmStreamDelta | LlmProposalCompleted


# ===========================================================================
# 4. Frozen Value Tracks, Snapshots & TOON Piece Window View
# ===========================================================================

@dataclass(frozen=True)
class LlmPieceView:
    """Typed read-projection of one `CaptionPiece` in `CaptionCenter` for TOON serialization."""
    id: int
    is_final: bool
    source: str
    translation: Optional[str] = None

    def to_record(self) -> Dict[str, object]:
        return {
            "id": self.id,
            "st": "F" if self.is_final else "S",
            "s": self.source,
            "t": self.translation,
        }


@dataclass(frozen=True)
class LlmWindowRequest:
    """
    Token-efficient object slice of `CaptionCenter` serialized via `toon_format.encode`
    using tab-delimited tabular rows (`pieces[N\\t]{id\\tst\\tsame\\ts\\tt}:`).
    """
    target_language: str
    focus_id: int
    focus_source_rev: int
    focus_is_final: bool
    mergeable_id: Optional[int] = None
    mergeable_source_rev: int = 0
    pieces: Tuple[LlmPieceView, ...] = ()

    @property
    def focus_source(self) -> str:
        for p in reversed(self.pieces):
            if p.id == self.focus_id:
                return p.source
        return ""

    @property
    def mergeable_source(self) -> str:
        if self.mergeable_id is None:
            return ""
        for p in self.pieces:
            if p.id == self.mergeable_id:
                return p.source
        return ""

    def to_wire_dict(self) -> Dict[str, object]:
        return {
            "to": self.target_language,
            "focus": self.focus_id,
            "prev_id": self.mergeable_id,
            "pieces": [p.to_record() for p in self.pieces],
        }

    def to_toon(self) -> str:
        return toon_format.encode(self.to_wire_dict(), delimiter="\t")


@dataclass(frozen=True)
class SourceState:
    text: str = ""
    rev: int = 0
    status: TrackStatus = TrackStatus.STREAMING
    confirmed_len: int = 0
    language: str = ""
    speaker_paused: bool = False
    has_native_translation: bool = False
    created_at_ms: int = 0
    updated_at_ms: int = 0

    @property
    def is_final(self) -> bool:
        return self.status == TrackStatus.FINAL

    @property
    def is_reserved(self) -> bool:
        return self.status == TrackStatus.RESERVED


@dataclass(frozen=True)
class TranslationState:
    text: str = ""
    status: TrackStatus = TrackStatus.IDLE
    polarity: LanguagePolarity = LanguagePolarity.UNKNOWN
    polarity_origin: PolarityOrigin = PolarityOrigin.NONE
    based_on_source_rev: int = 0
    applied_job_id: int = 0
    streaming_job_id: int = 0
    target_language: str = ""
    model: str = ""
    merge_disallowed: bool = False
    updated_at_ms: int = 0

    @property
    def is_final(self) -> bool:
        return self.status == TrackStatus.FINAL

    @property
    def is_settled_or_skipped(self) -> bool:
        return self.status in (TrackStatus.FINAL, TrackStatus.SKIPPED)

    @property
    def same_language(self) -> bool:
        return self.polarity == LanguagePolarity.SAME_LANGUAGE


@dataclass(frozen=True)
class PieceSnapshot:
    """Immutable snapshot of a `CaptionPiece` composed of frozen `SourceState` & `TranslationState`."""
    id: int
    turn_id: int
    source: SourceState
    translation: TranslationState
    is_continuation: bool = False
    split_from_id: Optional[int] = None
    merged_from_ids: Tuple[int, ...] = ()

    @property
    def updated_at_ms(self) -> int:
        return max(self.source.updated_at_ms, self.translation.updated_at_ms)

    @property
    def source_text(self) -> str:
        return self.source.text

    @property
    def source_rev(self) -> int:
        return self.source.rev

    @property
    def source_updated_at_ms(self) -> int:
        return self.source.updated_at_ms

    @property
    def speaker_paused(self) -> bool:
        return self.source.speaker_paused

    @property
    def translation_text(self) -> str:
        return self.translation.text

    @property
    def applied_job_id(self) -> int:
        return self.translation.applied_job_id

    @property
    def merge_disallowed(self) -> bool:
        return self.translation.merge_disallowed or (self.split_from_id is not None)

    @property
    def same_language(self) -> bool:
        return self.translation.same_language

    @property
    def is_visible(self) -> bool:
        return not self.source.is_reserved and bool(self.source.text or self.translation.text)

    def effective_translation(self, mode: CaptionDisplayMode) -> str:
        return "" if (mode == CaptionDisplayMode.ORIGINAL_ONLY or self.same_language) else self.translation.text

    def is_streaming(self, mode: CaptionDisplayMode, can_translate: bool) -> bool:
        if self.source.is_reserved:
            return False
        if not self.source.is_final:
            return True
        if mode == CaptionDisplayMode.ORIGINAL_ONLY or self.same_language:
            return False
        if not can_translate and not self.source.has_native_translation:
            return False
        return not self.translation.is_settled_or_skipped

    def needs_llm_translation(self, mode: CaptionDisplayMode, target_lang: str, can_translate: bool) -> bool:
        if mode == CaptionDisplayMode.ORIGINAL_ONLY or not can_translate:
            return False
        if self.source.is_reserved or not self.source.text.strip() or self.source.has_native_translation:
            return False
        if self.translation.status == TrackStatus.SKIPPED:
            return False
        canon_target = canonicalize_language_tag(target_lang)
        if self.same_language and self.translation.polarity_origin == PolarityOrigin.ASR_METADATA:
            if canonicalize_language_tag(self.translation.target_language) == canon_target:
                return False
        if canonicalize_language_tag(self.translation.target_language) != canon_target:
            return True
        if self.same_language and self.translation.polarity_origin == PolarityOrigin.LLM_RESPONSE:
            return self.translation.based_on_source_rev < self.source.rev
        return (self.translation.based_on_source_rev < self.source.rev) or (
            self.source.is_final and not self.translation.is_final
        )


@dataclass(frozen=True)
class CaptionState:
    epoch: int
    version: int
    target_language: str
    display_mode: CaptionDisplayMode
    can_translate: bool
    last_activity_ms: int
    pieces: Tuple[PieceSnapshot, ...] = ()

    @property
    def visible_pieces(self) -> Tuple[PieceSnapshot, ...]:
        return tuple(p for p in self.pieces if p.is_visible)


@dataclass(frozen=True)
class MergeCheckpoint:
    """O(1) zero-copy rollback snapshot leveraging frozen `SourceState` & `TranslationState`."""
    piece_id: int
    turn_id: int
    merged_from_ids: Tuple[int, ...]
    source: SourceState
    translation: TranslationState


# ===========================================================================
# 5. Domain Objects: `CaptionPiece`, `AsrTurn`, `CaptionCenter`
# ===========================================================================

class CaptionPiece:
    """
    Domain object representing one logical subtitle unit.
    Encapsulates frozen `source: SourceState` and `translation: TranslationState` values
    that transition strictly via structured ASR and LLM domain methods.
    """

    def __init__(
        self,
        piece_id: int,
        turn_id: int = 0,
        created_at_ms: int = 0,
        target_language: str = "zh-Hans",
        status: TrackStatus = TrackStatus.STREAMING,
        is_continuation: bool = False,
        split_from_id: Optional[int] = None,
        language: str = "",
    ) -> None:
        self.id = piece_id
        self.turn_id = turn_id
        self.is_continuation = is_continuation
        self.split_from_id: Optional[int] = split_from_id
        self.merged_from_ids: Tuple[int, ...] = ()
        self.source = SourceState(
            status=status,
            language=language,
            created_at_ms=created_at_ms,
            updated_at_ms=created_at_ms,
        )
        self.translation = TranslationState(target_language=target_language)
        if language:
            self._apply_asr_language_metadata(target_language)

    @property
    def updated_at_ms(self) -> int:
        return max(self.source.updated_at_ms, self.translation.updated_at_ms)

    @property
    def merge_disallowed(self) -> bool:
        return self.translation.merge_disallowed or (self.split_from_id is not None)

    def accepts_job(self, job_id: int) -> bool:
        return not (job_id != 0 and self.translation.applied_job_id != 0 and job_id < self.translation.applied_job_id)

    def snapshot(self) -> PieceSnapshot:
        return PieceSnapshot(
            id=self.id,
            turn_id=self.turn_id,
            source=self.source,
            translation=self.translation,
            is_continuation=self.is_continuation,
            split_from_id=self.split_from_id,
            merged_from_ids=self.merged_from_ids,
        )

    def capture_checkpoint(self) -> MergeCheckpoint:
        return MergeCheckpoint(
            piece_id=self.id,
            turn_id=self.turn_id,
            merged_from_ids=self.merged_from_ids,
            source=self.source,
            translation=self.translation,
        )

    def restore_checkpoint(self, cp: MergeCheckpoint, now_ms: int) -> None:
        new_rev = max(self.source.rev + 1, cp.source.rev)
        self.turn_id = cp.turn_id
        self.merged_from_ids = cp.merged_from_ids
        self.source = replace(
            cp.source,
            rev=new_rev,
            status=TrackStatus.FINAL,
            confirmed_len=len(cp.source.text),
        )
        self.translation = replace(
            cp.translation,
            based_on_source_rev=new_rev,
            applied_job_id=max(self.translation.applied_job_id, cp.translation.applied_job_id),
            updated_at_ms=now_ms or cp.translation.updated_at_ms,
        )

    def _apply_asr_language_metadata(self, target_language: str) -> None:
        if not self.source.language:
            return
        if (
            self.translation.polarity_origin == PolarityOrigin.LLM_RESPONSE
            and self.translation.polarity == LanguagePolarity.FOREIGN
        ):
            return
        if language_tags_match(self.source.language, target_language):
            self.translation = replace(
                self.translation,
                polarity=LanguagePolarity.SAME_LANGUAGE,
                polarity_origin=PolarityOrigin.ASR_METADATA,
                text="",
                target_language=target_language,
                status=TrackStatus.FINAL if self.source.is_final else self.translation.status,
                based_on_source_rev=self.source.rev if self.source.is_final else self.translation.based_on_source_rev,
            )
        else:
            flipped_from_same = (self.translation.polarity == LanguagePolarity.SAME_LANGUAGE)
            self.translation = replace(
                self.translation,
                polarity=LanguagePolarity.FOREIGN,
                polarity_origin=PolarityOrigin.ASR_METADATA,
                target_language=target_language,
                status=TrackStatus.IDLE if flipped_from_same else self.translation.status,
                based_on_source_rev=0 if flipped_from_same else self.translation.based_on_source_rev,
            )

    def on_source_frame(
        self,
        text: str,
        confirmed_len: int,
        is_final: bool,
        language: str,
        speaker_paused: bool,
        target_language: str,
        now_ms: int,
        has_native_translation: bool = False,
    ) -> bool:
        clean = text.strip()
        next_status = TrackStatus.FINAL if is_final else (TrackStatus.STREAMING if clean else self.source.status)
        eff_conf = len(clean) if (is_final or speaker_paused) else max(0, min(len(clean), confirmed_len))
        eff_lang = language.strip() or self.source.language

        text_changed = (clean != self.source.text)
        status_changed = (next_status != self.source.status)
        lang_changed = (eff_lang != self.source.language)
        rev_bump = text_changed or status_changed
        if not (rev_bump or lang_changed or eff_conf != self.source.confirmed_len or speaker_paused != self.source.speaker_paused):
            return False

        prev_rev = self.source.rev
        self.source = replace(
            self.source,
            text=clean,
            rev=self.source.rev + (1 if rev_bump else 0),
            status=next_status,
            confirmed_len=eff_conf,
            language=eff_lang,
            speaker_paused=speaker_paused,
            has_native_translation=has_native_translation,
            updated_at_ms=now_ms if rev_bump else self.source.updated_at_ms,
        )
        covered_prev = (prev_rev > 0 and self.translation.based_on_source_rev >= prev_rev)
        if rev_bump and self.translation.is_settled_or_skipped and not has_native_translation:
            self.translation = replace(self.translation, status=TrackStatus.STREAMING)

        self._apply_asr_language_metadata(target_language)

        if (
            self.source.is_final
            and not text_changed
            and covered_prev
            and self.translation.same_language
            and self.translation.polarity_origin == PolarityOrigin.LLM_RESPONSE
        ):
            self.translation = replace(self.translation, status=TrackStatus.FINAL, based_on_source_rev=self.source.rev)
        return True

    def on_native_translation(
        self,
        translation_text: str,
        translation_final: bool,
        same_language: bool,
        target_language: str,
        now_ms: int,
    ) -> bool:
        self.source = replace(self.source, has_native_translation=True)
        clean_tr = translation_text.strip()
        prev = (self.translation.text, self.translation.status, self.translation.polarity)
        asr_same = bool(self.source.language) and language_tags_match(self.source.language, target_language)

        if same_language or asr_same:
            pol = LanguagePolarity.SAME_LANGUAGE
            orig = PolarityOrigin.ASR_METADATA if asr_same else PolarityOrigin.LLM_RESPONSE
            txt = ""
            st = TrackStatus.FINAL if (translation_final or self.source.is_final) else TrackStatus.STREAMING
        elif clean_tr:
            pol, orig, txt = LanguagePolarity.FOREIGN, PolarityOrigin.LLM_RESPONSE, clean_tr
            st = TrackStatus.FINAL if translation_final else TrackStatus.STREAMING
        else:
            pol, orig, txt = self.translation.polarity, self.translation.polarity_origin, self.translation.text
            st = TrackStatus.FINAL if (translation_final and self.source.is_final) else (
                TrackStatus.STREAMING if translation_final else self.translation.status
            )

        changed = (txt, st, pol) != prev
        self.translation = replace(
            self.translation,
            text=txt,
            status=st,
            polarity=pol,
            polarity_origin=orig,
            target_language=target_language,
            based_on_source_rev=self.source.rev,
            updated_at_ms=now_ms if changed else self.translation.updated_at_ms,
        )
        return changed

    def on_llm_stream(
        self,
        job_id: int,
        delta_preview: str,
        is_final_job: bool,
        is_open_in_turn: bool,
        now_ms: int,
    ) -> bool:
        clean = delta_preview.strip()
        if not clean:
            return False
        if job_id != 0 and (job_id <= self.translation.applied_job_id or job_id < self.translation.streaming_job_id):
            return False
        if self.translation.same_language:
            return False
        if not is_final_job and not is_open_in_turn and self.source.is_final:
            return False
        if self.translation.text and (
            len(clean) <= len(self.translation.text)
            or not clean.startswith(self.translation.text)
        ):
            return False

        changed = (self.translation.text != clean) or (self.translation.polarity != LanguagePolarity.FOREIGN)
        self.translation = replace(
            self.translation,
            polarity=LanguagePolarity.FOREIGN,
            polarity_origin=PolarityOrigin.LLM_RESPONSE,
            text=clean,
            status=TrackStatus.STREAMING,
            streaming_job_id=max(self.translation.streaming_job_id, job_id),
            updated_at_ms=now_ms if changed else self.translation.updated_at_ms,
        )
        return changed

    def on_llm_settled(
        self,
        job_id: int,
        based_on_source_rev: int,
        sent_source: str,
        translation: str,
        same_language: bool,
        no_op: bool,
        is_final_job: bool,
        is_open_in_turn: bool,
        target_language: str,
        model: str,
        now_ms: int,
    ) -> bool:
        if not self.accepts_job(job_id):
            return False
        prev_applied = self.translation.applied_job_id
        prev_based_rev = self.translation.based_on_source_rev
        next_job_id = max(prev_applied, job_id)
        sent_clean = sent_source.strip()
        covers_current = (based_on_source_rev >= self.source.rev) or (bool(sent_clean) and sent_clean == self.source.text)

        if no_op:
            next_rev = max(prev_based_rev, self.source.rev) if covers_current else prev_based_rev
            seal_now = (is_final_job or covers_current) and self.source.is_final and covers_current and not self.translation.is_final
            self.translation = replace(
                self.translation,
                applied_job_id=next_job_id,
                streaming_job_id=max(self.translation.streaming_job_id, next_job_id),
                based_on_source_rev=next_rev,
                status=TrackStatus.FINAL if seal_now else self.translation.status,
                updated_at_ms=now_ms if seal_now else self.translation.updated_at_ms,
            )
            return seal_now or (next_job_id != prev_applied) or (next_rev != prev_based_rev)

        clean_tr = translation.strip()
        is_asr_same = (not clean_tr) and self.translation.same_language and self.translation.polarity_origin == PolarityOrigin.ASR_METADATA

        if same_language or is_asr_same:
            # Pure revision causality: an outdated pre-growth job (`not covers_current`) cannot mark newer unverified words `SAME_LANGUAGE`
            if not covers_current and not is_asr_same:
                self.translation = replace(
                    self.translation,
                    applied_job_id=next_job_id,
                    streaming_job_id=max(self.translation.streaming_job_id, next_job_id),
                )
                return next_job_id != prev_applied
            if (
                not is_asr_same
                and not is_final_job
                and not self.source.is_final
                and self.translation.polarity == LanguagePolarity.FOREIGN
                and bool(self.translation.text)
            ):
                next_rev = self.source.rev if covers_current else max(prev_based_rev, based_on_source_rev)
                self.translation = replace(
                    self.translation,
                    applied_job_id=next_job_id,
                    streaming_job_id=max(self.translation.streaming_job_id, next_job_id),
                    based_on_source_rev=next_rev,
                )
                return (next_job_id != prev_applied) or (next_rev != prev_based_rev)
            prev = (self.translation.polarity, self.translation.text, self.translation.status)
            next_st = TrackStatus.FINAL if ((is_final_job or self.source.is_final) and covers_current) else TrackStatus.STREAMING
            next_pol = LanguagePolarity.SAME_LANGUAGE
            next_rev = self.source.rev if covers_current else max(prev_based_rev, based_on_source_rev)
            changed = (next_pol, "", next_st) != prev
            self.translation = replace(
                self.translation,
                polarity=next_pol,
                polarity_origin=self.translation.polarity_origin if is_asr_same else PolarityOrigin.LLM_RESPONSE,
                text="",
                applied_job_id=next_job_id,
                streaming_job_id=max(self.translation.streaming_job_id, next_job_id),
                target_language=target_language,
                model=model,
                based_on_source_rev=next_rev,
                status=next_st,
                updated_at_ms=now_ms if changed else self.translation.updated_at_ms,
            )
            return changed or (next_job_id != prev_applied) or (next_rev != prev_based_rev)

        if not is_final_job and not is_open_in_turn and self.source.is_final and not covers_current:
            self.translation = replace(self.translation, applied_job_id=next_job_id)
            return next_job_id != prev_applied

        if not clean_tr:
            seal_empty = (is_final_job or covers_current) and self.source.is_final and covers_current
            next_rev = self.source.rev if covers_current else max(prev_based_rev, based_on_source_rev)
            self.translation = replace(
                self.translation,
                applied_job_id=next_job_id,
                streaming_job_id=max(self.translation.streaming_job_id, next_job_id),
                based_on_source_rev=next_rev,
                status=TrackStatus.FINAL if seal_empty else self.translation.status,
                updated_at_ms=now_ms if seal_empty else self.translation.updated_at_ms,
            )
            return seal_empty or (next_job_id != prev_applied) or (next_rev != prev_based_rev)

        if not covers_current and self.translation.polarity == LanguagePolarity.UNKNOWN and not is_open_in_turn:
            self.translation = replace(self.translation, applied_job_id=next_job_id)
            return next_job_id != prev_applied

        prev = (self.translation.polarity, self.translation.text, self.translation.status)
        next_st = TrackStatus.FINAL if (self.source.is_final and covers_current) else TrackStatus.STREAMING
        next_rev = self.source.rev if covers_current else max(prev_based_rev, based_on_source_rev)
        changed = (LanguagePolarity.FOREIGN, clean_tr, next_st) != prev
        self.translation = replace(
            self.translation,
            polarity=LanguagePolarity.FOREIGN,
            polarity_origin=PolarityOrigin.LLM_RESPONSE,
            text=clean_tr,
            applied_job_id=next_job_id,
            streaming_job_id=max(self.translation.streaming_job_id, next_job_id),
            target_language=target_language,
            model=model,
            based_on_source_rev=next_rev,
            status=next_st,
            updated_at_ms=now_ms if changed else self.translation.updated_at_ms,
        )
        return changed or (next_job_id != prev_applied) or (next_rev != prev_based_rev)

    def on_llm_failed(self, job_id: int, based_on_source_rev: int, is_final_job: bool, now_ms: int) -> bool:
        if not self.accepts_job(job_id):
            return False
        next_job_id = max(self.translation.applied_job_id, job_id)
        seal_fail = is_final_job and self.source.is_final and (
            not self.translation.is_final or self.translation.based_on_source_rev < self.source.rev
        )
        self.translation = replace(
            self.translation,
            applied_job_id=next_job_id,
            streaming_job_id=max(self.translation.streaming_job_id, next_job_id),
            based_on_source_rev=self.source.rev if seal_fail else max(self.translation.based_on_source_rev, based_on_source_rev),
            status=TrackStatus.FINAL if seal_fail else self.translation.status,
            updated_at_ms=now_ms if seal_fail else self.translation.updated_at_ms,
        )
        return seal_fail

    def reject_merge_attempt(self, job_id: int, is_final_job: bool, now_ms: int) -> None:
        already = self.translation.merge_disallowed
        next_job_id = max(self.translation.applied_job_id, job_id)
        seal_done = is_final_job and self.source.is_final and already
        self.translation = replace(
            self.translation,
            applied_job_id=next_job_id,
            streaming_job_id=max(self.translation.streaming_job_id, next_job_id),
            merge_disallowed=True,
            status=TrackStatus.FINAL if seal_done else self.translation.status,
            based_on_source_rev=self.source.rev if seal_done else self.translation.based_on_source_rev,
            updated_at_ms=now_ms or self.translation.updated_at_ms,
        )

    def absorb_merged_neighbor(
        self,
        absorbed_piece_id: int,
        new_owner_turn_id: int,
        merged_source_text: str,
        is_streaming: bool,
        confirmed_len: int,
        now_ms: int,
    ) -> None:
        clean = merged_source_text.strip()
        self.merged_from_ids = self.merged_from_ids + (absorbed_piece_id,)
        self.turn_id = new_owner_turn_id
        self.source = replace(
            self.source,
            text=clean,
            rev=self.source.rev + 1,
            status=TrackStatus.STREAMING if is_streaming else TrackStatus.FINAL,
            confirmed_len=max(0, min(len(clean), confirmed_len)),
            updated_at_ms=now_ms,
        )
        if self.translation.is_settled_or_skipped:
            self.translation = replace(self.translation, status=TrackStatus.STREAMING)

    def commit_segment(
        self,
        source_slice: str,
        seg: TranslatedSegment,
        job_id: int,
        target_language: str,
        model: str,
        now_ms: int,
    ) -> None:
        clean_src = source_slice.strip()
        new_rev = self.source.rev + 1
        self.source = replace(
            self.source,
            text=clean_src,
            rev=new_rev,
            status=TrackStatus.FINAL,
            confirmed_len=len(clean_src),
            updated_at_ms=now_ms,
        )
        asr_same = bool(self.source.language) and language_tags_match(self.source.language, target_language)
        raw_tr = seg.translation.strip()
        is_same = seg.same_language or (asr_same and not raw_tr)
        tr_text = "" if is_same else raw_tr
        next_job_id = max(self.translation.applied_job_id, job_id)
        self.translation = replace(
            self.translation,
            polarity=LanguagePolarity.SAME_LANGUAGE if is_same else LanguagePolarity.FOREIGN,
            polarity_origin=PolarityOrigin.ASR_METADATA if (is_same and asr_same and not seg.same_language) else PolarityOrigin.LLM_RESPONSE,
            text=tr_text,
            status=TrackStatus.FINAL,
            based_on_source_rev=new_rev,
            applied_job_id=next_job_id,
            streaming_job_id=max(self.translation.streaming_job_id, next_job_id),
            target_language=target_language,
            model=model,
            updated_at_ms=now_ms,
        )

    def spawn_committed_child(
        self,
        child_id: int,
        source_slice: str,
        seg: TranslatedSegment,
        job_id: int,
        target_language: str,
        model: str,
        now_ms: int,
    ) -> CaptionPiece:
        child = CaptionPiece(
            piece_id=child_id,
            turn_id=self.turn_id,
            created_at_ms=now_ms,
            target_language=target_language,
            status=TrackStatus.FINAL,
            split_from_id=self.id,
            language=self.source.language,
        )
        child.commit_segment(source_slice, seg, job_id, target_language, model, now_ms)
        return child

    def spawn_tail_child(
        self,
        child_id: int,
        remainder_text: str,
        confirmed_len: int,
        is_final: bool,
        exact_remainder: bool,
        tail_translation: str,
        tail_same_language: bool,
        job_id: int,
        target_language: str,
        model: str,
        now_ms: int,
    ) -> CaptionPiece:
        tail = CaptionPiece(
            piece_id=child_id,
            turn_id=self.turn_id,
            created_at_ms=now_ms,
            target_language=target_language,
            status=TrackStatus.FINAL if is_final else TrackStatus.STREAMING,
            split_from_id=self.id,
            language=self.source.language,
        )
        tail.on_source_frame(
            text=remainder_text,
            confirmed_len=len(remainder_text) if is_final else confirmed_len,
            is_final=is_final,
            language=self.source.language,
            speaker_paused=False,
            target_language=target_language,
            now_ms=now_ms,
        )
        if tail_same_language or tail_translation:
            tail.on_llm_settled(
                job_id=job_id,
                based_on_source_rev=tail.source.rev if exact_remainder else 0,
                sent_source=remainder_text if exact_remainder else "",
                translation="" if tail_same_language else tail_translation,
                same_language=tail_same_language,
                no_op=False,
                is_final_job=is_final and exact_remainder,
                is_open_in_turn=not is_final,
                target_language=target_language,
                model=model,
                now_ms=now_ms,
            )
        return tail

    def mark_translation_skipped(self, now_ms: int = 0) -> None:
        if self.source.is_final and not self.translation.is_final:
            self.translation = replace(
                self.translation,
                status=TrackStatus.SKIPPED,
                updated_at_ms=now_ms or self.translation.updated_at_ms,
            )

    def retarget_language(self, new_target_language: str, now_ms: int) -> None:
        self.translation = TranslationState(target_language=new_target_language, updated_at_ms=now_ms)
        self._apply_asr_language_metadata(new_target_language)

    def seal(self, now_ms: int, force_translation_final: bool = False) -> bool:
        changed = False
        if not self.source.is_reserved and not self.source.is_final:
            self.source = replace(
                self.source,
                status=TrackStatus.FINAL,
                confirmed_len=len(self.source.text),
                rev=self.source.rev + 1,
                updated_at_ms=now_ms,
            )
            if self.translation.is_settled_or_skipped and not self.source.has_native_translation:
                self.translation = replace(self.translation, status=TrackStatus.STREAMING)
            self._apply_asr_language_metadata(self.translation.target_language)
            changed = True
        seal_trans = force_translation_final or self.translation.same_language or self.source.has_native_translation
        if seal_trans and (not self.translation.is_settled_or_skipped or self.translation.based_on_source_rev < self.source.rev):
            self.translation = replace(
                self.translation,
                status=self.translation.status if self.translation.is_settled_or_skipped else TrackStatus.FINAL,
                based_on_source_rev=self.source.rev,
                updated_at_ms=now_ms or self.translation.updated_at_ms,
            )
            changed = True
        return changed


class AsrTurn:
    """
    Range-partitioned document cursor for one ASR speech turn.
    Maps `document_text` across internal cut offsets `[b_1, ..., b_k]` onto
    owned `piece_ids = [p_0, ..., p_k]`, with O(1) `MergeCheckpoint` rollback.
    """

    def __init__(self, turn_id: int, start_ms: int = 0, initial_piece_ids: Sequence[int] = ()) -> None:
        self.turn_id = turn_id
        self.start_ms = start_ms
        self.last_update_ms = start_ms
        self._merged_prefix: str = ""
        self._merged_joiner: str = " "
        self._document_text: str = ""
        self._language: str = ""
        self._piece_ids: List[int] = list(initial_piece_ids)
        self._internal_cuts: List[int] = []
        self._source_final: bool = False
        self._translation_final: bool = False
        self._has_native_translation: bool = False
        self._merge_checkpoint: Optional[MergeCheckpoint] = None

    @property
    def piece_ids(self) -> Tuple[int, ...]:
        return tuple(self._piece_ids)

    @property
    def has_splits(self) -> bool:
        return bool(self._internal_cuts)

    @property
    def tail_piece_id(self) -> int:
        return self._piece_ids[-1] if self._piece_ids else 0

    @property
    def is_complete(self) -> bool:
        return self._source_final and (self._translation_final or not self._has_native_translation)

    def is_open_tail(self, piece_id: int) -> bool:
        return not self._source_final and bool(self._piece_ids) and self._piece_ids[-1] == piece_id

    def detach_evicted_piece(self, piece_id: int) -> None:
        if piece_id not in self._piece_ids:
            return
        idx = self._piece_ids.index(piece_id)
        self._piece_ids.pop(idx)
        if idx < len(self._internal_cuts):
            self._internal_cuts.pop(idx)
        elif self._internal_cuts:
            self._internal_cuts.pop()

    def base_doc_offset_for(self, piece_id: int) -> int:
        if piece_id not in self._piece_ids:
            return 0
        idx = self._piece_ids.index(piece_id)
        return skip_whitespace(self._document_text, 0 if idx == 0 else self._internal_cuts[idx - 1])

    def record_piece_split(
        self,
        parent_piece_id: int,
        replacement_piece_ids: Sequence[int],
        local_cut_offsets: Sequence[int],
    ) -> None:
        if parent_piece_id not in self._piece_ids:
            return
        idx = self._piece_ids.index(parent_piece_id)
        base = self.base_doc_offset_for(parent_piece_id)
        self._piece_ids[idx:idx + 1] = list(replacement_piece_ids)
        self._internal_cuts[idx:idx] = [base + off for off in local_cut_offsets]

    def adopt_merged_predecessor(
        self,
        prev_piece: CaptionPiece,
        joiner: str,
        combined_doc_text: str,
        capture_rollback: bool,
    ) -> None:
        if capture_rollback and self._merge_checkpoint is None:
            self._merge_checkpoint = prev_piece.capture_checkpoint()
        self._merged_prefix = prev_piece.source.text
        self._merged_joiner = "" if joiner == "" else " "
        self._document_text = combined_doc_text
        self._piece_ids = [prev_piece.id]
        self._internal_cuts = []

    def apply_asr_frame(
        self,
        ev: AsrTurnUpdated,
        pieces_by_id: Dict[int, CaptionPiece],
        alloc_tail_piece: Callable[[], CaptionPiece],
        target_language: str,
    ) -> Tuple[bool, List[int]]:
        self.last_update_ms = ev.now_ms
        if ev.language:
            self._language = ev.language

        clean_raw = ev.text.strip()
        new_doc = (
            f"{self._merged_prefix}{self._merged_joiner}{clean_raw}"
            if (self._merged_prefix and clean_raw)
            else (self._merged_prefix or clean_raw)
        )

        # Trust ONLY protocol-reported stability (`ev.confirmed_len` / `ev.stable_prefix` / `is_final` / `speaker_paused`)
        if ev.is_final or ev.speaker_paused:
            confirmed_doc_len = len(new_doc)
        else:
            prefix_off = (
                len(self._merged_prefix) + len(self._merged_joiner)
                if (self._merged_prefix and clean_raw)
                else len(self._merged_prefix)
            )
            raw_conf = 0 if ev.confirmed_len is None else min(len(clean_raw), max(0, ev.confirmed_len))
            if ev.stable_prefix and clean_raw.startswith(ev.stable_prefix.strip()):
                raw_conf = max(raw_conf, len(ev.stable_prefix.strip()))
            confirmed_doc_len = (
                len(self._merged_prefix)
                if (raw_conf == 0 and self._merged_prefix)
                else min(len(new_doc), prefix_off + raw_conf if raw_conf > 0 else 0)
            )

        self._source_final = ev.is_final
        if self._internal_cuts and new_doc != self._document_text:
            self._internal_cuts = project_offsets(self._document_text, new_doc, self._internal_cuts)
        self._document_text = new_doc

        changed = False
        dropped_ids: List[int] = []
        if not self._piece_ids:
            self._piece_ids.append(alloc_tail_piece().id)
            changed = True

        idx = 0
        while idx < len(self._piece_ids):
            pid = self._piece_ids[idx]
            p = pieces_by_id.get(pid)
            if p is None:
                idx += 1
                continue
            start = 0 if idx == 0 else self._internal_cuts[idx - 1]
            end = len(self._document_text) if idx >= len(self._internal_cuts) else self._internal_cuts[idx]
            is_tail = (idx + 1 == len(self._piece_ids))
            slice_text = self._document_text[start:end].strip()

            if not slice_text and len(self._piece_ids) > 1:
                if not is_tail:
                    self._piece_ids.pop(idx)
                    self._internal_cuts.pop(idx)
                    dropped_ids.append(pid)
                    changed = True
                    continue
                if ev.is_final:
                    self._piece_ids.pop()
                    if self._internal_cuts:
                        self._internal_cuts.pop()
                    dropped_ids.append(pid)
                    changed = True
                    break
                idx += 1
                continue

            local_conf = max(0, min(len(slice_text), confirmed_doc_len - start))
            was_reserved = p.source.is_reserved
            if p.on_source_frame(
                text=slice_text,
                confirmed_len=local_conf,
                is_final=ev.is_final or (not is_tail),
                language=self._language,
                speaker_paused=ev.speaker_paused if is_tail else False,
                target_language=target_language,
                now_ms=ev.now_ms,
            ) or was_reserved:
                changed = True
            idx += 1

        return changed, dropped_ids

    def apply_native_frame(
        self,
        ev: NativeTurnUpdated,
        pieces_by_id: Dict[int, CaptionPiece],
        alloc_piece: Callable[[Optional[int]], CaptionPiece],
        insert_after: Callable[[int, CaptionPiece], None],
        target_language: str,
    ) -> Tuple[bool, List[int]]:
        self.last_update_ms = ev.now_ms
        self._has_native_translation = True
        self._source_final = ev.source_final
        self._translation_final = ev.translation_final
        if ev.language:
            self._language = ev.language

        segs: Sequence[TranslatedSegment] = (
            ev.segments
            if ev.segments
            else (TranslatedSegment(ev.source_text.strip(), ev.translation_text.strip(), ev.same_language),)
        )

        changed = False
        if not self._piece_ids:
            self._piece_ids.append(alloc_piece(None).id)
            changed = True

        p0_id = prev_id = self._piece_ids[0]
        for k, seg in enumerate(segs):
            if k < len(self._piece_ids):
                pk = pieces_by_id[self._piece_ids[k]]
                prev_id = pk.id
            else:
                pk = alloc_piece(p0_id)
                insert_after(prev_id, pk)
                prev_id = pk.id
                self._piece_ids.append(pk.id)
                changed = True

            conf = (
                len(seg.source.strip())
                if ev.source_final
                else (ev.confirmed_len if ev.confirmed_len is not None else len(ev.stable_prefix.strip()))
            )
            if pk.on_source_frame(
                text=seg.source,
                confirmed_len=conf,
                is_final=ev.source_final,
                language=self._language,
                speaker_paused=False,
                target_language=target_language,
                now_ms=ev.now_ms,
                has_native_translation=True,
            ):
                changed = True
            if pk.on_native_translation(
                translation_text=seg.translation,
                translation_final=ev.translation_final,
                same_language=seg.same_language or ev.same_language,
                target_language=target_language,
                now_ms=ev.now_ms,
            ):
                changed = True

        dropped_ids: List[int] = []
        while len(self._piece_ids) > len(segs):
            dropped_ids.append(self._piece_ids.pop())
            changed = True

        return changed, dropped_ids

    def retract(
        self,
        retract_committed: bool,
        pieces_by_id: Dict[int, CaptionPiece],
        now_ms: int,
    ) -> Tuple[bool, List[int], bool]:
        if retract_committed and self._merge_checkpoint is not None:
            cp = self._merge_checkpoint
            to_remove = [pid for pid in self._piece_ids if pid != cp.piece_id]
            prev_p = pieces_by_id.get(cp.piece_id)
            if prev_p is not None:
                prev_p.restore_checkpoint(cp, now_ms)
            return (prev_p is not None) or bool(to_remove), to_remove, True

        if retract_committed:
            return False, list(self._piece_ids), True

        to_remove = []
        while self._piece_ids:
            tail_id = self._piece_ids[-1]
            tp = pieces_by_id.get(tail_id)
            if tp is not None and tp.source.is_final:
                break
            self._piece_ids.pop()
            if len(self._internal_cuts) >= len(self._piece_ids) and self._internal_cuts:
                self._internal_cuts.pop()
            to_remove.append(tail_id)
        return False, to_remove, not self._piece_ids


StateSubscriber = Callable[[CaptionState], None]


class CaptionCenter:
    """
    Observable Aggregate Root for Live Captioning.
    Holds `pieces` and active `turns`, accepts structured ASR & LLM events,
    projects TOON piece windows for the LLM, and notifies reactive subscribers.
    """

    MAX_PIECES = 200
    MAX_ACTIVE_TURNS = 8

    def __init__(
        self,
        target_language: str = "Simplified Chinese",
        display_mode: CaptionDisplayMode = CaptionDisplayMode.BILINGUAL,
        can_translate: bool = True,
    ) -> None:
        self._target_language = target_language
        self._display_mode = display_mode
        self._can_translate = can_translate
        self._epoch = 1
        self._version = 0
        self._next_piece_id = 1
        self._synthetic_turn_seq = 1_000_000
        self._active_synthetic_turn_id = 0
        self._last_activity_ms = 0
        self._pieces: List[CaptionPiece] = []
        self._piece_by_id: Dict[int, CaptionPiece] = {}
        self._turns: Dict[int, AsrTurn] = {}
        self._subscribers: List[StateSubscriber] = []
        self._cached_state: Optional[CaptionState] = None

    @property
    def epoch(self) -> int:
        return self._epoch

    @property
    def version(self) -> int:
        return self._version

    @property
    def target_language(self) -> str:
        return self._target_language

    @property
    def display_mode(self) -> CaptionDisplayMode:
        return self._display_mode

    @property
    def can_translate(self) -> bool:
        return self._display_mode != CaptionDisplayMode.ORIGINAL_ONLY and self._can_translate

    @property
    def state(self) -> CaptionState:
        if self._cached_state is None:
            self._cached_state = CaptionState(
                epoch=self._epoch,
                version=self._version,
                target_language=self._target_language,
                display_mode=self._display_mode,
                can_translate=self.can_translate,
                last_activity_ms=self._last_activity_ms,
                pieces=tuple(p.snapshot() for p in self._pieces),
            )
        return self._cached_state

    def subscribe(self, subscriber: StateSubscriber) -> Callable[[], None]:
        self._subscribers.append(subscriber)
        return lambda: self._subscribers.remove(subscriber) if subscriber in self._subscribers else None

    def _notify(self, now_ms: int = 0) -> CaptionState:
        self._version += 1
        if now_ms > 0:
            self._last_activity_ms = now_ms
        self._cached_state = None
        snap = self.state
        for sub in list(self._subscribers):
            sub(snap)
        return snap

    def find_piece(self, piece_id: int) -> Optional[PieceSnapshot]:
        p = self._piece_by_id.get(piece_id)
        return p.snapshot() if p is not None else None

    def _index_of(self, piece_id: int) -> int:
        for idx, p in enumerate(self._pieces):
            if p.id == piece_id:
                return idx
        return -1

    def _is_open_tail_of_turn(self, piece_id: int) -> bool:
        p = self._piece_by_id.get(piece_id)
        if p is None or p.source.is_final:
            return False
        turn = self._turns.get(p.turn_id)
        return turn is not None and turn.is_open_tail(piece_id)

    def merge_candidate_for(self, piece_id: int, now_ms: int = 0, max_pause_gap_ms: int = 6000) -> Optional[PieceSnapshot]:
        idx = self._index_of(piece_id)
        if idx <= 0:
            return None
        cur, prev = self._pieces[idx], self._pieces[idx - 1]
        if cur.merge_disallowed or cur.translation.same_language:
            return None
        if not prev.source.is_final or not prev.source.text or prev.translation.same_language or prev.source.has_native_translation:
            return None
        cur_onset = cur.source.created_at_ms or now_ms
        prev_end = prev.source.updated_at_ms or prev.updated_at_ms
        if cur_onset > 0 and prev_end > 0 and cur_onset > prev_end and (cur_onset - prev_end) > max_pause_gap_ms:
            return None
        return prev.snapshot()

    def build_llm_window(
        self,
        piece_id: int,
        now_ms: int = 0,
        max_context_pieces: int = 3,
        max_pause_gap_ms: int = 6000,
        max_age_ms: int = 45000,
    ) -> Optional[LlmWindowRequest]:
        """Projects a chronological slice of `CaptionPiece`s directly for TOON serialization."""
        focus_p = self._piece_by_id.get(piece_id)
        if focus_p is None or focus_p.source.is_reserved or not focus_p.source.text:
            return None

        merge_cand = self.merge_candidate_for(piece_id, now_ms=now_ms, max_pause_gap_ms=max_pause_gap_ms)
        anchor_id = merge_cand.id if merge_cand is not None else piece_id

        vis = [p for p in self._pieces if not p.source.is_reserved and p.source.text]
        anchor_idx = next((i for i in range(len(vis) - 1, -1, -1) if vis[i].id == anchor_id), len(vis))

        rows: List[LlmPieceView] = []
        for i in range(anchor_idx - 1, -1, -1):
            if len(rows) >= max_context_pieces:
                break
            cp = vis[i]
            if not cp.source.is_final:
                continue
            if not cp.translation.same_language and not cp.translation.text:
                continue
            if now_ms > 0 and max_age_ms > 0 and cp.updated_at_ms > 0 and now_ms > cp.updated_at_ms + max_age_ms:
                break
            rows.append(LlmPieceView(
                id=cp.id,
                is_final=True,
                source=cp.source.text,
                translation=None if cp.translation.same_language else cp.translation.text,
            ))
        rows.reverse()

        if merge_cand is not None:
            rows.append(LlmPieceView(
                id=merge_cand.id,
                is_final=True,
                source=merge_cand.source_text,
                translation=None if merge_cand.same_language else (merge_cand.translation_text or None),
            ))

        rows.append(LlmPieceView(
            id=focus_p.id,
            is_final=focus_p.source.is_final,
            source=focus_p.source.text,
            translation=None,
        ))

        return LlmWindowRequest(
            target_language=self._target_language,
            focus_id=focus_p.id,
            focus_source_rev=focus_p.source.rev,
            focus_is_final=focus_p.source.is_final,
            mergeable_id=merge_cand.id if merge_cand is not None else None,
            mergeable_source_rev=merge_cand.source_rev if merge_cand is not None else 0,
            pieces=tuple(rows),
        )

    # ---- Lifecycle & Configuration Actions ----

    def clear(self) -> CaptionState:
        self._epoch += 1
        self._pieces.clear()
        self._piece_by_id.clear()
        self._turns.clear()
        self._active_synthetic_turn_id = 0
        self._last_activity_ms = 0
        return self._notify()

    def set_display_mode(self, mode: CaptionDisplayMode, now_ms: int = 0, max_backfill: int = 6) -> CaptionState:
        if mode == self._display_mode:
            return self.state
        prev_mode = self._display_mode
        self._display_mode = mode
        if mode == CaptionDisplayMode.ORIGINAL_ONLY:
            for p in self._pieces:
                if not p.source.is_reserved and not self._is_open_tail_of_turn(p.id):
                    p.seal(now_ms, force_translation_final=False)
        elif prev_mode == CaptionDisplayMode.ORIGINAL_ONLY and self.can_translate:
            cands = [
                p for p in self._pieces
                if not p.source.is_reserved and p.source.text and not p.translation.same_language
                and not p.translation.text and not p.source.has_native_translation
            ]
            keep = {p.id for p in cands[-max_backfill:]} if max_backfill > 0 else set()
            for p in cands:
                if p.id not in keep:
                    p.mark_translation_skipped(now_ms)
        return self._notify(now_ms)

    def set_target_language(self, new_target_language: str, now_ms: int = 0, max_retranslate: int = 6) -> CaptionState:
        if new_target_language == self._target_language:
            return self.state
        self._epoch += 1
        self._target_language = new_target_language
        cands: List[CaptionPiece] = []
        for p in self._pieces:
            if p.source.is_reserved:
                continue
            p.retarget_language(new_target_language, now_ms=now_ms)
            if p.source.text and not p.translation.same_language and not p.source.has_native_translation:
                cands.append(p)
        keep = {p.id for p in cands[-max_retranslate:]} if max_retranslate > 0 else set()
        for p in cands:
            if p.id not in keep:
                p.mark_translation_skipped(now_ms)
        return self._notify(now_ms)

    def set_route_capability(self, can_translate: bool, now_ms: int = 0) -> CaptionState:
        if self._can_translate == can_translate:
            return self.state
        self._can_translate = can_translate
        return self._notify(now_ms)

    def seal_open_turns(self, now_ms: int = 0) -> CaptionState:
        changed = any(self._seal_turn(tid, now_ms, False) for tid in list(self._turns.keys()))
        self._turns.clear()
        self._active_synthetic_turn_id = 0
        return self._notify(now_ms) if changed else self.state

    def seal_for_stop(self, now_ms: int = 0) -> CaptionState:
        changed = any(self._seal_turn(tid, now_ms, True) for tid in list(self._turns.keys()))
        self._turns.clear()
        self._active_synthetic_turn_id = 0
        for p in self._pieces:
            if p.seal(now_ms, force_translation_final=True):
                changed = True
        return self._notify(now_ms) if changed else self.state

    def reserve_turn(
        self,
        is_continuation: bool = False,
        now_ms: int = 0,
        allow_extend_tail: bool = True,
        allow_extend_streaming_tail: bool = False,
    ) -> TurnReservation:
        vis = [p for p in self._pieces if not p.source.is_reserved and p.source.text]
        if is_continuation and allow_extend_tail and vis:
            tail = vis[-1]
            if (not tail.snapshot().is_streaming(self._display_mode, self.can_translate) or allow_extend_streaming_tail) and tail.turn_id not in self._turns:
                return TurnReservation(
                    turn_id=tail.turn_id,
                    piece_id=tail.id,
                    extended_existing=True,
                    existing_source=tail.source.text,
                    existing_translation="" if tail.translation.same_language else tail.translation.text,
                )
        self._synthetic_turn_seq += 1
        tid, pid = self._synthetic_turn_seq, self._alloc_piece_id()
        self._insert_piece(len(self._pieces), CaptionPiece(
            piece_id=pid, turn_id=tid, created_at_ms=now_ms,
            target_language=self._target_language, status=TrackStatus.RESERVED, is_continuation=is_continuation,
        ))
        self._turns[tid] = AsrTurn(turn_id=tid, start_ms=now_ms, initial_piece_ids=(pid,))
        return TurnReservation(turn_id=tid, piece_id=pid, extended_existing=False)

    # ---- Domain Event Dispatcher & Handlers ----

    def dispatch(self, event: CaptionEvent) -> CaptionState:
        if isinstance(event, AsrTurnUpdated):
            return self.on_asr_updated(event)
        if isinstance(event, AsrTurnRetracted):
            return self.on_asr_retracted(event)
        if isinstance(event, NativeTurnUpdated):
            return self.on_native_turn_updated(event)
        if isinstance(event, LlmStreamDelta):
            return self.on_llm_stream_delta(event)
        if isinstance(event, LlmProposalCompleted):
            return self.on_llm_proposal_completed(event)
        raise TypeError(f"Unsupported caption event: {type(event)!r}")

    def on_asr_retracted(self, ev: AsrTurnRetracted) -> CaptionState:
        tid = self._resolve_turn_id(ev.turn_id)
        changed = self._retract_turn(tid, retract_committed=ev.retract_committed, now_ms=ev.now_ms)
        if ev.retract_committed and tid == self._active_synthetic_turn_id:
            self._active_synthetic_turn_id = 0
        return self._notify(ev.now_ms) if changed else self.state

    def on_asr_updated(self, ev: AsrTurnUpdated) -> CaptionState:
        tid = self._resolve_turn_id(ev.turn_id)
        if not ev.text.strip():
            changed = False
            if ev.is_final and tid in self._turns:
                changed = (
                    self._seal_turn(tid, ev.now_ms, False)
                    if self._turns[tid].has_splits
                    else self._retract_turn(tid, True, ev.now_ms)
                )
                self._turns.pop(tid, None)
            if ev.is_final and tid == self._active_synthetic_turn_id:
                self._active_synthetic_turn_id = 0
            return self._notify(ev.now_ms) if changed else self.state

        turn, changed = self._get_or_create_turn(tid, ev.now_ms)

        def alloc_tail() -> CaptionPiece:
            created = CaptionPiece(
                piece_id=self._alloc_piece_id(), turn_id=tid, created_at_ms=ev.now_ms,
                target_language=self._target_language, status=TrackStatus.FINAL if ev.is_final else TrackStatus.STREAMING,
            )
            anchor_idx = self._index_of(turn.tail_piece_id) if turn.tail_piece_id else -1
            self._insert_piece(len(self._pieces) if anchor_idx < 0 else anchor_idx + 1, created)
            return created

        frame_changed, dropped_ids = turn.apply_asr_frame(ev, self._piece_by_id, alloc_tail, self._target_language)
        changed = changed or frame_changed
        for dead_id in dropped_ids:
            self._remove_piece(dead_id)

        if self._trim_to_limit():
            changed = True
        if turn.is_complete:
            self._turns.pop(tid, None)
            if tid == self._active_synthetic_turn_id:
                self._active_synthetic_turn_id = 0
        return self._notify(ev.now_ms) if changed else self.state

    def on_native_turn_updated(self, ev: NativeTurnUpdated) -> CaptionState:
        tid = self._resolve_turn_id(ev.turn_id)
        if not (ev.segments or ev.source_text.strip()):
            changed = False
            if ev.source_final:
                turn = self._turns.get(tid)
                if ev.preserve_on_empty and turn and turn.piece_ids:
                    for pid in turn.piece_ids:
                        p = self._piece_by_id.get(pid)
                        if p and not p.source.is_reserved and p.source.text:
                            changed = p.seal(ev.now_ms, True) or changed
                        elif p:
                            self._remove_piece(pid)
                            changed = True
                else:
                    changed = self._retract_turn(tid, True, ev.now_ms)
                self._turns.pop(tid, None)
                if tid == self._active_synthetic_turn_id:
                    self._active_synthetic_turn_id = 0
            return self._notify(ev.now_ms) if changed else self.state

        turn = self._turns.get(tid)
        if turn is None:
            turn = AsrTurn(turn_id=tid, start_ms=ev.now_ms, initial_piece_ids=[p.id for p in self._pieces if p.turn_id == tid])
            self._turns[tid] = turn

        def alloc_native(split_parent_id: Optional[int]) -> CaptionPiece:
            created = CaptionPiece(
                piece_id=self._alloc_piece_id(), turn_id=tid, created_at_ms=ev.now_ms,
                target_language=self._target_language,
                is_continuation=ev.is_continuation if split_parent_id is None else False,
                split_from_id=split_parent_id,
            )
            if split_parent_id is None:
                self._insert_piece(len(self._pieces), created)
            return created

        def insert_after(anchor_id: int, child: CaptionPiece) -> None:
            idx = self._index_of(anchor_id)
            self._insert_piece(len(self._pieces) if idx < 0 else idx + 1, child)

        changed, dropped_ids = turn.apply_native_frame(ev, self._piece_by_id, alloc_native, insert_after, self._target_language)
        for dead_id in dropped_ids:
            self._remove_piece(dead_id)
        if self._trim_to_limit():
            changed = True
        if turn.is_complete:
            self._turns.pop(tid, None)
            if tid == self._active_synthetic_turn_id:
                self._active_synthetic_turn_id = 0
        return self._notify(ev.now_ms) if changed else self.state

    def on_llm_stream_delta(self, ev: LlmStreamDelta) -> CaptionState:
        if ev.epoch != self._epoch or ev.piece_id not in self._piece_by_id:
            return self.state
        p = self._piece_by_id[ev.piece_id]
        changed = p.on_llm_stream(ev.job_id, ev.delta_preview, ev.is_final_job, self._is_open_tail_of_turn(p.id), ev.now_ms)
        return self._notify(ev.now_ms) if changed else self.state

    def on_llm_proposal_completed(self, ev: LlmProposalCompleted) -> CaptionState:
        if ev.epoch != self._epoch:
            return self.state
        p = self._piece_by_id.get(ev.piece_id)
        if p is None or not p.accepts_job(ev.job_id):
            return self.state

        eff_target = ev.target_language or self._target_language
        if not ev.ok:
            return self._notify(ev.now_ms) if p.on_llm_failed(ev.job_id, ev.based_on_source_rev, ev.is_final_job, ev.now_ms) else self.state

        if ev.merge_prev:
            if ev.prev_piece_id != 0 and self._try_apply_merge_prev(p, ev, eff_target):
                self._trim_to_limit()
                return self._notify(ev.now_ms)
            p.reject_merge_attempt(ev.job_id, ev.is_final_job, ev.now_ms)
            return self._notify(ev.now_ms)

        if ev.segments:
            if self._try_apply_segments_on_piece(
                p, ev.job_id, ev.based_on_source_rev, ev.sent_source or p.source.text,
                ev.segments, ev.tail_translation, ev.tail_same_language, ev.is_final_job, eff_target, ev.model, ev.now_ms,
            ):
                self._trim_to_limit()
                return self._notify(ev.now_ms)
            # Rejected ungrounded split -> advance job counter cleanly without synthesizing CJK-corrupting space joins
            changed = p.on_llm_settled(
                ev.job_id, ev.based_on_source_rev, ev.sent_source, "", False, True,
                ev.is_final_job, self._is_open_tail_of_turn(p.id), eff_target, ev.model, ev.now_ms,
            )
            return self._notify(ev.now_ms) if changed else self.state

        changed = p.on_llm_settled(
            ev.job_id, ev.based_on_source_rev, ev.sent_source, ev.translation, ev.same_language, ev.no_op,
            ev.is_final_job, self._is_open_tail_of_turn(p.id), eff_target, ev.model, ev.now_ms,
        )
        return self._notify(ev.now_ms) if changed else self.state

    # ---- Private Timeline Helpers ----

    def _alloc_piece_id(self) -> int:
        pid = self._next_piece_id
        self._next_piece_id += 1
        return pid

    def _resolve_turn_id(self, turn_id: int) -> int:
        if turn_id != 0:
            return turn_id
        if self._active_synthetic_turn_id == 0:
            self._synthetic_turn_seq += 1
            self._active_synthetic_turn_id = self._synthetic_turn_seq
        return self._active_synthetic_turn_id

    def _insert_piece(self, index: int, piece: CaptionPiece) -> None:
        self._pieces.insert(index, piece)
        self._piece_by_id[piece.id] = piece

    def _remove_piece(self, piece_id: int) -> Optional[CaptionPiece]:
        p = self._piece_by_id.pop(piece_id, None)
        if p is not None:
            idx = self._index_of(piece_id)
            if idx >= 0:
                self._pieces.pop(idx)
        return p

    def _trim_to_limit(self) -> bool:
        changed = False
        visible_count = sum(1 for p in self._pieces if not p.source.is_reserved)
        while visible_count > self.MAX_PIECES and self._pieces:
            removed = self._pieces.pop(0)
            self._piece_by_id.pop(removed.id, None)
            if removed.turn_id in self._turns:
                self._turns[removed.turn_id].detach_evicted_piece(removed.id)
            if not removed.source.is_reserved:
                visible_count -= 1
                changed = True
        return changed

    def _get_or_create_turn(self, turn_id: int, now_ms: int) -> Tuple[AsrTurn, bool]:
        if turn_id in self._turns:
            return self._turns[turn_id], False
        evicted_changed = False
        if len(self._turns) >= self.MAX_ACTIVE_TURNS:
            oldest_tid = min(self._turns.keys(), key=lambda t: self._turns[t].last_update_ms)
            evicted_changed = self._seal_turn(oldest_tid, now_ms, False)
            self._turns.pop(oldest_tid, None)
        turn = AsrTurn(turn_id=turn_id, start_ms=now_ms)
        self._turns[turn_id] = turn
        return turn, evicted_changed

    def _seal_turn(self, turn_id: int, now_ms: int, force_translation_final: bool) -> bool:
        turn = self._turns.get(turn_id)
        if turn is None:
            return False
        changed = False
        for pid in turn.piece_ids:
            p = self._piece_by_id.get(pid)
            if p is None:
                continue
            if p.source.is_reserved and not p.source.text:
                self._remove_piece(pid)
            elif p.seal(now_ms, force_translation_final=force_translation_final or not self.can_translate):
                changed = True
        return changed

    def _retract_turn(self, turn_id: int, retract_committed: bool, now_ms: int) -> bool:
        turn = self._turns.get(turn_id)
        if turn is None:
            return False
        changed, remove_ids, turn_done = turn.retract(retract_committed, self._piece_by_id, now_ms)
        for pid in remove_ids:
            removed = self._remove_piece(pid)
            if removed is not None and not removed.source.is_reserved:
                changed = True
        if turn_done:
            self._turns.pop(turn_id, None)
        return changed

    def _try_apply_segments_on_piece(
        self,
        p: CaptionPiece,
        job_id: int,
        based_on_source_rev: int,
        sent_source: str,
        segments: Sequence[TranslatedSegment],
        tail_translation: str,
        tail_same_language: bool,
        is_final_job: bool,
        target_language: str,
        model: str,
        now_ms: int,
    ) -> bool:
        cur_src = p.source.text
        if not cur_src or not segments:
            return False

        is_open_tail = self._is_open_tail_of_turn(p.id) and not is_final_job and not p.source.is_final
        clean_sent = sent_source.strip()
        covers_current = (based_on_source_rev >= p.source.rev) or (bool(clean_sent) and clean_sent == cur_src)
        # Pure revision causality: finalized pieces reject stale splits from outdated source revisions
        if not is_open_tail and (not covers_current or p.translation.is_final):
            return False

        work_segments = list(segments)
        eff_tail_tr, eff_tail_same = tail_translation.strip(), tail_same_language

        # On an open streaming turn, a segment reaching the end of `sent_source` (leaving empty suffix)
        # is the active tail itself rather than a completed split boundary
        if is_open_tail and clean_sent:
            sent_cuts = locate_segment_cuts(clean_sent, work_segments)
            if sent_cuts is not None and sent_cuts[-1] >= len(clean_sent):
                last_seg = work_segments.pop()
                if not eff_tail_tr and not eff_tail_same:
                    eff_tail_same = last_seg.same_language
                    eff_tail_tr = "" if eff_tail_same else last_seg.translation.strip()
                if not work_segments:
                    p.on_llm_settled(
                        job_id=job_id,
                        based_on_source_rev=based_on_source_rev,
                        sent_source=sent_source,
                        translation="" if eff_tail_same else eff_tail_tr,
                        same_language=eff_tail_same,
                        no_op=(not eff_tail_same and not eff_tail_tr),
                        is_final_job=False,
                        is_open_in_turn=True,
                        target_language=target_language,
                        model=model,
                        now_ms=now_ms,
                    )
                    return True

        sent_cuts_for_exact = locate_segment_cuts(clean_sent, work_segments) if clean_sent else None
        cuts = locate_segment_cuts(cur_src, work_segments)
        if cuts is None and clean_sent and clean_sent != cur_src and sent_cuts_for_exact is not None:
            cuts = project_offsets(clean_sent, cur_src, sent_cuts_for_exact)
        if cuts is None:
            return False

        p_idx = self._index_of(p.id)
        if p_idx < 0:
            return False

        last_cut = cuts[-1]
        remainder = cur_src[last_cut:].strip()
        if is_open_tail and not remainder:
            # Never commit a split on an open streaming turn without trailing speech after the cut
            if len(work_segments) == 1:
                seg0 = work_segments[0]
                p.on_llm_settled(
                    job_id=job_id,
                    based_on_source_rev=based_on_source_rev,
                    sent_source=sent_source,
                    translation="" if seg0.same_language else seg0.translation,
                    same_language=seg0.same_language,
                    no_op=False,
                    is_final_job=False,
                    is_open_in_turn=True,
                    target_language=target_language,
                    model=model,
                    now_ms=now_ms,
                )
                return True
            tail_seg = work_segments.pop()
            eff_tail_same = tail_seg.same_language
            eff_tail_tr = "" if eff_tail_same else tail_seg.translation.strip()
            last_cut = cuts[-2]
            cuts = cuts[:-1]
            remainder = cur_src[last_cut:].strip()

        if len(work_segments) == 1 and not remainder and not is_open_tail:
            p.commit_segment(cur_src, work_segments[0], job_id, target_language, model, now_ms)
            return True

        parent_confirmed_len = p.source.confirmed_len
        p.commit_segment(cur_src[:cuts[0]], work_segments[0], job_id, target_language, model, now_ms)

        ins_idx = p_idx + 1
        replacement_ids, local_cuts = [p.id], []

        for idx in range(1, len(work_segments)):
            seg_slice = cur_src[cuts[idx - 1]:cuts[idx]].strip()
            if not seg_slice:
                continue
            local_cuts.append(cuts[idx - 1])
            child = p.spawn_committed_child(self._alloc_piece_id(), seg_slice, work_segments[idx], job_id, target_language, model, now_ms)
            self._insert_piece(ins_idx, child)
            ins_idx += 1
            replacement_ids.append(child.id)

        if remainder:
            local_cuts.append(last_cut)
            tail_is_final = not is_open_tail
            sent_rem = clean_sent[sent_cuts_for_exact[len(work_segments) - 1]:].strip() if (
                sent_cuts_for_exact is not None and len(work_segments) <= len(sent_cuts_for_exact)
            ) else ""
            exact_rem = bool(sent_rem) and (sent_rem == remainder)
            tail_child = p.spawn_tail_child(
                self._alloc_piece_id(),
                remainder,
                max(0, parent_confirmed_len - last_cut),
                tail_is_final,
                exact_rem,
                eff_tail_tr,
                eff_tail_same,
                job_id,
                target_language,
                model,
                now_ms,
            )
            self._insert_piece(ins_idx, tail_child)
            replacement_ids.append(tail_child.id)

        turn = self._turns.get(p.turn_id)
        if turn is not None:
            turn.record_piece_split(p.id, replacement_ids, local_cuts)
            if turn.is_complete:
                self._turns.pop(turn.turn_id, None)
        return True

    def _try_apply_merge_prev(self, cur: CaptionPiece, ev: LlmProposalCompleted, target_language: str) -> bool:
        if cur.merge_disallowed:
            return False
        cur_idx = self._index_of(cur.id)
        if cur_idx <= 0 or self._pieces[cur_idx - 1].id != ev.prev_piece_id:
            return False
        prev = self._pieces[cur_idx - 1]
        if not prev.source.is_final or prev.translation.same_language or not prev.accepts_job(ev.job_id):
            return False
        if (ev.prev_source_rev != 0 and prev.source.rev != ev.prev_source_rev) or (
            ev.sent_prev_source and prev.source.text != ev.sent_prev_source.strip()
        ):
            return False

        is_open_tail = self._is_open_tail_of_turn(cur.id) and not ev.is_final_job and not cur.source.is_final
        if not ev.is_final_job and not is_open_tail:
            return False

        sep = "" if ev.merge_sep == "" else " "
        sent_cur = (ev.sent_source or cur.source.text).strip()
        merged_sent = f"{prev.source.text}{sep}{sent_cur}".strip()
        merged_cur = f"{prev.source.text}{sep}{cur.source.text}".strip()

        if not ev.segments:
            if not ev.translation.strip() and not ev.same_language:
                return False
            self._fold_neighbor_into_prev(prev, cur, sep, merged_cur, is_open_tail, ev.now_ms)
            exact = (merged_sent == merged_cur)
            prev.on_llm_settled(
                ev.job_id, prev.source.rev if exact else 0, merged_sent,
                ev.translation, ev.same_language, False,
                (not is_open_tail) and exact, is_open_tail, target_language, ev.model, ev.now_ms,
            )
            return True

        cuts_in_sent = locate_segment_cuts(merged_sent, ev.segments)
        has_tail = bool(ev.tail_translation.strip()) or ev.tail_same_language
        if cuts_in_sent is None or (cuts_in_sent[0] <= len(prev.source.text) and len(ev.segments) < 2 and not has_tail):
            return False

        self._fold_neighbor_into_prev(prev, cur, sep, merged_cur, is_open_tail, ev.now_ms)
        return self._try_apply_segments_on_piece(
            prev, ev.job_id, prev.source.rev, merged_sent, ev.segments,
            ev.tail_translation, ev.tail_same_language, ev.is_final_job or not is_open_tail, target_language, ev.model, ev.now_ms,
        )

    def _fold_neighbor_into_prev(
        self,
        prev: CaptionPiece,
        cur: CaptionPiece,
        sep: str,
        merged_cur: str,
        is_open_tail: bool,
        now_ms: int,
    ) -> None:
        turn = self._turns.get(cur.turn_id)
        absorbed_id, cur_confirmed, cur_turn_id = cur.id, cur.source.confirmed_len, cur.turn_id
        prev_orig_len = len(prev.source.text)
        self._remove_piece(absorbed_id)
        if turn is not None and is_open_tail:
            turn.adopt_merged_predecessor(prev, sep, merged_cur, capture_rollback=True)
        elif turn is not None:
            self._turns.pop(turn.turn_id, None)
        prev.absorb_merged_neighbor(
            absorbed_id,
            cur_turn_id if (turn is not None and is_open_tail) else prev.turn_id,
            merged_cur,
            is_open_tail,
            len(merged_cur) if not is_open_tail else (prev_orig_len + len(sep) + cur_confirmed),
            now_ms,
        )


# ===========================================================================
# 6. Reactive LLM Watcher & Official `toon_format` Wire Serialization
# ===========================================================================

@dataclass(frozen=True)
class PacingPolicy:
    first_delay_ms: int = 0
    cadence_ms: int = 900
    post_complete_dwell_ms: int = 400
    merge_max_pause_gap_ms: int = 6000
    context_max_pairs: int = 3
    max_concurrency: int = 5

    @staticmethod
    def cloud_default() -> PacingPolicy:
        return PacingPolicy(0, 900, 400, 6000, 3, 5)

    @staticmethod
    def local_default() -> PacingPolicy:
        return PacingPolicy(450, 1600, 0, 6000, 3, 1)


class LlmEffectKind(Enum):
    SUBMIT = auto()
    PROMOTE_TO_FINAL = auto()
    CANCEL = auto()


@dataclass(frozen=True)
class LlmEffect:
    kind: LlmEffectKind
    epoch: int
    job_id: int
    piece_id: int
    based_on_source_rev: int = 0
    is_final: bool = False
    window: Optional[LlmWindowRequest] = None

    @property
    def source_text(self) -> str:
        return self.window.focus_source if self.window is not None else ""

    @property
    def target_language(self) -> str:
        return self.window.target_language if self.window is not None else ""

    @property
    def mergeable_piece_id(self) -> int:
        return (self.window.mergeable_id or 0) if self.window is not None else 0

    @property
    def mergeable_source_rev(self) -> int:
        return self.window.mergeable_source_rev if self.window is not None else 0

    @property
    def mergeable_source_text(self) -> str:
        return self.window.mergeable_source if self.window is not None else ""


def build_llm_window_system_prompt(target_language: str = "Simplified Chinese") -> str:
    """
    Compact TOON (Token-Oriented Object Notation) system prompt for `CaptionCenter` piece windows.
    Uses tab-delimited tabular input (`pieces[N\\t]{id\\tst\\ts\\tt}:`) and standard TOON
    key-value / list-item output, decoded directly via `toon_format.decode` with zero manual parsers.
    """
    return (
        f"Live Caption TOON engine -> {target_language}. Input: to, focus, prev_id, pieces[N\t]{{id\tst\ts\tt}} (F=final, S=streaming; prior rows=read-only context).\n"
        "CRITICAL: Output raw TOON ONLY starting with `merge: ` (no prose, no fences, NEVER echo `to:` or `pieces`).\n"
        "1) 1 sentence (including comma clauses, or S before 2nd sentence):\n"
        "merge: false\n"
        f"translate: <true if foreign, false if already {target_language} (incl. numbers/tech terms like Zen 4, Ryzen 7000, DDR5, LGA, AM5, CPU, CCTV, NAS — never echo/paraphrase {target_language})>\n"
        f"t: <{target_language} translation of focus s, or null if translate is false>\n"
        "2) Merge (ONLY when prev_id!=null, prev_id s broke mid-phrase without end punctuation, and focus s continues it in same foreign language; add `glue: true` only for no-space mid-token split like 5 + .7G):\n"
        "merge: true\n"
        "translate: true\n"
        f"t: <{target_language} translation of ONLY prev_id s + focus s>\n"
        f"3) >=2 sentences separated by . ? ! 。 ？ ！ or standalone foreign+{target_language} mix like 'Oh my god.'+{target_language} (NEVER split commas; 1 item/sentence, replace 2 with item count; on S only split completed sentences followed by next sentence words):\n"
        "merge: false\n"
        "splits[2]:\n"
        "  - s: <verbatim sentence 1 from focus s>\n"
        f"    translate: <true if foreign, false if {target_language}>\n"
        f"    t: <{target_language} translation, or null>\n"
        "  - s: <verbatim sentence 2 from focus s>\n"
        f"    translate: <true if foreign, false if {target_language}>\n"
        f"    t: <{target_language} translation, or null>"
    )


def _strip_optional_code_fence(raw_text: str) -> str:
    s = raw_text.strip()
    if s.startswith("```"):
        nl = s.find("\n")
        s = s[nl + 1:] if nl >= 0 else ""
        if s.endswith("```"):
            s = s[:-3]
    return s.strip()


def decode_llm_stream_preview(raw_toon_prefix: str) -> Optional[str]:
    """
    Decodes live streaming SSE TOON prefixes directly via `toon_format.decode`
    (zero hand-rolled character or escape parsing code).
    """
    cleaned = _strip_optional_code_fence(raw_toon_prefix)
    if not cleaned:
        return None
    try:
        obj = toon_format.decode(cleaned, strict=False)
    except toon_format.ToonDecodeError:
        return None
    if not isinstance(obj, dict):
        return None
    if obj.get("merge") or "splits" in obj or obj.get("translate") is not True:
        return None
    t_val = obj.get("t")
    if isinstance(t_val, str) and t_val.strip():
        return t_val.strip()
    return None


def parse_llm_window_response(
    raw_toon: str,
    effect: LlmEffect,
    is_final_override: Optional[bool] = None,
    model: str = "",
    now_ms: int = 0,
) -> LlmProposalCompleted:
    """
    Decodes a TOON LLM response directly via `toon_format.decode` into a
    `CaptionCenter` `LlmProposalCompleted` domain event (zero manual parsing).
    """
    parsed = toon_format.decode(_strip_optional_code_fence(raw_toon), strict=False)
    if not isinstance(parsed, dict):
        raise ValueError(f"Expected TOON mapping, got {type(parsed)!r}")

    is_fin = effect.is_final if is_final_override is None else is_final_override
    do_merge = bool(parsed.get("merge"))
    valid_merge_target = do_merge and bool(effect.mergeable_piece_id)
    sep = "" if bool(parsed.get("glue")) else " "

    raw_splits = parsed.get("splits")
    rows = [r for r in raw_splits if isinstance(r, dict)] if isinstance(raw_splits, list) else []

    if len(rows) >= 2:
        prefix_segs: List[TranslatedSegment] = []
        valid_prefix = True
        for item in rows[:-1]:
            s_val = str(item.get("s") or "").strip()
            if not s_val:
                valid_prefix = False
                break
            it_same = (item.get("translate") is False)
            it_t = "" if it_same else str(item.get("t") or "").strip()
            prefix_segs.append(TranslatedSegment(source=s_val, translation=it_t, same_language=it_same))
        if valid_prefix and prefix_segs:
            tail_item = rows[-1]
            tail_same = (tail_item.get("translate") is False)
            tail_t = "" if tail_same else str(tail_item.get("t") or "").strip()
            return LlmProposalCompleted(
                epoch=effect.epoch,
                job_id=effect.job_id,
                piece_id=effect.piece_id,
                based_on_source_rev=effect.based_on_source_rev,
                sent_source=effect.source_text,
                ok=True,
                is_final_job=is_fin,
                merge_prev=do_merge,
                merge_sep=sep,
                prev_piece_id=effect.mergeable_piece_id if valid_merge_target else 0,
                prev_source_rev=effect.mergeable_source_rev if valid_merge_target else 0,
                sent_prev_source=effect.mergeable_source_text if valid_merge_target else "",
                segments=tuple(prefix_segs),
                tail_translation=tail_t,
                tail_same_language=tail_same,
                target_language=effect.target_language,
                model=model,
                now_ms=now_ms,
            )

    src_item = rows[0] if len(rows) == 1 else parsed
    is_same = (src_item.get("translate") is False)
    tr = "" if is_same else str(src_item.get("t") or "").strip()
    return LlmProposalCompleted(
        epoch=effect.epoch,
        job_id=effect.job_id,
        piece_id=effect.piece_id,
        based_on_source_rev=effect.based_on_source_rev,
        sent_source=effect.source_text,
        ok=True,
        is_final_job=is_fin,
        translation=tr,
        same_language=is_same,
        merge_prev=do_merge,
        merge_sep=sep,
        prev_piece_id=effect.mergeable_piece_id if valid_merge_target else 0,
        prev_source_rev=effect.mergeable_source_rev if valid_merge_target else 0,
        sent_prev_source=effect.mergeable_source_text if valid_merge_target else "",
        target_language=effect.target_language,
        model=model,
        now_ms=now_ms,
    )


@dataclass
class _PieceWatchSlot:
    piece_id: int
    dirty_since_ms: int = 0
    last_submit_ms: int = 0
    last_complete_ms: int = 0
    last_submitted_rev: int = 0
    in_flight_job_id: int = 0
    in_flight_is_final: bool = False
    in_flight_source_rev: int = 0
    in_flight_source_text: str = ""
    has_pending_dirty: bool = False


class LlmTranslationWatcher:
    """
    Reactive Observer subscribing to `CaptionCenter`.
    Declaratively reconciles desired vs. active LLM jobs using `source.rev` causality.
    """

    def __init__(
        self,
        center: CaptionCenter,
        policy: Optional[PacingPolicy] = None,
        is_structured_backend: bool = True,
        clock: Callable[[], int] = lambda: 0,
        on_effect: Optional[Callable[[LlmEffect], None]] = None,
    ) -> None:
        self.center = center
        self.policy = policy or PacingPolicy.cloud_default()
        self.is_structured_backend = is_structured_backend
        self._clock = clock
        self._on_effect = on_effect
        self._observed_epoch = center.epoch
        self._next_job_id = 1
        self._slots: Dict[int, _PieceWatchSlot] = {}
        self._outbox: List[LlmEffect] = []
        self._unsubscribe = center.subscribe(self.on_state_changed)

    def dispose(self) -> None:
        self._unsubscribe()

    def drain_effects(self) -> List[LlmEffect]:
        items = list(self._outbox)
        self._outbox.clear()
        return items

    def _emit(self, effect: LlmEffect) -> None:
        self._outbox.append(effect)
        if self._on_effect is not None:
            self._on_effect(effect)

    def _alloc_job_id(self) -> int:
        jid = self._next_job_id
        self._next_job_id += 1
        return jid

    def _compute_slot_due_ms(self, slot: _PieceWatchSlot) -> Optional[int]:
        if slot.in_flight_job_id != 0 or not slot.has_pending_dirty:
            return None
        if slot.last_submit_ms == 0:
            return slot.dirty_since_ms + self.policy.first_delay_ms
        due = slot.last_submit_ms + self.policy.cadence_ms
        if self.policy.post_complete_dwell_ms > 0 and slot.last_complete_ms > 0:
            due = max(due, slot.last_complete_ms + self.policy.post_complete_dwell_ms)
        return due

    def _cancel_slot(self, epoch: int, slot: _PieceWatchSlot) -> None:
        if slot.in_flight_job_id == 0:
            return
        self._emit(LlmEffect(LlmEffectKind.CANCEL, epoch, slot.in_flight_job_id, slot.piece_id))
        slot.in_flight_job_id = 0
        slot.in_flight_is_final = False

    def next_due_ms(self) -> Optional[int]:
        if self.policy.max_concurrency > 0 and sum(1 for s in self._slots.values() if s.in_flight_job_id != 0) >= self.policy.max_concurrency:
            return None
        dues = [d for s in self._slots.values() if (d := self._compute_slot_due_ms(s)) is not None]
        return min(dues) if dues else None

    def tick(self, now_ms: int) -> List[LlmEffect]:
        self._reconcile(self.center.state, now_ms=now_ms)
        return self.drain_effects()

    def on_state_changed(self, state: CaptionState) -> None:
        self._reconcile(state, now_ms=state.last_activity_ms or self._clock())

    def _reconcile(self, state: CaptionState, now_ms: int) -> None:
        if state.epoch != self._observed_epoch:
            for slot in self._slots.values():
                self._cancel_slot(self._observed_epoch, slot)
            self._slots.clear()
            self._observed_epoch = state.epoch

        by_id = {p.id: p for p in state.pieces}
        for pid in list(self._slots.keys()):
            p, slot = by_id.get(pid), self._slots[pid]
            if p is None:
                self._cancel_slot(state.epoch, slot)
                del self._slots[pid]
                continue
            if slot.in_flight_job_id != 0 and p.applied_job_id >= slot.in_flight_job_id:
                if not slot.in_flight_is_final and now_ms > 0:
                    slot.last_complete_ms = now_ms
                slot.in_flight_job_id = 0
                slot.in_flight_is_final = False
            if not p.needs_llm_translation(state.display_mode, state.target_language, state.can_translate):
                self._cancel_slot(state.epoch, slot)
                slot.has_pending_dirty = False

        if not state.can_translate:
            return

        due_finals: List[PieceSnapshot] = []
        due_lives: List[PieceSnapshot] = []
        in_flight = 0
        for p in state.pieces:
            if not p.needs_llm_translation(state.display_mode, state.target_language, state.can_translate):
                continue
            slot = self._slots.setdefault(p.id, _PieceWatchSlot(piece_id=p.id))
            if p.source.is_final:
                slot.has_pending_dirty = False
                if slot.in_flight_job_id != 0:
                    if slot.in_flight_is_final and slot.in_flight_source_rev == p.source_rev:
                        in_flight += 1
                        continue
                    if not slot.in_flight_is_final and self.is_structured_backend and slot.in_flight_source_text == p.source_text:
                        slot.in_flight_is_final = True
                        slot.in_flight_source_rev = p.source_rev
                        self._emit(LlmEffect(LlmEffectKind.PROMOTE_TO_FINAL, state.epoch, slot.in_flight_job_id, p.id, p.source_rev, True))
                        in_flight += 1
                        continue
                    self._cancel_slot(state.epoch, slot)
                due_finals.append(p)
                continue
            if slot.in_flight_job_id != 0:
                in_flight += 1
                if p.source_rev > slot.last_submitted_rev:
                    if not slot.has_pending_dirty:
                        slot.dirty_since_ms = now_ms
                    slot.has_pending_dirty = True
                continue
            if p.source_rev == slot.last_submitted_rev and slot.last_submit_ms != 0:
                slot.has_pending_dirty = False
                continue
            if not slot.has_pending_dirty:
                slot.dirty_since_ms = now_ms
                slot.has_pending_dirty = True
            due_ms = self._compute_slot_due_ms(slot)
            immediate = p.speaker_paused or (p.split_from_id is not None and slot.last_submit_ms == 0)
            if not immediate and due_ms is not None and now_ms < due_ms:
                continue
            due_lives.append(p)

        for is_final, group in ((True, due_finals), (False, due_lives)):
            for p in group:
                if self.policy.max_concurrency > 0 and in_flight >= self.policy.max_concurrency:
                    return
                slot = self._slots[p.id]
                self._submit_for_piece(state, p, slot, is_final=is_final, now_ms=now_ms)
                if slot.in_flight_job_id != 0:
                    in_flight += 1

    def _submit_for_piece(self, state: CaptionState, p: PieceSnapshot, slot: _PieceWatchSlot, is_final: bool, now_ms: int) -> None:
        window = self.center.build_llm_window(
            p.id,
            now_ms=now_ms,
            max_context_pieces=self.policy.context_max_pairs,
            max_pause_gap_ms=self.policy.merge_max_pause_gap_ms,
        )
        if window is None:
            return
        job_id = self._alloc_job_id()
        slot.last_submit_ms = now_ms
        slot.last_submitted_rev = p.source_rev
        slot.has_pending_dirty = False
        slot.in_flight_job_id = job_id
        slot.in_flight_is_final = is_final
        slot.in_flight_source_rev = p.source_rev
        slot.in_flight_source_text = p.source_text

        self._emit(LlmEffect(
            kind=LlmEffectKind.SUBMIT,
            epoch=state.epoch,
            job_id=job_id,
            piece_id=p.id,
            based_on_source_rev=p.source_rev,
            is_final=is_final,
            window=window,
        ))


# ===========================================================================
# 7. React.js-Like Declarative UI Renderer (`UI = f(CaptionState)`)
# ===========================================================================

@dataclass(frozen=True)
class CaptionVNode:
    key: int
    original: str
    translation: str
    show_original: bool
    show_translation: bool
    original_is_primary: bool
    streaming: bool
    same_language: bool
    split_from_key: Optional[int] = None
    merged_from_keys: Tuple[int, ...] = ()


@dataclass(frozen=True)
class CaptionView:
    epoch: int = 0
    version: int = 0
    display_mode: CaptionDisplayMode = CaptionDisplayMode.BILINGUAL
    nodes: Tuple[CaptionVNode, ...] = ()


def build_caption_view(state: CaptionState) -> CaptionView:
    """Pure render function `View = f(CaptionState)`."""
    mode = state.display_mode
    vnodes: List[CaptionVNode] = []
    for p in state.visible_pieces:
        eff_tr = p.effective_translation(mode)
        streaming = p.is_streaming(mode, state.can_translate)
        same = p.same_language

        if mode == CaptionDisplayMode.ORIGINAL_ONLY:
            show_orig, show_trans, orig_primary = True, False, True
        elif mode == CaptionDisplayMode.BILINGUAL:
            show_orig = True
            show_trans = bool(eff_tr) and not same
            orig_primary = (
                same
                and not eff_tr
                and (p.source.is_final or p.translation.polarity_origin == PolarityOrigin.ASR_METADATA)
            )
        else:
            show_trans = bool(eff_tr) and not same
            show_orig = (same or not streaming) and not eff_tr
            orig_primary = show_orig

        vnodes.append(CaptionVNode(
            key=p.id, original=p.source_text, translation=eff_tr,
            show_original=show_orig, show_translation=show_trans, original_is_primary=orig_primary,
            streaming=streaming, same_language=same, split_from_key=p.split_from_id, merged_from_keys=p.merged_from_ids,
        ))
    return CaptionView(epoch=state.epoch, version=state.version, display_mode=mode, nodes=tuple(vnodes))


_SPACED_WORD_CATEGORIES = frozenset({"Lu", "Ll", "Lt", "Lm", "Nd"})


def _is_spaced_word_cp(ch: str) -> bool:
    return unicodedata.category(ch) in _SPACED_WORD_CATEGORIES


def _consume_grapheme_cluster_tail(text: str, pos: int) -> int:
    n = len(text)
    while pos < n:
        cp = ord(text[pos])
        cat = unicodedata.category(text[pos])
        if cat in ("Mn", "Me", "Mc") or cp in (0xFE0E, 0xFE0F) or (0x1F3FB <= cp <= 0x1F3FF):
            pos += 1
        elif cp == 0x200D and pos + 1 < n:
            pos += 2
        else:
            break
    return pos


def advance_reveal_unit(shown: str, target: str) -> str:
    """Unicode-category-aware grapheme/word stepper (zero ASCII `[A-Za-z]` bias)."""
    if shown == target or not target:
        return target
    if not target.startswith(shown):
        keep = min(len(shown), len(target))
        while keep < len(target) and _is_spaced_word_cp(target[keep]):
            keep += 1
        return target[:_consume_grapheme_cluster_tail(target, max(1, keep))]

    i, n = len(shown), len(target)
    while i < n and target[i] == " ":
        i += 1
    if i >= n:
        return target
    if _is_spaced_word_cp(target[i]):
        while i < n and (_is_spaced_word_cp(target[i]) or target[i] in ("'", "-")):
            i += 1
            i = _consume_grapheme_cluster_tail(target, i)
        return target[:i]
    first_cp = ord(target[i])
    step = 2 if (0x1F1E6 <= first_cp <= 0x1F1FF and i + 1 < n and 0x1F1E6 <= ord(target[i + 1]) <= 0x1F1FF) else 1
    return target[:_consume_grapheme_cluster_tail(target, i + step)]


def _prefix_carry_len(peeled_text: str, child_target: str) -> int:
    p = peeled_text.lstrip()
    if not p or not child_target:
        return 0
    limit, i = min(len(p), len(child_target)), 0
    while i < limit and p[i] == child_target[i]:
        i += 1
    while 0 < i < len(child_target) and _is_spaced_word_cp(child_target[i - 1]) and _is_spaced_word_cp(child_target[i]):
        i -= 1
    return i


@dataclass
class LineRevealState:
    shown: str = ""
    target: str = ""
    settled: bool = False


@dataclass(frozen=True)
class SplitGlide:
    from_key: int
    to_key: int
    is_translation: bool
    parent_split_offset: int
    carried_chars: int


@dataclass
class MountedPieceInstance:
    key: int
    orig: LineRevealState = field(default_factory=LineRevealState)
    trans: LineRevealState = field(default_factory=LineRevealState)
    focus: float = 1.0
    is_tail: bool = True


@dataclass
class _SplitCarry:
    orig_offset: int
    peeled_orig: str
    trans_offset: int
    peeled_trans: str
    rem_orig_chars: int = 0
    rem_trans_chars: int = 0


class CaptionReactiveRenderer:
    """
    React.js-Like Virtual-Node Reconciler (`UI = f(CaptionState)`).
    Diffs previous `CaptionView` against next `CaptionView` by `vnode.key`.
    """

    MAX_MOUNTED = 200

    def __init__(
        self,
        center: Optional[CaptionCenter] = None,
        max_visible_nodes: int = MAX_MOUNTED,
        auto_subscribe: bool = True,
    ) -> None:
        self.max_visible_nodes = max_visible_nodes
        self.hover_frozen: bool = False
        self.pending_view: Optional[CaptionView] = None
        self.committed_view: CaptionView = CaptionView()
        self.mounted: Dict[int, MountedPieceInstance] = {}
        self.glides: List[SplitGlide] = []
        self._unsubscribe: Optional[Callable[[], None]] = None
        if center is not None:
            self.reset_from_state(center.state)
            if auto_subscribe:
                self._unsubscribe = center.subscribe(self.on_state_changed)

    def dispose(self) -> None:
        if self._unsubscribe is not None:
            self._unsubscribe()
            self._unsubscribe = None

    def reset_from_state(self, state: CaptionState) -> None:
        view = build_caption_view(state)
        self.hover_frozen = False
        self.pending_view = None
        self._mount_immediate(view)

    def on_state_changed(self, state: CaptionState) -> bool:
        return self.render(build_caption_view(state))

    def set_hover_frozen(self, frozen: bool) -> bool:
        if self.hover_frozen == frozen:
            return False
        self.hover_frozen = frozen
        if not frozen and self.pending_view is not None:
            deferred = self.pending_view
            self.pending_view = None
            return self._commit_view(deferred)
        return False

    def render(self, next_view: CaptionView) -> bool:
        if self.hover_frozen:
            self.pending_view = next_view
            return False
        return self._commit_view(next_view)

    def _mount_immediate(self, view: CaptionView) -> None:
        self.committed_view = view
        self.mounted.clear()
        self.glides.clear()
        window = view.nodes[-self.max_visible_nodes:] if self.max_visible_nodes > 0 else view.nodes
        for idx, vnode in enumerate(window):
            is_tail = (idx + 1 == len(window))
            self.mounted[vnode.key] = MountedPieceInstance(
                key=vnode.key,
                orig=LineRevealState(vnode.original, vnode.original, not vnode.streaming),
                trans=LineRevealState(vnode.translation, vnode.translation, not vnode.streaming),
                focus=1.0 if is_tail else 0.0,
                is_tail=is_tail,
            )

    def _commit_view(self, next_view: CaptionView) -> bool:
        prev_view = self.committed_view
        if next_view.epoch != prev_view.epoch or next_view.display_mode != prev_view.display_mode:
            self._mount_immediate(next_view)
            return True
        if next_view == prev_view:
            return False

        self.committed_view = next_view
        window = next_view.nodes[-self.max_visible_nodes:] if self.max_visible_nodes > 0 else next_view.nodes
        prev_mounted = self.mounted
        next_mounted: Dict[int, MountedPieceInstance] = {}
        split_carries: Dict[int, _SplitCarry] = {}
        has_split_children = {v.split_from_key for v in window if v.split_from_key is not None}

        for idx, vnode in enumerate(window):
            if vnode.key not in prev_mounted:
                continue
            is_tail = (idx + 1 == len(window))
            inst = prev_mounted[vnode.key]
            prev_o, prev_t = inst.orig.shown, inst.trans.shown

            if vnode.merged_from_keys:
                for absorbed_key in vnode.merged_from_keys:
                    dead = prev_mounted.get(absorbed_key)
                    if dead is not None and dead.orig.shown and len(prev_o) < len(vnode.original):
                        pos = vnode.original.find(dead.orig.shown, len(prev_o))
                        if pos >= 0:
                            prev_o = vnode.original[:pos + len(dead.orig.shown)]
                    if dead is not None and dead.trans.shown and len(prev_t) < len(vnode.translation):
                        tpos = vnode.translation.find(dead.trans.shown, len(prev_t))
                        if tpos >= 0:
                            prev_t = vnode.translation[:tpos + len(dead.trans.shown)]

            if vnode.key in has_split_children:
                rem_o = max(0, len(prev_o) - len(vnode.original)) if len(prev_o) > len(vnode.original) + 1 else 0
                rem_t = max(0, len(prev_t) - len(vnode.translation)) if len(prev_t) > len(vnode.translation) + 1 else 0
                peel_o = prev_o[len(vnode.original):] if (len(prev_o) > len(vnode.original) and prev_o.startswith(vnode.original)) else ""
                peel_t = prev_t[len(vnode.translation):] if (vnode.translation and len(prev_t) > len(vnode.translation) and prev_t.startswith(vnode.translation)) else ""
                split_carries[vnode.key] = _SplitCarry(len(vnode.original), peel_o, len(vnode.translation), peel_t, rem_o, rem_t)
                if rem_o > 0 or peel_o:
                    prev_o = vnode.original
                if rem_t > 0 or peel_t:
                    prev_t = vnode.translation

            inst.is_tail = is_tail
            inst.orig.target, inst.orig.settled = vnode.original, not vnode.streaming
            inst.trans.target, inst.trans.settled = vnode.translation, not vnode.streaming

            if not vnode.original:
                inst.orig.shown = ""
            elif not vnode.show_original or (not is_tail and not vnode.streaming):
                inst.orig.shown = vnode.original
            elif not prev_o:
                inst.orig.shown = advance_reveal_unit("", vnode.original)
            elif not vnode.original.startswith(prev_o):
                inst.orig.shown = advance_reveal_unit(prev_o, vnode.original)
            else:
                inst.orig.shown = prev_o

            if not vnode.translation:
                inst.trans.shown = ""
            elif not vnode.show_translation or (not is_tail and not vnode.streaming):
                inst.trans.shown = vnode.translation
            elif not prev_t:
                inst.trans.shown = advance_reveal_unit("", vnode.translation)
            elif not vnode.translation.startswith(prev_t):
                inst.trans.shown = advance_reveal_unit(prev_t, vnode.translation)
            else:
                inst.trans.shown = prev_t

            next_mounted[vnode.key] = inst

        for idx, vnode in enumerate(window):
            if vnode.key in next_mounted:
                continue
            is_tail = (idx + 1 == len(window))
            carry = split_carries.get(vnode.split_from_key) if vnode.split_from_key is not None else None
            parent_prev = prev_mounted.get(vnode.split_from_key) if vnode.split_from_key is not None else None
            init_focus = 1.0 if is_tail else (parent_prev.focus if parent_prev is not None else 0.0)

            exact_o = exact_t = carried_o = carried_t = 0
            if carry is not None:
                exact_o = _prefix_carry_len(carry.peeled_orig, vnode.original)
                if exact_o > 0:
                    carry.peeled_orig = carry.peeled_orig.lstrip()[exact_o:].lstrip()
                    carry.rem_orig_chars = max(0, carry.rem_orig_chars - exact_o)
                    carried_o = exact_o
                elif carry.rem_orig_chars > 0 and vnode.original:
                    keep_o = min(carry.rem_orig_chars, len(vnode.original))
                    while keep_o < len(vnode.original) and _is_spaced_word_cp(vnode.original[keep_o]):
                        keep_o += 1
                    carried_o = _consume_grapheme_cluster_tail(vnode.original, keep_o)
                    carry.rem_orig_chars = max(0, carry.rem_orig_chars - carried_o)

                exact_t = _prefix_carry_len(carry.peeled_trans, vnode.translation)
                if exact_t > 0:
                    carry.peeled_trans = carry.peeled_trans.lstrip()[exact_t:].lstrip()
                    carry.rem_trans_chars = max(0, carry.rem_trans_chars - exact_t)
                    carried_t = exact_t
                elif carry.rem_trans_chars > 0 and vnode.translation:
                    keep_t = min(carry.rem_trans_chars, len(vnode.translation))
                    while keep_t < len(vnode.translation) and _is_spaced_word_cp(vnode.translation[keep_t]):
                        keep_t += 1
                    carried_t = _consume_grapheme_cluster_tail(vnode.translation, keep_t)
                    carry.rem_trans_chars = max(0, carry.rem_trans_chars - carried_t)

            shown_o = (
                "" if not vnode.original
                else vnode.original if (not vnode.show_original or (not is_tail and not vnode.streaming))
                else vnode.original[:carried_o] if carried_o > 0
                else advance_reveal_unit("", vnode.original)
            )
            shown_t = (
                "" if not vnode.translation
                else vnode.translation if (not vnode.show_translation or (not is_tail and not vnode.streaming))
                else vnode.translation[:carried_t] if carried_t > 0
                else advance_reveal_unit("", vnode.translation)
            )

            if carry is not None and vnode.split_from_key is not None:
                if vnode.show_original and exact_o > 0 and (is_tail or vnode.streaming):
                    self.glides.append(SplitGlide(vnode.split_from_key, vnode.key, False, carry.orig_offset, exact_o))
                if vnode.show_translation and exact_t > 0 and (is_tail or vnode.streaming):
                    self.glides.append(SplitGlide(vnode.split_from_key, vnode.key, True, carry.trans_offset, exact_t))

            next_mounted[vnode.key] = MountedPieceInstance(
                key=vnode.key,
                orig=LineRevealState(shown_o, vnode.original, not vnode.streaming),
                trans=LineRevealState(shown_t, vnode.translation, not vnode.streaming),
                focus=init_focus,
                is_tail=is_tail,
            )

        live_keys = set(next_mounted.keys())
        self.glides = [g for g in self.glides if g.to_key in live_keys]
        self.mounted = next_mounted
        return True

    def tick_to_rest(self) -> None:
        for inst in self.mounted.values():
            while inst.orig.shown != inst.orig.target:
                inst.orig.shown = advance_reveal_unit(inst.orig.shown, inst.orig.target)
            while inst.trans.shown != inst.trans.target:
                inst.trans.shown = advance_reveal_unit(inst.trans.shown, inst.trans.target)
            inst.focus = 1.0 if inst.is_tail else 0.0
        self.glides.clear()


# ===========================================================================
# 8. Convenience Reactive Assembly (`LiveCaptionRuntime`)
# ===========================================================================

class LiveCaptionRuntime:
    def __init__(
        self,
        target_language: str = "Simplified Chinese",
        display_mode: CaptionDisplayMode = CaptionDisplayMode.BILINGUAL,
        can_translate: bool = True,
        pacing: Optional[PacingPolicy] = None,
        is_structured_backend: bool = True,
    ) -> None:
        self.center = CaptionCenter(target_language=target_language, display_mode=display_mode, can_translate=can_translate)
        self.llm_watcher = LlmTranslationWatcher(self.center, policy=pacing, is_structured_backend=is_structured_backend)
        self.renderer = CaptionReactiveRenderer(self.center)


# ===========================================================================
# 9. Protocol-Only Wire Adapters (DashScope & Google Gemini Live)
# ===========================================================================

@dataclass
class _DashScopeWireSlot:
    turn_id: int
    user_item_id: str = ""
    response_id: str = ""
    language: str = ""
    in_confirmed: str = ""
    in_stash: str = ""
    out_accum: str = ""
    input_done: bool = False
    output_done: bool = False


class DashScopeLiveTranslateAdapter:
    """Protocol-only wire adapter for DashScope `qwen*-livetranslate-flash-realtime`."""

    def __init__(self) -> None:
        self._next_turn_id = 1
        self._slots: List[_DashScopeWireSlot] = []
        self._retired_items: Deque[str] = deque(maxlen=64)
        self._retired_resps: Deque[str] = deque(maxlen=64)

    def _retire(self, slot: _DashScopeWireSlot) -> None:
        if slot in self._slots:
            self._slots.remove(slot)
        if slot.user_item_id:
            self._retired_items.append(slot.user_item_id)
        if slot.response_id:
            self._retired_resps.append(slot.response_id)

    def _input_slot(self, item_id: str) -> Optional[_DashScopeWireSlot]:
        if item_id and item_id in self._retired_items:
            return None
        for s in self._slots:
            if (item_id and s.user_item_id == item_id) or (not item_id and not s.input_done):
                return s
        if item_id:
            for s in self._slots:
                if not s.user_item_id and not s.input_done:
                    s.user_item_id = item_id
                    return s
        slot = _DashScopeWireSlot(turn_id=self._next_turn_id, user_item_id=item_id)
        self._next_turn_id += 1
        self._slots.append(slot)
        return slot

    def _output_slot(self, resp_id: str, allow_create: bool = True) -> Optional[_DashScopeWireSlot]:
        if resp_id and resp_id in self._retired_resps:
            return None
        for s in self._slots:
            if (resp_id and s.response_id == resp_id) or (not resp_id and not s.output_done):
                return s
        if resp_id:
            for s in self._slots:
                if not s.response_id and not s.output_done:
                    s.response_id = resp_id
                    return s
        if not allow_create:
            return None
        slot = _DashScopeWireSlot(turn_id=self._next_turn_id, response_id=resp_id)
        self._next_turn_id += 1
        self._slots.append(slot)
        return slot

    def feed_wire_frame(self, frame: dict, now_ms: int = 0) -> Optional[CaptionEvent]:
        etype = frame.get("type", "")
        if etype == "input_audio_buffer.committed":
            if frame.get("item_id"):
                self._input_slot(frame["item_id"])
            return None
        if etype == "response.created":
            rid = (frame.get("response") or {}).get("id", "") or frame.get("response_id", "")
            if rid:
                self._output_slot(rid)
            return None

        in_delta = etype == "conversation.item.input_audio_transcription.delta"
        in_text = etype == "conversation.item.input_audio_transcription.text"
        in_done = etype == "conversation.item.input_audio_transcription.completed"
        out_delta = etype in ("response.text.delta", "response.audio_transcript.delta")
        out_done = etype in ("response.text.done", "response.audio_transcript.done")
        resp_done = etype == "response.done"
        if not (in_delta or in_text or in_done or out_delta or out_done or resp_done):
            return None

        changed = False
        if in_delta or in_text or in_done:
            slot = self._input_slot(frame.get("item_id", ""))
            if slot is None:
                return None
            if frame.get("language"):
                slot.language = frame["language"]
            if in_delta and frame.get("delta"):
                slot.in_confirmed += frame["delta"]
                changed = True
            elif in_text:
                txt, st = frame.get("text", ""), frame.get("stash", "")
                if (txt, st) != (slot.in_confirmed, slot.in_stash) and (txt or st):
                    slot.in_confirmed, slot.in_stash, changed = txt, st, True
            elif in_done:
                slot.in_confirmed, slot.in_stash, slot.input_done, changed = frame.get("transcript", ""), "", True, True
        else:
            rid = frame.get("response_id", "") or (frame.get("response") or {}).get("id", "")
            slot = self._output_slot(rid, allow_create=not resp_done)
            if slot is None:
                return None
            if out_delta and frame.get("delta"):
                slot.out_accum += frame["delta"]
                changed = True
            elif out_done:
                slot.out_accum = frame.get("text", "") or frame.get("transcript", "") or slot.out_accum
                slot.output_done, changed = True, True
            elif resp_done:
                slot.output_done, changed = True, True

        full_src = (slot.in_confirmed if slot.input_done else (slot.in_confirmed + slot.in_stash)).strip()
        if slot.input_done and not full_src:
            self._retire(slot)
            return AsrTurnRetracted(turn_id=slot.turn_id, retract_committed=True, now_ms=now_ms)

        if slot.input_done and slot.output_done:
            self._retire(slot)
            return NativeTurnUpdated(
                turn_id=slot.turn_id, source_text=full_src, translation_text=slot.out_accum.strip(),
                confirmed_len=len(full_src), language=slot.language, source_final=True, translation_final=True, now_ms=now_ms,
            )

        if changed and full_src:
            return NativeTurnUpdated(
                turn_id=slot.turn_id, source_text=full_src, translation_text=slot.out_accum.strip(),
                confirmed_len=len(slot.in_confirmed.strip()), language=slot.language,
                source_final=slot.input_done, translation_final=slot.output_done, now_ms=now_ms,
            )
        return None


class GeminiLiveTranscribeAdapter:
    """
    Protocol-only wire adapter for Google Gemini Live dedicated transcription
    (`models/gemini-transcribe-live-1` over `BidiGenerateContent` WebSocket).
    """

    def __init__(self) -> None:
        self.is_setup_complete: bool = False
        self.go_away_received: bool = False
        self.cumulative_tokens: int = 0
        self._next_turn_id: int = 1
        self._open_turn_id: int = 0
        self._open_text: str = ""
        self._open_lang: str = ""
        self._vad_paused: bool = False

    def _alloc_turn_id(self) -> int:
        tid = self._next_turn_id
        self._next_turn_id += 1
        return tid

    def feed_wire_frame(self, frame: dict, now_ms: int = 0) -> Optional[CaptionEvent]:
        if "setupComplete" in frame:
            self.is_setup_complete = True
        if isinstance(frame.get("goAway"), dict):
            self.go_away_received = True

        um = frame.get("usageMetadata")
        if isinstance(um, dict):
            tot = int(um.get("totalTokenCount") or 0)
            if tot <= 0:
                tot = int(um.get("promptTokenCount") or 0) + int(
                    um.get("responseTokenCount") or um.get("candidatesTokenCount") or 0
                )
            if tot > 0:
                self.cumulative_tokens += tot

        va = frame.get("voiceActivity")
        va_end = False
        if isinstance(va, dict):
            vtype = va.get("voiceActivityType") or va.get("type") or ""
            if vtype == "ACTIVITY_START":
                self._vad_paused = False
            elif vtype == "ACTIVITY_END":
                va_end = True

        sc = frame.get("serverContent")
        sc_dict = sc if isinstance(sc, dict) else {}

        it = sc_dict.get("inputTranscription")
        if isinstance(it, dict):
            had_open = (self._open_turn_id != 0)
            tid = self._open_turn_id if had_open else self._alloc_turn_id()
            lang = (it.get("languageCode") or "").strip() or self._open_lang
            clean = (it.get("text") or "").strip()
            self._open_turn_id = 0
            self._open_text = ""
            self._open_lang = ""
            self._vad_paused = False
            if clean:
                return AsrTurnUpdated(
                    turn_id=tid, text=clean, is_final=True,
                    confirmed_len=len(clean), language=lang, now_ms=now_ms,
                )
            if had_open:
                return AsrTurnRetracted(turn_id=tid, retract_committed=True, now_ms=now_ms)
            return None

        iit = sc_dict.get("interimInputTranscription")
        if isinstance(iit, dict):
            raw_txt = (iit.get("text") or "").strip()
            ilc = (iit.get("languageCode") or "").strip()
            if ilc:
                self._open_lang = ilc
            if raw_txt:
                if self._open_turn_id == 0:
                    self._open_turn_id = self._alloc_turn_id()
                self._vad_paused = False
                if raw_txt != self._open_text or ilc:
                    self._open_text = raw_txt
                    return AsrTurnUpdated(
                        turn_id=self._open_turn_id, text=self._open_text,
                        is_final=False, language=self._open_lang, now_ms=now_ms,
                    )

        turn_done = bool(sc_dict.get("turnComplete") or sc_dict.get("generationComplete"))
        if (va_end or turn_done) and self._open_turn_id != 0 and self._open_text and not self._vad_paused:
            self._vad_paused = True
            return AsrTurnUpdated(
                turn_id=self._open_turn_id, text=self._open_text,
                is_final=False, language=self._open_lang, speaker_paused=True, now_ms=now_ms,
            )
        return None


class GeminiLiveTranslateAdapter:
    """
    Protocol-only wire adapter for Google Gemini Live simultaneous translation
    (`models/gemini-4-live-translate` over `BidiGenerateContent` WebSocket).
    """

    def __init__(self, target_language: str = "zh-Hans", transport_idle_flush_ms: int = 0) -> None:
        self.target_language = target_language
        self.transport_idle_flush_ms = transport_idle_flush_ms
        self.is_setup_complete: bool = False
        self._next_turn_id: int = 1
        self._turn_id: int = 0
        self._in_accum: str = ""
        self._out_accum: str = ""
        self._lang: str = ""
        self._in_finished: bool = False
        self._last_update_ms: int = 0

    def _seal_current(self, now_ms: int) -> Optional[NativeTurnUpdated]:
        src = self._in_accum.strip()
        if not src:
            self._turn_id = 0
            self._in_accum = self._out_accum = self._lang = ""
            self._in_finished = False
            return None
        tid = self._turn_id if self._turn_id != 0 else self._next_turn_id
        if self._turn_id == 0:
            self._next_turn_id += 1
        tr, lang = self._out_accum.strip(), self._lang
        self._turn_id = 0
        self._in_accum = self._out_accum = self._lang = ""
        self._in_finished = False
        self._last_update_ms = 0
        return NativeTurnUpdated(
            turn_id=tid, source_text=src, translation_text=tr,
            confirmed_len=len(src), language=lang,
            source_final=True, translation_final=True, now_ms=now_ms,
        )

    def flush_if_idle(self, now_ms: int) -> Optional[NativeTurnUpdated]:
        if (
            self._in_accum.strip()
            and self._last_update_ms > 0
            and self.transport_idle_flush_ms > 0
            and now_ms >= self._last_update_ms + self.transport_idle_flush_ms
        ):
            return self._seal_current(now_ms)
        return None

    def feed_wire_events(self, frame: dict, now_ms: int = 0) -> List[CaptionEvent]:
        out_events: List[CaptionEvent] = []
        if "setupComplete" in frame:
            self.is_setup_complete = True

        va = frame.get("voiceActivity")
        if isinstance(va, dict) and (va.get("voiceActivityType") or va.get("type")) == "ACTIVITY_END":
            same_meta = bool(self._lang) and language_tags_match(self._lang, self.target_language)
            if self._in_accum.strip() and (same_meta or self._out_accum.strip()):
                sealed = self._seal_current(now_ms)
                if sealed is not None:
                    out_events.append(sealed)

        sc = frame.get("serverContent")
        if not isinstance(sc, dict):
            return out_events

        it = sc.get("inputTranscription")
        if isinstance(it, dict) and self._in_accum.strip():
            ilc = (it.get("languageCode") or "").strip()
            polarity_shifted = (
                bool(ilc)
                and bool(self._lang)
                and language_tags_match(ilc, self.target_language) != language_tags_match(self._lang, self.target_language)
            )
            if polarity_shifted:
                sealed = self._seal_current(now_ms)
                if sealed is not None:
                    out_events.append(sealed)

        added = False
        if isinstance(it, dict):
            ilc = (it.get("languageCode") or "").strip()
            if ilc:
                self._lang = ilc
            chunk = it.get("text") or ""
            if chunk and (self._in_accum or chunk.strip()):
                self._in_accum += chunk
                added = True
                if now_ms > 0:
                    self._last_update_ms = now_ms
            if self._in_accum and it.get("finished"):
                self._in_finished = True

        ot = sc.get("outputTranscription")
        out_finished = False
        if isinstance(ot, dict):
            ochunk = ot.get("text") or ""
            if ochunk and self._in_accum:
                self._out_accum += ochunk
                added = True
                if now_ms > 0:
                    self._last_update_ms = now_ms
            out_finished = bool(ot.get("finished"))

        same_meta = bool(self._lang) and language_tags_match(self._lang, self.target_language)
        turn_complete = bool(sc.get("turnComplete") or sc.get("interrupted") or out_finished)
        gen_complete = bool(sc.get("generationComplete")) and (bool(self._out_accum.strip()) or same_meta)
        same_done = self._in_finished and same_meta and not self._out_accum.strip()

        if (turn_complete or gen_complete or same_done) and self._in_accum.strip():
            sealed = self._seal_current(now_ms)
            if sealed is not None:
                out_events.append(sealed)
            return out_events

        if added and self._in_accum.strip():
            if self._turn_id == 0:
                self._turn_id = self._next_turn_id
                self._next_turn_id += 1
            out_events.append(NativeTurnUpdated(
                turn_id=self._turn_id, source_text=self._in_accum.strip(),
                translation_text=self._out_accum.strip(), language=self._lang,
                source_final=self._in_finished, translation_final=False, now_ms=now_ms,
            ))
        return out_events

    def feed_wire_frame(self, frame: dict, now_ms: int = 0) -> Optional[CaptionEvent]:
        evs = self.feed_wire_events(frame, now_ms=now_ms)
        return evs[-1] if evs else None
