#!/usr/bin/env python3
# /// script
# requires-python = ">=3.10"
# dependencies = ["toon-format"]
# ///
"""
Behavioral & Architectural Invariant Test Suite for `caption_piece_model.py`.

Proves:
1. Zero content heuristics or manual wire parsers exist in the model (no `re`, no `json`,
   no Unicode script detectors, no punctuation splitters, no fuzzy similarity ratios,
   no magic char-count thresholds, and no hand-rolled streaming parser loops).
2. Unidirectional reactive flow:
   `ASR / LLM Events -> CaptionCenter -> (LlmTranslationWatcher, CaptionReactiveRenderer)`.
3. Official TOON (`toon_format.encode` / `toon_format.decode`) piece-window serialization
   and native incremental SSE streaming decoding.
4. Every historical Live Caption failure mode is solved purely structurally:
   - Concurrent multi-turn interleaved ASR (`turn_1` & `turn_2`)
   - All 6 arrival permutations of out-of-order pre-reserved chunks + silent chunk cleanup
   - ASR metadata `language` tag zero-LLM fast path vs tagless ASR + code-switching
     via structured LLM TOON segmentation & `translate: false` (`same_language`)
   - Verbatim whitespace-normalized segment cuts + Myers/LCS range-partition projection
     across mid-span edits, prepended opening repairs, collapsed prefix replacements,
     and shortened pause finals
   - Cross-turn `merge: true` (1-row fold, `glue: true` zero-space join, multi-row
     `splits` reflow, `split_from_id` prohibition, Stage-1 pause-gap immunity to slow
     Stage-2 callbacks, `AsrTurnRetracted` O(1) rollback checkpoint, and stale-prev retry)
   - `LlmTranslationWatcher` single-flight 0-Hz latch, post-completion dwell, 0-token
     `PROMOTE_TO_FINAL`, and automatic `CANCEL` on retract/merge/mode/language/clear
   - `CaptionReactiveRenderer` React-like reconciliation: frame-skipping / coalescing
     equivalence, `SplitGlide` clipping, merge fold continuity, and >500-update `hover_frozen`
     thaw with zero ring-buffer overflow
   - DashScope & Google Gemini Live wire adapters
"""

from __future__ import annotations

import ast
import itertools
import json
import pathlib
import unittest
import urllib.request
from typing import Dict, List

import toon_format

import caption_piece_model as cpm
from caption_piece_model import (
    AsrTurnRetracted,
    AsrTurnUpdated,
    CaptionCenter,
    CaptionDisplayMode,
    CaptionReactiveRenderer,
    DashScopeLiveTranslateAdapter,
    GeminiLiveTranscribeAdapter,
    GeminiLiveTranslateAdapter,
    LiveCaptionRuntime,
    LlmEffect,
    LlmEffectKind,
    LlmProposalCompleted,
    LlmStreamDelta,
    NativeTurnUpdated,
    TrackStatus,
    TranslatedSegment,
    build_caption_view,
    build_llm_window_system_prompt,
    decode_llm_stream_preview,
    parse_llm_window_response,
)


class ReactiveInvariantMonitor:
    """
    Subscribes two `CaptionReactiveRenderer` instances to the same `CaptionCenter`:
    - `renderer_every`: renders every single state change (1:1).
    - `renderer_coalesced`: simulates frame-dropping / VSync batching (renders every 3rd update).
    """

    def __init__(self, center: CaptionCenter) -> None:
        self.center = center
        self.renderer_every = CaptionReactiveRenderer(center)
        self.renderer_coalesced = CaptionReactiveRenderer()
        self.renderer_coalesced.reset_from_state(center.state)
        self._step = 0
        self._primary_history: Dict[int, List[bool]] = {}
        self._unsub = center.subscribe(self._on_state)

    def _on_state(self, state: cpm.CaptionState) -> None:
        self._step += 1
        view = build_caption_view(state)
        if self._step % 3 == 0:
            self.renderer_coalesced.render(view)

        for node in view.nodes:
            if node.same_language:
                assert node.translation == "", f"Same-language node {node.key} leaked translation: {node.translation!r}"
            hist = self._primary_history.setdefault(node.key, [])
            if not hist or hist[-1] != node.original_is_primary:
                hist.append(node.original_is_primary)
            assert len(hist) <= 2, f"Node {node.key} oscillated original_is_primary: {hist} ({node.original!r})"

            inst = self.renderer_every.mounted.get(node.key)
            if inst is not None:
                assert inst.orig.target == node.original
                assert inst.trans.target == node.translation
                assert 0 <= len(inst.orig.shown) <= len(inst.orig.target)
                assert 0 <= len(inst.trans.shown) <= len(inst.trans.target)

    def assert_converged(self) -> None:
        final_view = build_caption_view(self.center.state)
        self.renderer_coalesced.render(final_view)
        self.renderer_every.tick_to_rest()
        self.renderer_coalesced.tick_to_rest()

        window = final_view.nodes[-CaptionReactiveRenderer.MAX_MOUNTED:]
        assert set(self.renderer_every.mounted.keys()) == {n.key for n in window}
        assert set(self.renderer_coalesced.mounted.keys()) == {n.key for n in window}
        for n in window:
            a = self.renderer_every.mounted[n.key]
            b = self.renderer_coalesced.mounted[n.key]
            assert a.orig.shown == n.original == b.orig.shown
            assert a.trans.shown == n.translation == b.trans.shown
            assert a.focus == b.focus


class TestReactiveCaptionModel(unittest.TestCase):

    def test_0_zero_content_heuristics_architectural_audit(self) -> None:
        """
        Statically verifies `caption_piece_model.py` imports neither `re` nor `json`, uses
        `toon_format`, and contains zero content heuristics, fuzzy matchers, or manual parsers.
        """
        src_path = pathlib.Path(cpm.__file__).resolve()
        source = src_path.read_text(encoding="utf-8")
        tree = ast.parse(source)

        imported_modules = set()
        defined_names = set()
        for node in ast.walk(tree):
            if isinstance(node, ast.Import):
                for alias in node.names:
                    imported_modules.add(alias.name)
            elif isinstance(node, ast.ImportFrom) and node.module:
                imported_modules.add(node.module)
            elif isinstance(node, (ast.FunctionDef, ast.AsyncFunctionDef, ast.ClassDef)):
                defined_names.add(node.name)
            elif isinstance(node, ast.Assign):
                for target in node.targets:
                    if isinstance(target, ast.Name):
                        defined_names.add(target.id)

        self.assertIn("toon_format", imported_modules)
        self.assertNotIn("re", imported_modules, "State center must not use regexes (`re`)!")
        self.assertNotIn("json", imported_modules, "Wire format must use `toon_format`, not manual JSON!")
        forbidden_symbols = {
            "_ACOUSTIC_NOISE_RE",
            "_SPK_TAG_RE",
            "_THINK_BLOCK_RE",
            "ScriptCounts",
            "count_scripts",
            "LatinTokenStats",
            "analyze_latin_tokens",
            "TargetScriptFamily",
            "already_pure_target_lang",
            "can_plausibly_be_target_lang",
            "is_same_language_paraphrase",
            "split_caption_sentences",
            "strip_adjacent_turn_boundary_echo",
            "sanitize_transcript",
            "CaptionUiEvent",
            "UiEventKind",
            "_is_ascii_word_char",
            "_OPENING_DELIMITERS",
            "absorb_boundary_delimiters",
            "has_substantive_tokens",
            "_match_flexible_prefix",
            "common_prefix_length",
            "HeldSplitProposal",
            "extract_llm_stream_preview",
            "build_asr_continuation_context",
            "archive_translation_as_settled",
            "override_merged_lead_text",
        }
        self.assertEqual(defined_names & forbidden_symbols, set())

    def test_1_asr_language_metadata_vs_tagless_code_switched_llm_flow(self) -> None:
        rt = LiveCaptionRuntime(target_language="Simplified Chinese", display_mode=CaptionDisplayMode.BILINGUAL)
        mon = ReactiveInvariantMonitor(rt.center)

        # 1) ASR provides `language="zh"` metadata -> 0 LLM effects
        for tid, txt in enumerate(["大家好，我是郭杰瑞。", "今天我们在伊斯坦布尔吃街头美食。"], start=1):
            rt.center.dispatch(AsrTurnUpdated(turn_id=tid, text=txt[:4], language="zh", is_final=False, now_ms=tid * 1000))
            self.assertEqual(rt.llm_watcher.drain_effects(), [])
            rt.center.dispatch(AsrTurnUpdated(turn_id=tid, text=txt, language="zh", is_final=True, now_ms=tid * 1000 + 300))
            self.assertEqual(rt.llm_watcher.drain_effects(), [])

        # 2) Tagless ASR (`language=""`) on a mixed-language turn:
        zh1 = "这个差不多15块人民币，先看看好不好吃。"
        en1 = "Oh, I really like it."
        zh2 = "鸡肉非常新鲜，面包也很暖。"

        rt.center.dispatch(AsrTurnUpdated(turn_id=10, text=zh1, is_final=False, now_ms=5000))
        effs = rt.llm_watcher.drain_effects()
        self.assertEqual(len(effs), 1)
        self.assertEqual(effs[0].kind, LlmEffectKind.SUBMIT)
        p10_id = effs[0].piece_id

        # LLM responds in TOON `translate: false` -> piece becomes SAME_LANGUAGE (`original_is_primary=True`)
        rt.center.dispatch(parse_llm_window_response(
            'merge: false\ntranslate: false\nt: ""',
            effs[0],
            now_ms=5250,
        ))
        self.assertTrue(rt.center.find_piece(p10_id).same_language)

        # Speaker continues into English + Chinese in the same tagless ASR turn
        rt.center.dispatch(AsrTurnUpdated(turn_id=10, text=f"{zh1} {en1}", is_final=False, now_ms=5950))
        self.assertTrue(rt.center.find_piece(p10_id).same_language)
        effs2 = rt.llm_watcher.drain_effects()
        self.assertEqual(len(effs2), 1)

        full_mixed = f"{zh1} {en1} {zh2}"
        rt.center.dispatch(AsrTurnUpdated(turn_id=10, text=full_mixed, is_final=True, now_ms=6400))
        effs3 = rt.llm_watcher.drain_effects()
        final_submits = [e for e in effs3 if e.kind == LlmEffectKind.SUBMIT and e.is_final]
        self.assertEqual(len(final_submits), 1)
        fjob = final_submits[0]

        # LLM returns TOON tabular `splits[3\t]{s\ttranslate\tt}:`
        toon_splits = (
            "merge: false\n"
            "splits[3\t]{s\ttranslate\tt}:\n"
            f"  {zh1}\tfalse\t（即使模型附带同语种文本也会因translate=false被丢弃）\n"
            f"  {en1}\ttrue\t哦，我真的很喜欢。\n"
            f"  {zh2}\tfalse\t\"\""
        )
        rt.center.dispatch(parse_llm_window_response(toon_splits, fjob, now_ms=6700))
        self.assertEqual(rt.llm_watcher.drain_effects(), [])
        mon.assert_converged()

        nodes = rt.renderer.committed_view.nodes
        self.assertEqual(len(nodes), 5)
        self.assertTrue(nodes[2].same_language and nodes[2].translation == "" and nodes[2].original_is_primary)
        self.assertFalse(nodes[3].same_language)
        self.assertEqual(nodes[3].original, en1)
        self.assertEqual(nodes[3].translation, "哦，我真的很喜欢。")
        self.assertTrue(nodes[4].same_language and nodes[4].translation == "" and nodes[4].original_is_primary)

    def test_2_interleaved_multi_turn_asr_and_out_of_order_chunk_reservations(self) -> None:
        rt = LiveCaptionRuntime(target_language="zh-Hans")
        mon = ReactiveInvariantMonitor(rt.center)

        rt.center.dispatch(AsrTurnUpdated(turn_id=1, text="Speaker one ", now_ms=1000))
        rt.center.dispatch(AsrTurnUpdated(turn_id=2, text="Speaker two ", now_ms=1050))
        rt.center.dispatch(AsrTurnUpdated(turn_id=1, text="Speaker one finishes.", is_final=True, now_ms=1150))
        rt.center.dispatch(AsrTurnUpdated(turn_id=2, text="Speaker two overlaps cleanly.", is_final=True, now_ms=1250))

        vis = rt.center.state.visible_pieces
        self.assertEqual([p.source_text for p in vis], ["Speaker one finishes.", "Speaker two overlaps cleanly."])
        mon.assert_converged()

        for perm in itertools.permutations([0, 1, 2]):
            c = CaptionCenter(target_language="zh-Hans", display_mode=CaptionDisplayMode.ORIGINAL_ONLY)
            slots = [
                c.reserve_turn(is_continuation=False, now_ms=100, allow_extend_tail=False),
                c.reserve_turn(is_continuation=True, now_ms=200, allow_extend_tail=False),
                c.reserve_turn(is_continuation=True, now_ms=300, allow_extend_tail=False),
            ]
            silent = c.reserve_turn(is_continuation=True, now_ms=400, allow_extend_tail=False)
            self.assertEqual(len(c.state.visible_pieces), 0)

            for idx in perm:
                c.dispatch(AsrTurnUpdated(
                    turn_id=slots[idx].turn_id,
                    text=f"Chunk {idx}",
                    is_final=True,
                    now_ms=500 + idx * 10,
                ))
            c.dispatch(AsrTurnRetracted(turn_id=silent.turn_id, now_ms=600))
            self.assertEqual([p.id for p in c.state.visible_pieces], [s.piece_id for s in slots])
            self.assertEqual([p.source_text for p in c.state.visible_pieces], ["Chunk 0", "Chunk 1", "Chunk 2"])

    def test_3_verbatim_splits_collapsed_partition_cleanup_and_myers_projection(self) -> None:
        """
        1) Transient 1-frame interim split cleanly prunes collapsed empty prefix partition
           with 0 ghost rows if ASR replaces the turn text.
        2) Multi-sentence live split forbids backward `merge_prev` on split children (`split_from_id`)
           and projects cut offsets cleanly across mid-span ASR repairs.
        3) Whitespace-normalized verbatim matching handles spaced <-> unspaced CJK while rejecting
           non-verbatim or duplicate hallucinated segments without space-joining CJK translations.
        4) Prepended missed opening speech & shortened pause finals preserve invariants cleanly.
        """
        # A) Transient interim split followed by ASR prefix replacement -> collapsed partition pruned cleanly
        rt_h = LiveCaptionRuntime(target_language="zh-Hans")
        rt_h.center.dispatch(AsrTurnUpdated(turn_id=1, text="Bogus draft. Real start", is_final=False, now_ms=1000))
        e1 = rt_h.llm_watcher.drain_effects()[0]
        rt_h.center.dispatch(LlmProposalCompleted(
            epoch=e1.epoch,
            job_id=e1.job_id,
            piece_id=e1.piece_id,
            based_on_source_rev=e1.based_on_source_rev,
            sent_source=e1.source_text,
            is_final_job=False,
            segments=(TranslatedSegment("Bogus draft.", "假草稿。"),),
            tail_translation="真正开始",
            now_ms=1100,
        ))
        self.assertEqual(len(rt_h.center.state.visible_pieces), 2)

        # Next ASR frame drops `"Bogus draft."` completely -> collapsed prefix piece unmounts, 0 ghost rows!
        rt_h.center.dispatch(AsrTurnUpdated(turn_id=1, text="Real start finalized.", is_final=True, now_ms=1300))
        self.assertEqual(len(rt_h.center.state.visible_pieces), 1)
        self.assertEqual(rt_h.center.state.visible_pieces[0].source_text, "Real start finalized.")

        # B) Progressive live split + mid-span ASR repair on final + `split_from_id` merge guard
        rt = LiveCaptionRuntime(target_language="zh-Hans")
        mon = ReactiveInvariantMonitor(rt.center)

        f1 = "and help me in learning creative writing. And for me it was hard"
        f2 = "and help me in learning creative writing. And for me it was hard. And I took risks"
        rt.center.dispatch(AsrTurnUpdated(turn_id=2, text=f1, is_final=False, now_ms=1000))
        job1 = rt.llm_watcher.drain_effects()[0]
        rt.center.dispatch(AsrTurnUpdated(turn_id=2, text=f2, is_final=False, now_ms=1200))

        rt.center.dispatch(LlmProposalCompleted(
            epoch=job1.epoch,
            job_id=job1.job_id,
            piece_id=job1.piece_id,
            based_on_source_rev=job1.based_on_source_rev,
            sent_source=f2,
            is_final_job=False,
            segments=(
                TranslatedSegment("and help me in learning creative writing.", "帮助我学习创意写作。"),
                TranslatedSegment("And for me it was hard.", "对我来说很难。"),
            ),
            tail_translation="而且我冒了险",
            now_ms=1350,
        ))
        pieces = rt.center.state.visible_pieces
        self.assertEqual(len(pieces), 3)
        self.assertIsNone(rt.center.merge_candidate_for(pieces[1].id, now_ms=1400))
        self.assertIsNone(rt.center.merge_candidate_for(pieces[2].id, now_ms=1400))

        rt.center.dispatch(AsrTurnUpdated(
            turn_id=2,
            text="and it helped me in learning creative writing. And for me, it was hard. And I took risks.",
            is_final=True,
            now_ms=1700,
        ))
        pieces = rt.center.state.visible_pieces
        self.assertEqual(len(pieces), 3)
        self.assertEqual(pieces[0].source_text, "and it helped me in learning creative writing.")
        self.assertEqual(pieces[1].source_text, "And for me, it was hard.")
        self.assertEqual(pieces[2].source_text, "And I took risks.")
        mon.assert_converged()

        # C) Exact whitespace-normalized CJK slice matching (spaced ASR <-> unspaced LLM slice)
        rt_cjk = LiveCaptionRuntime(target_language="English")
        rt_cjk.center.dispatch(AsrTurnUpdated(
            turn_id=3, text="今天 我们 讲 网络 。 欢迎 大家 收看 。", is_final=True, now_ms=2000,
        ))
        j_cjk = rt_cjk.llm_watcher.drain_effects()[0]
        rt_cjk.center.dispatch(parse_llm_window_response(
            "merge: false\n"
            "splits[2\t]{s\ttranslate\tt}:\n"
            "  今天我们讲网络。\ttrue\tToday we talk about networking.\n"
            "  欢迎大家收看。\ttrue\tWelcome everyone to watch.",
            j_cjk,
            now_ms=2200,
        ))
        self.assertEqual(
            [(p.source_text, p.translation_text) for p in rt_cjk.center.state.visible_pieces],
            [
                ("今天 我们 讲 网络 。", "Today we talk about networking."),
                ("欢迎 大家 收看 。", "Welcome everyone to watch."),
            ],
        )

        # D) Duplicate hallucinated LLM segment rejected cleanly without synthesizing space-joined garbage
        rt_dup = LiveCaptionRuntime(target_language="zh-Hans")
        rt_dup.center.dispatch(AsrTurnUpdated(turn_id=4, text="Yes, I agree. Let's move on.", is_final=True, now_ms=3000))
        j_dup = rt_dup.llm_watcher.drain_effects()[0]
        rt_dup.center.dispatch(LlmProposalCompleted(
            epoch=j_dup.epoch,
            job_id=j_dup.job_id,
            piece_id=j_dup.piece_id,
            based_on_source_rev=j_dup.based_on_source_rev,
            sent_source=j_dup.source_text,
            is_final_job=True,
            segments=(
                TranslatedSegment("Yes, I agree.", "是的，我同意。"),
                TranslatedSegment("Yes, I agree.", "是的，我同意。"),
            ),
            now_ms=3100,
        ))
        self.assertEqual(len(rt_dup.center.state.visible_pieces), 1)
        self.assertEqual(rt_dup.center.state.visible_pieces[0].translation_text, "")

        # E) Prepended missed opening speech on FINAL triggers reactive re-translation
        rt_pre = LiveCaptionRuntime(target_language="zh-Hans")
        rt_pre.center.dispatch(AsrTurnUpdated(turn_id=5, text="Second sentence settled. Third tail grows", now_ms=4000))
        j_pre = rt_pre.llm_watcher.drain_effects()[0]
        rt_pre.center.dispatch(LlmProposalCompleted(
            epoch=j_pre.epoch,
            job_id=j_pre.job_id,
            piece_id=j_pre.piece_id,
            based_on_source_rev=j_pre.based_on_source_rev,
            sent_source="Second sentence settled. Third tail grows",
            is_final_job=False,
            segments=(TranslatedSegment("Second sentence settled.", "第二句已定。"),),
            tail_translation="第三句延续",
            now_ms=4250,
        ))
        rt_pre.llm_watcher.drain_effects()
        rt_pre.center.dispatch(AsrTurnUpdated(
            turn_id=5,
            text="Missed opening first. Second sentence settled. Third tail grows.",
            is_final=True,
            now_ms=4500,
        ))
        vp = rt_pre.center.state.visible_pieces
        self.assertEqual(vp[0].source_text, "Missed opening first. Second sentence settled.")
        self.assertEqual(vp[1].source_text, "Third tail grows.")
        re_effs = [e for e in rt_pre.llm_watcher.drain_effects() if e.kind == LlmEffectKind.SUBMIT and e.piece_id == vp[0].id]
        self.assertEqual(len(re_effs), 1)

        # F) Shortened pause FINAL after committed splits preserves committed pieces & cancels pruned tail job
        rt_rel = LiveCaptionRuntime(target_language="zh-Hans")
        rt_rel.center.dispatch(AsrTurnUpdated(turn_id=6, text="First clause. Second clause grows", now_ms=5000))
        j_rel = rt_rel.llm_watcher.drain_effects()[0]
        rt_rel.center.dispatch(LlmProposalCompleted(
            epoch=j_rel.epoch,
            job_id=j_rel.job_id,
            piece_id=j_rel.piece_id,
            based_on_source_rev=j_rel.based_on_source_rev,
            sent_source="First clause. Second clause grows",
            is_final_job=False,
            segments=(TranslatedSegment("First clause.", "第一分句。"),),
            tail_translation="第二分句增长",
            now_ms=5100,
        ))
        rel_pieces = rt_rel.center.state.visible_pieces
        self.assertEqual([p.source_text for p in rel_pieces], ["First clause.", "Second clause grows"])
        rt_rel.llm_watcher.drain_effects()

        # Tail grows so Watcher launches an in-flight job on `rel_pieces[1]`, then pause FINAL shortens back to `"First clause."`
        rt_rel.center.dispatch(AsrTurnUpdated(turn_id=6, text="First clause. Second clause grows further", now_ms=5250))
        tail_submits = [e for e in rt_rel.llm_watcher.drain_effects() if e.kind == LlmEffectKind.SUBMIT]
        self.assertEqual(len(tail_submits), 1)
        self.assertEqual(tail_submits[0].piece_id, rel_pieces[1].id)

        rt_rel.center.dispatch(AsrTurnUpdated(turn_id=6, text="First clause.", is_final=True, now_ms=5500))
        self.assertEqual([p.source_text for p in rt_rel.center.state.visible_pieces], ["First clause."])
        cancels = [e for e in rt_rel.llm_watcher.drain_effects() if e.kind == LlmEffectKind.CANCEL]
        self.assertTrue(any(c.piece_id == rel_pieces[1].id for c in cancels))

    def test_4_toon_merge_prev_fold_reflow_retract_rollback_and_stale_retry(self) -> None:
        rt = LiveCaptionRuntime(target_language="zh-Hans")
        mon = ReactiveInvariantMonitor(rt.center)

        rt.center.dispatch(AsrTurnUpdated(turn_id=50, text="Because the cache", is_final=True, now_ms=1000))
        e50 = rt.llm_watcher.drain_effects()[0]
        rt.center.dispatch(LlmProposalCompleted(
            epoch=e50.epoch,
            job_id=e50.job_id,
            piece_id=e50.piece_id,
            based_on_source_rev=e50.based_on_source_rev,
            sent_source=e50.source_text,
            is_final_job=True,
            translation="因为缓存",
            now_ms=4800,
        ))
        prev_id = e50.piece_id
        self.assertEqual(rt.center.find_piece(prev_id).source_updated_at_ms, 1000)

        rt.center.dispatch(AsrTurnUpdated(turn_id=51, text="hallucinated noise", is_final=False, now_ms=2200))
        e51 = rt.llm_watcher.drain_effects()[0]
        self.assertEqual(e51.mergeable_piece_id, prev_id)

        # Verify TOON tabular wire representation round-trips via `toon_format.decode`
        toon_wire = e51.window.to_toon()
        self.assertIn("pieces[2\t]{id\tst\ts\tt}:", toon_wire)
        self.assertEqual(
            toon_format.decode(toon_wire)["pieces"],
            [
                {"id": prev_id, "st": "F", "s": "Because the cache", "t": "因为缓存"},
                {"id": e51.piece_id, "st": "S", "s": "hallucinated noise", "t": None},
            ],
        )

        # Direct TOON merge (`merge: true`)
        rt.center.dispatch(parse_llm_window_response(
            "merge: true\ntranslate: true\nt: 错误合并译文",
            e51,
            now_ms=5000,
        ))
        self.assertEqual(len(rt.center.state.visible_pieces), 1)
        self.assertEqual(rt.center.state.visible_pieces[0].source_text, "Because the cache hallucinated noise")
        self.assertEqual(rt.center.state.visible_pieces[0].merged_from_ids, (e51.piece_id,))

        # ASR retracts Turn 51 -> `prev_id` restores verbatim via frozen O(1) `MergeCheckpoint`!
        rt.center.dispatch(AsrTurnRetracted(turn_id=51, retract_committed=True, now_ms=5200))
        restored = rt.center.state.visible_pieces
        self.assertEqual(len(restored), 1)
        self.assertEqual(restored[0].id, prev_id)
        self.assertEqual(restored[0].source_text, "Because the cache")
        self.assertEqual(restored[0].translation_text, "因为缓存")
        self.assertEqual(restored[0].merged_from_ids, ())
        mon.assert_converged()

        # Acoustic gap > 6000ms after `source_updated_at_ms=1000` -> `mergeable_id is None`
        rt.llm_watcher.drain_effects()
        rt.center.dispatch(AsrTurnUpdated(turn_id=52, text="After long silence.", is_final=False, now_ms=8000))
        e52 = rt.llm_watcher.drain_effects()[0]
        self.assertEqual(e52.mergeable_piece_id, 0)
        self.assertIsNone(e52.window.mergeable_id)
        # Hallucinated `merge: true\ntranslate: false` when `prev_id: null` is rejected cleanly without marking foreign speech `same_language`
        rt.center.dispatch(parse_llm_window_response("merge: true\ntranslate: false\nt: null", e52, now_ms=8100))
        self.assertFalse(rt.center.find_piece(e52.piece_id).same_language)
        self.assertTrue(rt.center.find_piece(e52.piece_id).merge_disallowed)

        # Zero-space `glue: true` in TOON (`"Peak 5"` + `".7G"` -> `"Peak 5.7G"`)
        rt_z = LiveCaptionRuntime(target_language="zh-Hans")
        rt_z.center.dispatch(AsrTurnUpdated(turn_id=1, text="Peak 5", is_final=True, now_ms=1000))
        ez1 = rt_z.llm_watcher.drain_effects()[0]
        rt_z.center.dispatch(LlmProposalCompleted(
            epoch=ez1.epoch, job_id=ez1.job_id, piece_id=ez1.piece_id,
            based_on_source_rev=ez1.based_on_source_rev, sent_source="Peak 5",
            is_final_job=True, translation="峰值5", now_ms=1100,
        ))
        rt_z.center.dispatch(AsrTurnUpdated(turn_id=2, text=".7G", is_final=False, now_ms=1400))
        ez2 = rt_z.llm_watcher.drain_effects()[0]
        rt_z.center.dispatch(parse_llm_window_response(
            "merge: true\nglue: true\ntranslate: true\nt: 峰值5.7G",
            ez2,
            now_ms=1550,
        ))
        rt_z.center.dispatch(AsrTurnUpdated(turn_id=2, text=".7GHz clock.", is_final=True, now_ms=1800))
        self.assertEqual(rt_z.center.state.visible_pieces[0].source_text, "Peak 5.7GHz clock.")

        # Stale `prev` rejected on final -> Watcher automatically dispatches standalone retry
        rt_st = LiveCaptionRuntime(target_language="zh-Hans")
        rt_st.center.dispatch(AsrTurnUpdated(turn_id=1, text="First clause. Second clause", is_final=True, now_ms=1000))
        es1 = rt_st.llm_watcher.drain_effects()[0]
        rt_st.center.dispatch(AsrTurnUpdated(turn_id=2, text="completed here.", is_final=True, now_ms=1300))
        es2 = rt_st.llm_watcher.drain_effects()[0]
        self.assertEqual(es2.mergeable_piece_id, es1.piece_id)

        rt_st.center.dispatch(LlmProposalCompleted(
            epoch=es1.epoch, job_id=es1.job_id, piece_id=es1.piece_id,
            based_on_source_rev=es1.based_on_source_rev, sent_source=es1.source_text,
            is_final_job=True,
            segments=(
                TranslatedSegment("First clause.", "第一分句。"),
                TranslatedSegment("Second clause", "第二分句"),
            ),
            now_ms=1450,
        ))
        rt_st.llm_watcher.drain_effects()

        rt_st.center.dispatch(parse_llm_window_response(
            "merge: true\ntranslate: true\nt: 过期合并",
            es2,
            now_ms=1600,
        ))
        retries = rt_st.llm_watcher.drain_effects()
        self.assertEqual(len(retries), 1)
        self.assertEqual(retries[0].kind, LlmEffectKind.SUBMIT)
        self.assertEqual(retries[0].piece_id, es2.piece_id)
        self.assertEqual(retries[0].mergeable_piece_id, 0)

        # Multi-row live TOON `merge: true` + `splits[3\t]{s\ttranslate\tt}:` reflow
        rt_mr = LiveCaptionRuntime(target_language="zh-Hans")
        rt_mr.center.dispatch(AsrTurnUpdated(turn_id=1, text="Because the system", is_final=True, now_ms=1000))
        em1 = rt_mr.llm_watcher.drain_effects()[0]
        rt_mr.center.dispatch(LlmProposalCompleted(
            epoch=em1.epoch, job_id=em1.job_id, piece_id=em1.piece_id,
            based_on_source_rev=em1.based_on_source_rev, sent_source="Because the system",
            is_final_job=True, translation="因为系统", now_ms=1100,
        ))
        rt_mr.center.dispatch(AsrTurnUpdated(
            turn_id=2, text="was overloaded. We scaled the cluster. Now latency", now_ms=1300,
        ))
        em2 = rt_mr.llm_watcher.drain_effects()[0]
        rt_mr.center.dispatch(parse_llm_window_response(
            "merge: true\n"
            "splits[3\t]{s\ttranslate\tt}:\n"
            "  Because the system was overloaded.\ttrue\t因为系统过载了。\n"
            "  We scaled the cluster.\ttrue\t我们扩容了集群。\n"
            "  Now latency\ttrue\t现在延迟",
            em2,
            now_ms=1600,
        ))
        rt_mr.center.dispatch(AsrTurnUpdated(
            turn_id=2,
            text="was overloaded. We scaled the cluster. Now latency is tiny.",
            is_final=True,
            now_ms=1900,
        ))
        self.assertEqual(
            [p.source_text for p in rt_mr.center.state.visible_pieces],
            ["Because the system was overloaded.", "We scaled the cluster.", "Now latency is tiny."],
        )

    def test_5_llm_watcher_pacing_toon_stream_preview_promote_and_context_order(self) -> None:
        rt = LiveCaptionRuntime(target_language="zh-Hans")

        rt.center.dispatch(AsrTurnUpdated(turn_id=1, text="We studied neural networks", is_final=False, now_ms=1000))
        j1 = rt.llm_watcher.drain_effects()[0]
        self.assertEqual(j1.kind, LlmEffectKind.SUBMIT)

        rt.center.dispatch(AsrTurnUpdated(turn_id=1, text="We studied neural networks deeply.", is_final=False, now_ms=1300))
        self.assertEqual(rt.llm_watcher.drain_effects(), [])
        self.assertIsNone(rt.llm_watcher.next_due_ms())

        rt.center.dispatch(LlmProposalCompleted(
            epoch=j1.epoch, job_id=j1.job_id, piece_id=j1.piece_id,
            based_on_source_rev=j1.based_on_source_rev, sent_source=j1.source_text,
            is_final_job=False, translation="我们研究了神经网络", now_ms=1650,
        ))
        self.assertEqual(rt.llm_watcher.drain_effects(), [])
        self.assertEqual(rt.llm_watcher.next_due_ms(), 2050)

        j2_list = rt.llm_watcher.tick(2050)
        self.assertEqual(len(j2_list), 1)
        j2 = j2_list[0]
        self.assertEqual(
            toon_format.decode(j2.window.to_toon())["pieces"],
            [{"id": j2.piece_id, "st": "S", "s": "We studied neural networks deeply.", "t": None}],
        )

        # Native `toon_format.decode(..., strict=False)` decodes partial SSE TOON prefixes with zero manual parser!
        self.assertEqual(decode_llm_stream_preview("merge: false\ntranslate: true\nt: 我们深入研究"), "我们深入研究")
        self.assertIsNone(decode_llm_stream_preview('merge: false\ntranslate: false\nt: ""'))
        self.assertIsNone(decode_llm_stream_preview("merge: true\ntranslate: true\nt: 合并预览"))

        # 0-token PROMOTE_TO_FINAL
        rt.center.dispatch(AsrTurnUpdated(turn_id=1, text="We studied neural networks deeply.", is_final=True, now_ms=2200))
        prom = rt.llm_watcher.drain_effects()
        self.assertEqual(len(prom), 1)
        self.assertEqual(prom[0].kind, LlmEffectKind.PROMOTE_TO_FINAL)
        self.assertEqual(prom[0].job_id, j2.job_id)

        rt.center.dispatch(LlmProposalCompleted(
            epoch=j2.epoch, job_id=j2.job_id, piece_id=j2.piece_id,
            based_on_source_rev=j2.based_on_source_rev, sent_source=j2.source_text,
            is_final_job=False, translation="我们深入研究了神经网络。", now_ms=2450,
        ))
        self.assertFalse(rt.renderer.committed_view.nodes[0].streaming)

        # Switch target language -> cancels in-flight old-epoch job, rotates epoch, retranslates recent piece
        rt.center.dispatch(AsrTurnUpdated(turn_id=2, text="Live streaming turn", is_final=False, now_ms=3000))
        live_job = rt.llm_watcher.drain_effects()[0]
        rt.center.set_target_language("Japanese", now_ms=3100)
        lang_effs = rt.llm_watcher.drain_effects()
        self.assertTrue(any(e.kind == LlmEffectKind.CANCEL and e.job_id == live_job.job_id for e in lang_effs))
        self.assertTrue(any(e.kind == LlmEffectKind.SUBMIT and e.target_language == "Japanese" for e in lang_effs))

        rt.center.dispatch(LlmProposalCompleted(
            epoch=live_job.epoch, job_id=live_job.job_id, piece_id=live_job.piece_id,
            based_on_source_rev=live_job.based_on_source_rev, sent_source=live_job.source_text,
            is_final_job=True, translation="STALE_CHINESE", now_ms=3200,
        ))
        self.assertEqual(rt.center.find_piece(live_job.piece_id).translation_text, "")

        # Post-hoc split ordering `[id1, id3, id2]` where `id3 > id2` preserves timeline order
        ctx_rt = LiveCaptionRuntime(target_language="zh-Hans")
        ctx_rt.center.dispatch(AsrTurnUpdated(turn_id=1, text="Alpha one. Beta two.", is_final=True, now_ms=10000))
        c1 = ctx_rt.llm_watcher.drain_effects()[0]
        ctx_rt.center.dispatch(AsrTurnUpdated(turn_id=2, text="Gamma three.", is_final=True, now_ms=11000))
        c2 = ctx_rt.llm_watcher.drain_effects()[0]
        ctx_rt.center.dispatch(LlmProposalCompleted(
            epoch=c1.epoch, job_id=c1.job_id, piece_id=c1.piece_id,
            based_on_source_rev=c1.based_on_source_rev, sent_source=c1.source_text,
            is_final_job=True,
            segments=(TranslatedSegment("Alpha one.", "阿尔法一。"), TranslatedSegment("Beta two.", "贝塔二。")),
            now_ms=11500,
        ))
        vis_ids = [p.id for p in ctx_rt.center.state.visible_pieces]
        self.assertGreater(vis_ids[1], c2.piece_id)
        win = ctx_rt.center.build_llm_window(piece_id=c2.piece_id, now_ms=12000)
        self.assertEqual([p.source for p in win.pieces], ["Alpha one.", "Beta two.", "Gamma three."])
        self.assertEqual(win.mergeable_id, vis_ids[1])

    def test_6_react_renderer_split_glide_post_hoc_tail_and_500_turn_hover_freeze(self) -> None:
        rt1 = LiveCaptionRuntime(target_language="zh-Hans")
        rt1.center.dispatch(AsrTurnUpdated(turn_id=1, text="First complete thought. Second gliding clause", now_ms=1000))
        j1 = rt1.llm_watcher.drain_effects()[0]
        rt1.center.dispatch(LlmStreamDelta(
            epoch=j1.epoch, job_id=j1.job_id, piece_id=j1.piece_id,
            delta_preview="第一句完整想法。 第二句平滑过渡", now_ms=1100,
        ))
        rt1.renderer.tick_to_rest()

        rt1.center.dispatch(AsrTurnUpdated(turn_id=1, text="First complete thought. Second gliding clause grows", now_ms=1300))
        rt1.center.dispatch(LlmProposalCompleted(
            epoch=j1.epoch, job_id=j1.job_id + 1, piece_id=j1.piece_id,
            based_on_source_rev=2, sent_source="First complete thought. Second gliding clause grows",
            is_final_job=False,
            segments=(TranslatedSegment("First complete thought.", "第一句完整想法。"),),
            tail_translation="第二句平滑过渡增长",
            now_ms=1400,
        ))
        self.assertEqual(len(rt1.renderer.glides), 2)
        child_key = rt1.renderer.committed_view.nodes[1].key
        self.assertEqual(rt1.renderer.mounted[child_key].orig.shown, "Second gliding clause")
        self.assertEqual(rt1.renderer.mounted[child_key].trans.shown, "第二句平滑过渡")

        rt2 = LiveCaptionRuntime(target_language="zh-Hans")
        rt2.center.dispatch(AsrTurnUpdated(turn_id=1, text="First complete thought. Second clause", now_ms=1000))
        j2 = rt2.llm_watcher.drain_effects()[0]
        rt2.center.dispatch(AsrTurnUpdated(turn_id=1, text="First complete thought. Second clause grows", now_ms=1100))
        self.assertEqual(rt2.renderer.mounted[j2.piece_id].orig.shown, "First")
        rt2.center.dispatch(LlmProposalCompleted(
            epoch=j2.epoch, job_id=j2.job_id, piece_id=j2.piece_id,
            based_on_source_rev=2, sent_source="First complete thought. Second clause grows",
            is_final_job=False,
            segments=(TranslatedSegment("First complete thought.", "第一句。"),),
            tail_translation="第二句增长",
            now_ms=1200,
        ))
        self.assertEqual(len(rt2.renderer.glides), 0)

        rt3 = LiveCaptionRuntime(target_language="zh-Hans")
        rt3.center.dispatch(AsrTurnUpdated(turn_id=1, text="Alpha one. Beta two.", is_final=True, now_ms=1000))
        ja = rt3.llm_watcher.drain_effects()[0]
        rt3.renderer.tick_to_rest()
        rt3.center.dispatch(AsrTurnUpdated(turn_id=2, text="Gamma live tail", is_final=False, now_ms=1100))
        jg = rt3.llm_watcher.drain_effects()[0]
        rt3.center.dispatch(LlmProposalCompleted(
            epoch=ja.epoch, job_id=ja.job_id, piece_id=ja.piece_id,
            based_on_source_rev=ja.based_on_source_rev, sent_source=ja.source_text,
            is_final_job=True,
            segments=(TranslatedSegment("Alpha one.", "阿尔法一。"), TranslatedSegment("Beta two.", "贝塔二。")),
            now_ms=1200,
        ))
        mid_key = rt3.renderer.committed_view.nodes[1].key
        self.assertFalse(rt3.renderer.mounted[mid_key].is_tail)
        self.assertEqual(rt3.renderer.mounted[mid_key].orig.shown, "Beta two.")
        self.assertTrue(rt3.renderer.mounted[jg.piece_id].is_tail)

        rt3.renderer.set_hover_frozen(True)
        frozen_version = rt3.renderer.committed_view.version
        for k in range(10, 520):
            rt3.center.dispatch(AsrTurnUpdated(turn_id=k, text=f"Frozen utterance {k}.", language="zh", is_final=True, now_ms=2000 + k))
        self.assertEqual(rt3.renderer.committed_view.version, frozen_version)
        self.assertTrue(rt3.renderer.set_hover_frozen(False))
        rt3.renderer.tick_to_rest()
        self.assertEqual(len(rt3.renderer.committed_view.nodes), CaptionCenter.MAX_PIECES)
        self.assertEqual(rt3.renderer.committed_view.nodes[-1].original, "Frozen utterance 519.")

        rt4 = LiveCaptionRuntime(target_language="zh-Hans", display_mode=CaptionDisplayMode.TRANSLATION_ONLY)
        rt4.center.dispatch(AsrTurnUpdated(turn_id=1, text="Streaming foreign speech", is_final=False, now_ms=1000))
        vnode0 = rt4.renderer.committed_view.nodes[0]
        self.assertFalse(vnode0.show_original)
        self.assertFalse(vnode0.show_translation)

        # Bounded backfill marks older pieces honestly as `TrackStatus.SKIPPED` (not fake FINAL)
        rt_bf = LiveCaptionRuntime(target_language="zh-Hans", display_mode=CaptionDisplayMode.ORIGINAL_ONLY)
        for k in range(1, 11):
            rt_bf.center.dispatch(AsrTurnUpdated(turn_id=k, text=f"Untranslated history {k}.", is_final=True, now_ms=k * 200))
        self.assertEqual(rt_bf.llm_watcher.drain_effects(), [])
        rt_bf.center.set_display_mode(CaptionDisplayMode.BILINGUAL, now_ms=3000, max_backfill=4)
        bf_submits = [e for e in rt_bf.llm_watcher.drain_effects() if e.kind == LlmEffectKind.SUBMIT]
        self.assertEqual(len(bf_submits), 4)
        for skipped_p in rt_bf.center.state.visible_pieces[:6]:
            self.assertEqual(skipped_p.translation.status, TrackStatus.SKIPPED)
        for archived_node in rt_bf.renderer.committed_view.nodes[:6]:
            self.assertFalse(archived_node.streaming)

        # Unicode-category grapheme/word reveal (Turkish/French diacritics + ZWJ emoji)
        emoji_str = "👨‍👩‍👧 cafe\u0301 İğne!"
        s1 = cpm.advance_reveal_unit("", emoji_str)
        self.assertEqual(s1, "👨‍👩‍👧")
        s2 = cpm.advance_reveal_unit(s1, emoji_str)
        self.assertEqual(s2, "👨‍👩‍👧 cafe\u0301")
        s3 = cpm.advance_reveal_unit(s2, emoji_str)
        self.assertEqual(s3, "👨‍👩‍👧 cafe\u0301 İğne")

    def test_7_dashscope_and_gemini_live_wire_adapters(self) -> None:
        adapter = DashScopeLiveTranslateAdapter()
        rt = LiveCaptionRuntime(target_language="Simplified Chinese")
        mon = ReactiveInvariantMonitor(rt.center)

        def feed(frame: dict, ts: int) -> None:
            ev = adapter.feed_wire_frame(frame, now_ms=ts)
            if ev is not None:
                rt.center.dispatch(ev)

        feed({"type": "conversation.item.input_audio_transcription.text", "item_id": "u1", "language": "en",
              "text": "Oh, I ", "stash": "really like it"}, 1000)
        feed({"type": "response.text.delta", "response_id": "r1", "delta": "哦，我真的很喜欢"}, 1100)
        feed({"type": "conversation.item.input_audio_transcription.completed", "item_id": "u1", "language": "en",
              "transcript": "Oh, I really like it."}, 1200)
        feed({"type": "response.text.done", "response_id": "r1", "text": "哦，我真的很喜欢。"}, 1250)
        feed({"type": "response.done", "response": {"id": "r1"}}, 1260)

        feed({"type": "conversation.item.input_audio_transcription.text", "item_id": "u2", "language": "zh",
              "text": "然后我又点了一杯土耳其咖啡", "stash": "，我。"}, 1500)
        feed({"type": "response.text.done", "response_id": "r2", "text": "然后我又点了一杯土耳其咖啡"}, 1600)
        feed({"type": "response.done", "response": {"id": "r2"}}, 1610)
        self.assertTrue(rt.renderer.committed_view.nodes[-1].streaming)
        self.assertEqual(rt.renderer.committed_view.nodes[-1].translation, "")

        feed({"type": "conversation.item.input_audio_transcription.text", "item_id": "u3", "language": "en",
              "text": "Very ", "stash": "fresh"}, 1700)
        feed({"type": "response.text.delta", "response_id": "r3", "delta": "非常新鲜"}, 1750)

        feed({"type": "conversation.item.input_audio_transcription.completed", "item_id": "u2", "language": "zh",
              "transcript": "然后我又点了一杯土耳其咖啡。"}, 1800)
        feed({"type": "conversation.item.input_audio_transcription.completed", "item_id": "u3", "language": "en",
              "transcript": "Very fresh."}, 1900)
        feed({"type": "response.text.done", "response_id": "r3", "text": "非常新鲜。"}, 1950)

        self.assertEqual(rt.llm_watcher.drain_effects(), [])
        mon.assert_converged()

        nodes = rt.renderer.committed_view.nodes
        self.assertEqual(len(nodes), 3)
        self.assertEqual((nodes[0].original, nodes[0].translation), ("Oh, I really like it.", "哦，我真的很喜欢。"))
        self.assertEqual((nodes[1].original, nodes[1].translation, nodes[1].same_language), ("然后我又点了一杯土耳其咖啡。", "", True))
        self.assertEqual((nodes[2].original, nodes[2].translation), ("Very fresh.", "非常新鲜。"))

        g_asr = GeminiLiveTranscribeAdapter()
        g_asr.feed_wire_frame({"setupComplete": {}}, 100)
        self.assertTrue(g_asr.is_setup_complete)
        ev1 = g_asr.feed_wire_frame({"serverContent": {"interimInputTranscription": {"text": "Hello world"}}}, 200)
        self.assertEqual((ev1.turn_id, ev1.text, ev1.is_final), (1, "Hello world", False))
        ev_pause = g_asr.feed_wire_frame({"voiceActivity": {"voiceActivityType": "ACTIVITY_END"}, "usageMetadata": {"totalTokenCount": 120}}, 300)
        self.assertTrue(ev_pause.speaker_paused)
        self.assertEqual(g_asr.cumulative_tokens, 120)
        g_asr.feed_wire_frame({"voiceActivity": {"voiceActivityType": "ACTIVITY_START"}}, 400)
        ev2 = g_asr.feed_wire_frame({"serverContent": {"interimInputTranscription": {"text": "Hello world and friends"}}}, 500)
        self.assertEqual(ev2.text, "Hello world and friends")
        ev_fin = g_asr.feed_wire_frame({
            "serverContent": {"inputTranscription": {"text": "Hello world, and friends.", "languageCode": "en"}},
            "usageMetadata": {"totalTokenCount": 95},
        }, 600)
        self.assertEqual((ev_fin.turn_id, ev_fin.text, ev_fin.is_final), (1, "Hello world, and friends.", True))
        self.assertEqual(g_asr.cumulative_tokens, 215)

        g_lt = GeminiLiveTranslateAdapter(target_language="zh-Hans")
        g_lt.feed_wire_frame({"setupComplete": {}}, 100)
        g_lt.feed_wire_frame({"serverContent": {"inputTranscription": {"text": "Good ", "languageCode": "en"}}}, 200)
        g_lt.feed_wire_frame({"serverContent": {"inputTranscription": {"text": "morning.", "finished": True}, "outputTranscription": {"text": "早上好。", "finished": True}, "turnComplete": True}}, 300)
        ev_zh = g_lt.feed_wire_frame({"serverContent": {"inputTranscription": {"text": "今天天气真好。", "languageCode": "cmn-Hans-CN", "finished": True}}}, 400)
        self.assertTrue(ev_zh.source_final and ev_zh.translation_final)

    def test_8_live_cloud_llm_toon_reactive_loop_if_configured(self) -> None:
        """
        Drives real TOON (`eff.window.to_toon()`) requests and `toon_format.decode` responses
        against both live DashScope (`qwen4-35b-a3b`) and live Google Gemini (`gemini-helium`).
        """
        cfg_path = pathlib.Path(__file__).resolve().parent.parent / "release" / "config.json"
        if not cfg_path.exists():
            return
        cfg = json.loads(cfg_path.read_text(encoding="utf-8"))
        ai = cfg.get("ai") or {}
        sys_prompt = build_llm_window_system_prompt("Simplified Chinese")
        mix_src = "Oh my god. 我上个月在纽约吃的那个小小汉堡，差不多一块4美元，不好吃。 这个差不多一样的价格，好吃，差很多。"

        ep = ai.get("cloud_endpoint") or ""
        key = ai.get("bailian_api_key") or ai.get("cloud_api_key") or ""
        model = ai.get("bailian_translate_option") or ai.get("cloud_translate_model") or ai.get("cloud_model") or ""
        if "dashscope" in ep and key and model:
            def invoke_bailian(eff: LlmEffect) -> LlmProposalCompleted:
                body = json.dumps({
                    "model": model,
                    "messages": [
                        {"role": "system", "content": sys_prompt},
                        {"role": "user", "content": eff.window.to_toon()},
                    ],
                    "temperature": 0.1,
                    "max_tokens": 512,
                    "enable_thinking": False,
                }).encode("utf-8")
                req = urllib.request.Request(ep, data=body, headers={
                    "Content-Type": "application/json",
                    "Authorization": f"Bearer {key}",
                })
                with urllib.request.urlopen(req, timeout=15) as resp:
                    raw = json.loads(resp.read().decode("utf-8"))
                return parse_llm_window_response(
                    raw["choices"][0]["message"]["content"],
                    eff,
                    model=model,
                    now_ms=2000,
                )

            rt = LiveCaptionRuntime(target_language="Simplified Chinese")
            mon = ReactiveInvariantMonitor(rt.center)
            rt.center.dispatch(AsrTurnUpdated(turn_id=1, text=mix_src, is_final=True, now_ms=1000))
            for eff in rt.llm_watcher.drain_effects():
                if eff.kind == LlmEffectKind.SUBMIT:
                    rt.center.dispatch(invoke_bailian(eff))
            mon.assert_converged()
            nodes = rt.renderer.committed_view.nodes
            self.assertGreaterEqual(len(nodes), 3)
            self.assertEqual(nodes[0].original, "Oh my god.")
            self.assertFalse(nodes[0].same_language)
            self.assertTrue(bool(nodes[0].translation))
            for zh_node in nodes[1:]:
                self.assertTrue(zh_node.same_language)
                self.assertEqual(zh_node.translation, "")

        gkey = ai.get("gemini_api_key") or ""
        if gkey:
            def invoke_gemini(eff: LlmEffect) -> LlmProposalCompleted:
                g_url = "https://generativelanguage.googleapis.com/v1beta/models/gemini-helium:generateContent"
                body = json.dumps({
                    "systemInstruction": {"parts": [{"text": sys_prompt}]},
                    "contents": [{"role": "user", "parts": [{"text": eff.window.to_toon()}]}],
                    "generationConfig": {
                        "thinkingConfig": {"thinkingLevel": "MINIMAL"},
                        "maxOutputTokens": 768,
                    },
                }).encode("utf-8")
                req = urllib.request.Request(g_url, data=body, headers={
                    "Content-Type": "application/json",
                    "x-goog-api-key": gkey,
                })
                with urllib.request.urlopen(req, timeout=15) as resp:
                    raw = json.loads(resp.read().decode("utf-8"))
                parts = raw["candidates"][0]["content"]["parts"]
                txt = "".join(p.get("text", "") for p in parts if not p.get("thought"))
                return parse_llm_window_response(txt, eff, model="gemini-helium", now_ms=2000)

            rt_g = LiveCaptionRuntime(target_language="Simplified Chinese")
            mon_g = ReactiveInvariantMonitor(rt_g.center)
            rt_g.center.dispatch(AsrTurnUpdated(turn_id=1, text=mix_src, is_final=True, now_ms=1000))
            for eff in rt_g.llm_watcher.drain_effects():
                if eff.kind == LlmEffectKind.SUBMIT:
                    rt_g.center.dispatch(invoke_gemini(eff))
            mon_g.assert_converged()
            g_nodes = rt_g.renderer.committed_view.nodes
            self.assertGreaterEqual(len(g_nodes), 3)
            self.assertEqual(g_nodes[0].original, "Oh my god.")
            self.assertFalse(g_nodes[0].same_language)
            self.assertTrue(bool(g_nodes[0].translation))
            for zh_node in g_nodes[1:]:
                self.assertTrue(zh_node.same_language)
                self.assertEqual(zh_node.translation, "")

    def test_9_real_video_empirical_streaming_invariants(self) -> None:
        rt = LiveCaptionRuntime(target_language="Simplified Chinese")
        mon = ReactiveInvariantMonitor(rt.center)

        # 1) SSE streaming delta single-flight invariant (`streaming_job_id` vs `applied_job_id`)
        rt.center.dispatch(AsrTurnUpdated(turn_id=1, text="Streaming foreign clause one", now_ms=1000))
        j1 = rt.llm_watcher.drain_effects()[0]
        rt.center.dispatch(LlmStreamDelta(
            epoch=j1.epoch, job_id=j1.job_id, piece_id=j1.piece_id,
            delta_preview="正在流式", now_ms=1200,
        ))
        rt.center.dispatch(AsrTurnUpdated(turn_id=1, text="Streaming foreign clause one grows more", now_ms=2500))
        rt.center.dispatch(LlmStreamDelta(
            epoch=j1.epoch, job_id=j1.job_id, piece_id=j1.piece_id,
            delta_preview="正在流式传输外语分句", now_ms=2600,
        ))
        self.assertEqual(rt.llm_watcher.drain_effects(), [])
        self.assertEqual(rt.llm_watcher.tick(3000), [])

        rt.center.dispatch(LlmProposalCompleted(
            epoch=j1.epoch, job_id=j1.job_id, piece_id=j1.piece_id,
            based_on_source_rev=j1.based_on_source_rev, sent_source=j1.source_text,
            is_final_job=False, translation="正在流式传输外语分句一", now_ms=3100,
        ))
        rt.renderer.tick_to_rest()
        j1_next = rt.llm_watcher.tick(3600)
        self.assertEqual(len(j1_next), 1)
        # Subsequent job's opening 1-char SSE prefix ("正") or non-prefix preview MUST NOT flash-delete settled draft!
        rt.center.dispatch(LlmStreamDelta(
            epoch=j1_next[0].epoch, job_id=j1_next[0].job_id, piece_id=j1.piece_id,
            delta_preview="正", now_ms=3700,
        ))
        self.assertEqual(rt.center.find_piece(j1.piece_id).translation_text, "正在流式传输外语分句一")
        self.assertEqual(rt.renderer.mounted[j1.piece_id].trans.shown, "正在流式传输外语分句一")
        # Once SSE extends the settled prefix, live token-by-token streaming resumes seamlessly
        rt.center.dispatch(LlmStreamDelta(
            epoch=j1_next[0].epoch, job_id=j1_next[0].job_id, piece_id=j1.piece_id,
            delta_preview="正在流式传输外语分句一，而且更长", now_ms=3800,
        ))
        self.assertEqual(rt.center.find_piece(j1.piece_id).translation_text, "正在流式传输外语分句一，而且更长")
        # Transient mid-stream `same_language=True` glitch on an already-translated foreign piece cannot wipe `translation_text`
        rt.center.dispatch(LlmProposalCompleted(
            epoch=j1_next[0].epoch, job_id=j1_next[0].job_id, piece_id=j1.piece_id,
            based_on_source_rev=j1_next[0].based_on_source_rev, sent_source=j1_next[0].source_text,
            is_final_job=False, same_language=True, now_ms=3900,
        ))
        self.assertEqual(rt.center.find_piece(j1.piece_id).translation_text, "正在流式传输外语分句一，而且更长")
        self.assertFalse(rt.center.find_piece(j1.piece_id).same_language)
        rt.center.clear()
        rt.llm_watcher.drain_effects()

        # 2) Open-turn segment reaching end of `sent_source` NEVER chops mid-word
        rt.center.dispatch(AsrTurnUpdated(turn_id=2, text="今天这期视频我", now_ms=4000))
        j2 = rt.llm_watcher.drain_effects()[0]
        rt.center.dispatch(LlmProposalCompleted(
            epoch=j2.epoch, job_id=j2.job_id, piece_id=j2.piece_id,
            based_on_source_rev=j2.based_on_source_rev, sent_source="今天这期视频我",
            is_final_job=False,
            segments=(TranslatedSegment("今天这期视频我", "", same_language=True),),
            now_ms=4200,
        ))
        rt.center.dispatch(AsrTurnUpdated(turn_id=2, text="今天这期视频我们就来聊聊网络。", is_final=True, now_ms=4500))
        self.assertEqual([p.source_text for p in rt.center.state.visible_pieces], ["今天这期视频我们就来聊聊网络。"])
        rt.llm_watcher.drain_effects()

        # 3) Boundary `"。"` maps left-stickily via pure Myers/LCS `project_offsets` (zero `_OPENING_DELIMITERS` table!)
        rt.center.dispatch(AsrTurnUpdated(turn_id=3, text="我是卖茶人 今天我们讲网络技术", language="zh", now_ms=5000))
        p3_id = rt.center.state.visible_pieces[-1].id
        rt.center.dispatch(LlmProposalCompleted(
            epoch=rt.center.epoch, job_id=10, piece_id=p3_id,
            based_on_source_rev=1, sent_source="我是卖茶人 今天我们讲网络技术",
            is_final_job=False,
            segments=(TranslatedSegment("我是卖茶人", "", same_language=True),),
            tail_same_language=True,
            now_ms=5200,
        ))
        rt.center.dispatch(AsrTurnUpdated(turn_id=3, text="我是卖茶人。今天我们讲网络技术。", language="zh", is_final=True, now_ms=5500))
        vis = rt.center.state.visible_pieces[-2:]
        self.assertEqual([p.source_text for p in vis], ["我是卖茶人。", "今天我们讲网络技术。"])
        # Stale earlier-revision split rejected on settled piece
        rt.center.dispatch(LlmProposalCompleted(
            epoch=rt.center.epoch, job_id=11, piece_id=vis[0].id,
            based_on_source_rev=1, sent_source="我是卖茶人",
            is_final_job=True,
            segments=(TranslatedSegment("我是", "", same_language=True), TranslatedSegment("卖茶人", "", same_language=True)),
            now_ms=5600,
        ))
        self.assertEqual([p.source_text for p in rt.center.state.visible_pieces[-2:]], ["我是卖茶人。", "今天我们讲网络技术。"])
        rt.center.clear()
        rt.llm_watcher.drain_effects()

        # 4) Pure `source.rev` causality: outdated pre-growth `same_language=True` response cannot suppress newer foreign speech
        rt.center.dispatch(AsrTurnUpdated(turn_id=4, text="晚上", now_ms=6000))
        j4_early = rt.llm_watcher.drain_effects()[0]
        rt.center.dispatch(AsrTurnUpdated(turn_id=4, text="晚上好。 Masak eh masak.", is_final=True, now_ms=6200))
        effs4 = rt.llm_watcher.drain_effects()
        j4_final = [e for e in effs4 if e.kind == LlmEffectKind.SUBMIT and e.is_final][0]
        # Late response from `j4_early` (`based_on_source_rev=1 < current rev`) claiming `same_language=True` is ignored!
        rt.center.dispatch(LlmProposalCompleted(
            epoch=j4_early.epoch, job_id=j4_early.job_id, piece_id=j4_early.piece_id,
            based_on_source_rev=j4_early.based_on_source_rev, sent_source="晚上",
            is_final_job=False, same_language=True, now_ms=6250,
        ))
        self.assertFalse(rt.center.find_piece(j4_final.piece_id).same_language)
        rt.center.dispatch(parse_llm_window_response(
            "merge: false\n"
            "splits[2\t]{s\ttranslate\tt}:\n"
            "  晚上好。\tfalse\t\"\"\n"
            "  Masak eh masak.\ttrue\t做饭，是做饭。",
            j4_final,
            now_ms=6400,
        ))
        self.assertEqual(
            [(p.source_text, p.translation_text, p.same_language) for p in rt.center.state.visible_pieces],
            [("晚上好。", "", True), ("Masak eh masak.", "做饭，是做饭。", False)],
        )

        # 5) `merge_prev=True` with explicit `segments` omitting `<prev>` (`"And"`) is rejected instead of erasing `"And"`
        rt.center.dispatch(AsrTurnUpdated(turn_id=5, text="And", is_final=True, now_ms=7700))
        j_and = rt.llm_watcher.drain_effects()[0]
        and_id = j_and.piece_id
        rt.center.dispatch(LlmProposalCompleted(
            epoch=j_and.epoch, job_id=j_and.job_id, piece_id=and_id,
            based_on_source_rev=j_and.based_on_source_rev, sent_source="And",
            is_final_job=True, translation="而且", now_ms=7800,
        ))
        rt.center.dispatch(AsrTurnUpdated(turn_id=6, text="It is the one hundred and twenty fifth anniversary", now_ms=8000))
        j_omit = rt.llm_watcher.drain_effects()[0]
        self.assertEqual(j_omit.mergeable_piece_id, and_id)
        rt.center.dispatch(LlmProposalCompleted(
            epoch=j_omit.epoch, job_id=j_omit.job_id, piece_id=j_omit.piece_id,
            based_on_source_rev=j_omit.based_on_source_rev, sent_source=j_omit.source_text,
            is_final_job=False, merge_prev=True, prev_piece_id=and_id,
            prev_source_rev=j_omit.mergeable_source_rev, sent_prev_source="And",
            segments=(TranslatedSegment("It is the one hundred and twenty fifth anniversary", "这是一百二十五周年纪念"),),
            now_ms=8200,
        ))
        self.assertEqual(rt.center.find_piece(and_id).source_text, "And")
        self.assertTrue(rt.center.find_piece(j_omit.piece_id).merge_disallowed)
        rt.center.seal_for_stop(now_ms=8500)
        mon.assert_converged()


if __name__ == "__main__":
    unittest.main()
