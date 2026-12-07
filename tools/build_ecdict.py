#!/usr/bin/env python3
"""
Builds a compact memory-mapped block-compressed `.hdict` dictionary for HoverDict
from open-source ECDICT (https://github.com/skywind3000/ECDICT).

Usage:
  python tools/build_ecdict.py --compact --out build/dicts/ecdict.hdict  # ~100k core words (~6 MB)
  python tools/build_ecdict.py --full --out build/dicts/ecdict.hdict     # ~770k full ECDICT (~25 MB)
  python tools/build_ecdict.py --csv path/to/ecdict.csv --out dicts/ecdict.hdict
"""

import argparse
import csv
import io
import os
import sqlite3
import struct
import sys
import tempfile
import urllib.request
import zipfile
import zlib

SAMPLE_URL = "https://raw.githubusercontent.com/skywind3000/ECDICT/master/ecdict.mini.csv"
FULL_CSV_URL = "https://raw.githubusercontent.com/skywind3000/ECDICT/master/ecdict.csv"

TAG_MAP = {
    "zk": "中考",
    "gk": "高考",
    "cet4": "CET4",
    "cet6": "CET6",
    "ky": "考研",
    "toefl": "TOEFL",
    "ielts": "IELTS",
    "gre": "GRE",
}


def format_tags(tag_str: str, oxford: str) -> str:
    parts = []
    if tag_str:
        for tok in tag_str.split():
            mapped = TAG_MAP.get(tok.lower())
            if mapped and mapped not in parts:
                parts.append(mapped)
    if str(oxford).strip() == "1" and "Oxford" not in parts:
        parts.append("Oxford")
    return " · ".join(parts[:3])


def parse_lemma(exchange: str) -> str:
    if not exchange:
        return ""
    for part in exchange.split("/"):
        if part.startswith("0:") and len(part) > 2:
            return part[2:].strip()
    return ""


def clean_newlines(s: str) -> str:
    if not s:
        return ""
    return s.replace("\\n", "\n").replace("\r\n", "\n").replace("\r", "\n").strip()


def pack_str(s: str) -> bytes:
    b = s.encode("utf-8", errors="ignore")
    if len(b) > 65535:
        b = b[:65535]
    return struct.pack("<H", len(b)) + b


def download_file(url: str, dest: str) -> None:
    print(f"Downloading {url} ...")
    req = urllib.request.Request(url, headers={"User-Agent": "HoverDict-Builder/1.0"})
    with urllib.request.urlopen(req, timeout=60) as resp, open(dest, "wb") as f:
        total = int(resp.headers.get("Content-Length", "0") or "0")
        done = 0
        while True:
            chunk = resp.read(65536)
            if not chunk:
                break
            f.write(chunk)
            done += len(chunk)
            if total > 0:
                pct = (done * 100) // total
                print(f"\r  {done // 1024} / {total // 1024} KB ({pct}%)", end="", flush=True)
    print()


def load_from_csv(csv_path: str, compact: bool = False):
    entries = {}
    with open(csv_path, "r", encoding="utf-8-sig", newline="") as f:
        reader = csv.DictReader(f)
        for row in reader:
            word = (row.get("word") or "").strip()
            if not word:
                continue
            zh = clean_newlines(row.get("translation") or "")
            en = clean_newlines(row.get("definition") or "")
            if not zh and not en:
                continue
            if compact:
                has_meta = bool((row.get("tag") or "").strip() or
                                (row.get("collins") or "").strip() not in ("", "0") or
                                (row.get("oxford") or "").strip() == "1" or
                                (row.get("bnc") or "").strip() not in ("", "0") or
                                (row.get("frq") or "").strip() not in ("", "0"))
                if not has_meta and (" " in word or not zh):
                    continue
            key = word.lower()
            # Prefer entries that have Chinese translations if duplicate case variants exist
            if key in entries and entries[key][4] and not zh:
                continue
            phonetic = (row.get("phonetic") or "").strip()
            tags = format_tags(row.get("tag") or "", row.get("oxford") or "")
            lemma = parse_lemma(row.get("exchange") or "")
            entries[key] = (word, phonetic, tags, lemma, zh, en)
    return entries


def load_from_sqlite(db_path: str):
    entries = {}
    conn = sqlite3.connect(db_path)
    cur = conn.cursor()
    cur.execute("SELECT word, phonetic, definition, translation, tag, oxford, exchange FROM stardict")
    for word, phonetic, definition, translation, tag, oxford, exchange in cur:
        if not word:
            continue
        word = word.strip()
        zh = clean_newlines(translation or "")
        en = clean_newlines(definition or "")
        if not zh and not en:
            continue
        key = word.lower()
        if key in entries and entries[key][4] and not zh:
            continue
        entries[key] = (
            word,
            (phonetic or "").strip(),
            format_tags(tag or "", str(oxford or "")),
            parse_lemma(exchange or ""),
            zh,
            en,
        )
    conn.close()
    return entries


def write_hdict(entries: dict, out_path: str, dict_name: str = "ECDICT", target_block_size: int = 8192):
    os.makedirs(os.path.dirname(os.path.abspath(out_path)), exist_ok=True)
    sorted_keys = sorted(entries.keys(), key=lambda k: k.encode("utf-8"))
    print(f"Packing {len(sorted_keys):,} entries into {out_path} ...")

    key_pool = bytearray()
    index_entries = []  # (keyOffset, keyLen, blockIdx, offsetInBlock)
    compressed_blocks = []  # (compressedBytes, uncompressedSize)

    cur_block = bytearray()

    def flush_block():
        nonlocal cur_block
        if not cur_block:
            return
        comp = zlib.compress(bytes(cur_block), level=6)
        compressed_blocks.append((comp, len(cur_block)))
        cur_block = bytearray()

    for key in sorted_keys:
        word, phonetic, tags, lemma, zh, en = entries[key]
        rec = (
            pack_str(word)
            + pack_str(phonetic)
            + pack_str(tags)
            + pack_str(lemma)
            + pack_str(zh)
            + pack_str(en)
        )
        if cur_block and (len(cur_block) + len(rec) > target_block_size):
            flush_block()

        block_idx = len(compressed_blocks)
        off_in_block = len(cur_block)
        cur_block.extend(rec)

        kb = key.encode("utf-8")
        key_off = len(key_pool)
        key_pool.extend(kb)
        index_entries.append((key_off, len(kb), block_idx, off_in_block))

    flush_block()

    # Header layout matches C++ HdictHeader (56 bytes packed)
    # magic(8s) version(I) numEntries(I) numBlocks(I) blockSize(I)
    # indexOffset(Q) keyPoolOffset(Q) blockTableOffset(Q) nameOffset(Q)
    header_size = struct.calcsize("<8sIIIIQQQQ")
    name_bytes = pack_str(dict_name)
    name_offset = header_size
    index_offset = name_offset + len(name_bytes)
    index_size = len(index_entries) * 16
    key_pool_offset = index_offset + index_size
    block_table_offset = key_pool_offset + len(key_pool)
    block_table_size = len(compressed_blocks) * 16
    data_offset = block_table_offset + block_table_size

    header = struct.pack(
        "<8sIIIIQQQQ",
        b"HDICT001",
        1,
        len(index_entries),
        len(compressed_blocks),
        target_block_size,
        index_offset,
        key_pool_offset,
        block_table_offset,
        name_offset,
    )

    with open(out_path, "wb") as f:
        f.write(header)
        f.write(name_bytes)
        for key_off, key_len, block_idx, off_in_block in index_entries:
            f.write(struct.pack("<IIII", key_off, key_len, block_idx, off_in_block))
        f.write(key_pool)

        cur_off = data_offset
        for comp, uncomp_sz in compressed_blocks:
            f.write(struct.pack("<QII", cur_off, len(comp), uncomp_sz))
            cur_off += len(comp)

        for comp, _ in compressed_blocks:
            f.write(comp)

    size_mb = os.path.getsize(out_path) / (1024 * 1024)
    print(f"Done! Wrote {out_path} ({size_mb:.2f} MB, {len(compressed_blocks):,} blocks)")


def main():
    ap = argparse.ArgumentParser(description="Build HoverDict .hdict from ECDICT")
    group = ap.add_mutually_exclusive_group()
    group.add_argument("--full", action="store_true", help="Download full ECDICT (~770k words)")
    group.add_argument("--compact", action="store_true", help="Download ECDICT and pack ~100k core/frequency words")
    group.add_argument("--sample", action="store_true", help="Download tiny 53-word smoke-test sample")
    group.add_argument("--csv", type=str, help="Build from local ECDICT CSV file")
    group.add_argument("--sqlite", type=str, help="Build from local ECDICT SQLite file")
    ap.add_argument("--out", type=str, default="dicts/ecdict.hdict", help="Output .hdict path")
    ap.add_argument("--name", type=str, default="ECDICT", help="Display name of dictionary")
    args = ap.parse_args()

    with tempfile.TemporaryDirectory() as tmp:
        if args.csv:
            entries = load_from_csv(args.csv, compact=False)
        elif args.sqlite:
            entries = load_from_sqlite(args.sqlite)
        elif args.sample:
            csv_path = os.path.join(tmp, "ecdict.mini.csv")
            download_file(SAMPLE_URL, csv_path)
            entries = load_from_csv(csv_path, compact=False)
        else:
            csv_path = os.path.join(tmp, "ecdict.csv")
            download_file(FULL_CSV_URL, csv_path)
            entries = load_from_csv(csv_path, compact=args.compact)

    write_hdict(entries, args.out, dict_name=args.name)


if __name__ == "__main__":
    main()
