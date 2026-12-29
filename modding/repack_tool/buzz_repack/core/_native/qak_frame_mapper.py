#!/usr/bin/env python3
"""
QAK → RSV Frame Mapper

Parses all QAK/HDR/HST files from FRAROUND.PAK to build a complete mapping
between quiz questions and their associated frame indices in pics002.rsv.

Chain: QAK Section 1 (question) → Section 2 (mapping) → Section 0 (resource)
  - Section 1[q].resource_index → Section 2[i].s0_index → Section 0[j].frame_index

Usage:
    python3 qak_frame_mapper.py --rounds-dir <extracted_rounds_dir> [--output mapping.json]
    python3 qak_frame_mapper.py --fraround <FRAROUND.PAK> [--output mapping.json]
    python3 qak_frame_mapper.py --fraround <FRAROUND.PAK> --search "ARRACHÉ"
"""

import argparse
import heapq
import json
import os
import re
import struct
import sys
import tempfile
import zipfile
from dataclasses import dataclass, field
from typing import Any, Dict, List, Optional, Tuple


# ──────────────────────────────────────────────────────────────────────────────
# Subject mapping
# ──────────────────────────────────────────────────────────────────────────────

SUBJECT_MAP = {
    1:  ("SUBJECT_P50ROCKCLASSICS",    "Classiques du Rock",          "Musique"),
    2:  ("SUBJECT_P50DIPMUSIC",        "Pot-Pourri Musique",          "Musique"),
    3:  ("SUBJECT_P50GOLDENOLDIES",    "Tubes du Grenier",            "Musique"),
    4:  ("SUBJECT_P50DANCEANTHEMS",    "Dancefloor",                  "Musique"),
    5:  ("SUBJECT_P51KIDSSTUFF",       "Jeunesse",                    "Ciné & Télé"),
    6:  ("SUBJECT_P51DIPMOVIESTV",     "Pot-Pourri Ciné & Télé",      "Ciné & Télé"),
    7:  ("SUBJECT_P51TVDRAMA",         "Séries Télé",                 "Ciné & Télé"),
    8:  ("SUBJECT_P51COUNTRYCINEMA",   "Cinéma Français",             "Ciné & Télé"),
    9:  ("SUBJECT_P52DIPKNOWLEDGE",    "Pot-Pourri Culture",          "Culture"),
    10: ("SUBJECT_P52PEOPLEEVENTS",    "Personnalités & Évènements",  "Culture"),
    11: ("SUBJECT_P52AROUNDCOUNTRY",   "Autour de la France",         "Culture"),
    12: ("SUBJECT_P52POPULARARTS",     "Art & Culture",               "Culture"),
    13: ("SUBJECT_P53SPORTSSTARS",     "Stars du Sport",              "Sport"),
    14: ("SUBJECT_P53TEAMSPORTS",      "Sports d'Équipe",             "Sport"),
    15: ("SUBJECT_P53DIPSPORT",        "Pot-Pourri Sport",            "Sport"),
    16: ("SUBJECT_P53MOTORSPORT",      "Sports Mécaniques",           "Sport"),
    17: ("SUBJECT_P54FASHIONDESIGN",   "Mode & Design",               "Mode de Vie"),
    18: ("SUBJECT_P54TOYSANDGAMES",    "Jeux & Jouets",               "Mode de Vie"),
    19: ("SUBJECT_P54DIPLIFESTYLE",    "Pot-Pourri Mode de Vie",      "Mode de Vie"),
    20: ("SUBJECT_P54FOODANDDRINK",    "Cuisine & Boissons",          "Mode de Vie"),
}

ROUND_BLOCKS = {
    "stoptheclock":   6,
    "fastestfinger":  6,
    "pointbuilder":   6,
    "finalcountdown": 6,
    "passthebomb":    6,
    "piefight":       6,
    "highstakes":     6,
    "pointstealer":   2,
    "allthatapply":   5,
}

# Rounds that have flag=1 questions with media resources
MEDIA_ROUNDS = {"pointbuilder", "fastestfinger", "highstakes"}


# ──────────────────────────────────────────────────────────────────────────────
# Huffman decompression
# ──────────────────────────────────────────────────────────────────────────────

@dataclass
class HuffmanNode:
    symbol: Optional[int] = None
    freq: int = 0
    left: Optional['HuffmanNode'] = None
    right: Optional['HuffmanNode'] = None
    seq: int = 0

    def __lt__(self, other):
        if self.freq != other.freq:
            return self.freq < other.freq
        return self.seq < other.seq

    def is_leaf(self) -> bool:
        return self.left is None and self.right is None


def parse_hdr(data: bytes) -> Tuple[List[Tuple[int, int]], int]:
    if data[0:2] != b'\x00\xff':
        raise ValueError(f"Invalid HDR start marker: {data[0:2].hex()}")
    num_blocks = struct.unpack('>I', data[2:6])[0]
    end_idx = -1
    for i in range(10, len(data) - 1):
        if data[i:i + 2] == b'\x00\xfe' and (i - 10) % 6 == 0:
            if i + 2 >= len(data):
                end_idx = i
                break
    if end_idx == -1:
        raise ValueError("Could not find HDR end marker")
    entries = []
    off = 10
    while off < end_idx:
        sym = struct.unpack('<H', data[off:off + 2])[0]
        frq = struct.unpack('>I', data[off + 2:off + 6])[0]
        entries.append((sym, frq))
        off += 6
    return entries, num_blocks


def build_huffman_tree(entries):
    heap = []
    seq = 0
    for sym, frq in entries:
        heapq.heappush(heap, HuffmanNode(symbol=sym, freq=frq, seq=seq))
        seq += 1
    while len(heap) > 1:
        left = heapq.heappop(heap)
        right = heapq.heappop(heap)
        heapq.heappush(heap, HuffmanNode(freq=left.freq + right.freq,
                                          left=left, right=right, seq=seq))
        seq += 1
    return heap[0]


def decompress_hst(data, tree):
    blocks = []
    current = []
    node = tree
    byte_idx = 0
    while byte_idx < len(data):
        byte_val = data[byte_idx]
        for bit_pos in range(7, -1, -1):
            bit = (byte_val >> bit_pos) & 1
            node = node.right if bit else node.left
            if node is None:
                raise ValueError(f"Invalid Huffman path at byte {byte_idx}")
            if node.is_leaf():
                if node.symbol == 0xFEFE:
                    blocks.append(current)
                    current = []
                    node = tree
                    byte_idx += 1
                    break
                current.append(node.symbol)
                node = tree
        else:
            byte_idx += 1
    if current:
        blocks.append(current)
    return blocks


def symbols_to_text(symbols):
    if symbols and symbols[0] == 0xFEFF:
        symbols = symbols[1:]
    return ''.join(chr(s) for s in symbols)


# ──────────────────────────────────────────────────────────────────────────────
# QAK parsing — full section extraction
# ──────────────────────────────────────────────────────────────────────────────

def parse_qak_sections(data: bytes) -> dict:
    """Parse QAK file and return all relevant sections."""
    # Section index table at 0x17C, 11 entries × 8 bytes
    sections = {}
    for i in range(11):
        off = 0x17C + i * 8
        ptr = struct.unpack('<I', data[off:off+4])[0]
        count = struct.unpack('<H', data[off+4:off+6])[0]
        sec_type = struct.unpack('<H', data[off+6:off+8])[0]
        sections[sec_type] = {'ptr': ptr, 'count': count}

    result = {}

    # Section 0: Resources (16 bytes/entry)
    if 0 in sections and sections[0]['count'] > 0:
        s0 = []
        ptr = sections[0]['ptr']
        for i in range(sections[0]['count']):
            off = ptr + i * 16
            if off + 16 > len(data):
                break
            res_id_1 = struct.unpack('<I', data[off:off+4])[0]
            res_id_2 = struct.unpack('<I', data[off+4:off+8])[0]
            reserved = struct.unpack('<H', data[off+8:off+10])[0]
            frame_index = struct.unpack('<H', data[off+10:off+12])[0]
            res_type = data[off+12]
            sub = data[off+13]
            aspect = data[off+14]
            flag = data[off+15]
            s0.append({
                'resource_id': res_id_1,
                'frame_index': frame_index,
                'resource_type': res_type,  # 1=wave, 2=video, 3=picture
                'sub': sub,
            })
        result['section0'] = s0

    # Section 1: Questions (36 bytes/entry)
    if 1 in sections and sections[1]['count'] > 0:
        s1 = []
        ptr = sections[1]['ptr']
        for i in range(sections[1]['count']):
            off = ptr + i * 36
            if off + 36 > len(data):
                break
            hst_byte_offset = struct.unpack('<I', data[off:off+4])[0]
            speech_id = struct.unpack('<H', data[off+8:off+10])[0]
            s6_index = struct.unpack('<H', data[off+12:off+14])[0]
            resource_index = struct.unpack('<H', data[off+14:off+16])[0]
            question_x2 = struct.unpack('<H', data[off+16:off+18])[0]
            question_seq = struct.unpack('<H', data[off+18:off+20])[0]
            sequential_id = struct.unpack('<I', data[off+24:off+28])[0]
            res_type = data[off+29]
            res_subtype = data[off+30]
            aspect = data[off+31]
            flag = data[off+32]
            s1.append({
                'hst_byte_offset': hst_byte_offset,
                'speech_id': speech_id,
                'resource_index': resource_index,
                'question_seq': question_seq,
                'resource_type': res_type,
                'resource_subtype': res_subtype,
                'flag': flag,
            })
        result['section1'] = s1

    # Section 2: VGP Resources / Mapping (4 bytes/entry)
    if 2 in sections and sections[2]['count'] > 0:
        s2 = []
        ptr = sections[2]['ptr']
        for i in range(sections[2]['count']):
            off = ptr + i * 4
            if off + 4 > len(data):
                break
            s0_index = struct.unpack('<H', data[off:off+2])[0]
            typ = struct.unpack('<H', data[off+2:off+4])[0]
            s2.append({
                's0_index': s0_index,
                'type': typ,
            })
        result['section2'] = s2

    return result


def resolve_question_frame(sections: dict, question_idx: int) -> Optional[int]:
    """
    Resolve the RSV frame index for a question.
    Chain: S1[q].resource_index → S2[i].s0_index → S0[j].frame_index
    Returns frame index or None if no picture resource.
    """
    s1 = sections.get('section1', [])
    s2 = sections.get('section2', [])
    s0 = sections.get('section0', [])

    if question_idx >= len(s1):
        return None

    q = s1[question_idx]
    if q['flag'] != 1:
        return None  # text-only question, no media

    res_idx = q['resource_index']
    if res_idx == 0xFFFF or res_idx >= len(s2):
        return None

    s2_entry = s2[res_idx]
    s0_idx = s2_entry['s0_index']
    if s0_idx >= len(s0):
        return None

    s0_entry = s0[s0_idx]
    if s0_entry['resource_type'] != 3:  # not a picture
        return None

    return s0_entry['frame_index']


# ──────────────────────────────────────────────────────────────────────────────
# Main mapping logic
# ──────────────────────────────────────────────────────────────────────────────

def build_mapping(rounds_dir: str) -> List[dict]:
    """
    Build complete mapping of questions to RSV frame indices.

    Returns list of dicts with keys:
        subject, subject_name, chain, round_type, question_idx,
        question_text, intro_text, correct_answer, wrong1, wrong2, wrong3,
        frame_index, resource_type, speech_id
    """
    pattern = re.compile(r'^p0001s(\d+)_([a-z]+)\.hdr$')
    results = []

    # Discover all packs
    files = os.listdir(rounds_dir)
    packs = {}
    for fname in files:
        m = pattern.match(fname)
        if not m:
            continue
        snum = int(m.group(1))
        rtype = m.group(2)
        if rtype not in ROUND_BLOCKS:
            continue
        base = os.path.join(rounds_dir, fname[:-4])
        if os.path.exists(base + '.hst') and os.path.exists(base + '.qak'):
            packs.setdefault(snum, {})[rtype] = base

    for snum in sorted(packs.keys()):
        subject_key, subject_name, chain = SUBJECT_MAP.get(
            snum, (f"s{snum}", f"Unknown s{snum}", "Unknown"))

        for rtype in sorted(packs[snum].keys()):
            base = packs[snum][rtype]
            bpq = ROUND_BLOCKS[rtype]

            try:
                with open(base + '.hdr', 'rb') as f:
                    hdr_data = f.read()
                with open(base + '.hst', 'rb') as f:
                    hst_data = f.read()
                with open(base + '.qak', 'rb') as f:
                    qak_data = f.read()

                entries, num_blocks = parse_hdr(hdr_data)
                tree = build_huffman_tree(entries)
                blocks = decompress_hst(hst_data, tree)
                sections = parse_qak_sections(qak_data)

                num_questions = len(sections.get('section1', []))

                for qi in range(num_questions):
                    base_block = qi * bpq
                    if base_block + bpq > len(blocks):
                        break

                    texts = [symbols_to_text(blocks[base_block + i]) for i in range(bpq)]

                    # Resolve frame index
                    frame_idx = resolve_question_frame(sections, qi)
                    q_entry = sections['section1'][qi]

                    entry = {
                        'subject': f"s{snum}",
                        'subject_name': subject_name,
                        'chain': chain,
                        'round_type': rtype,
                        'question_idx': qi,
                        'question_text': texts[0],
                        'frame_index': frame_idx,
                        'resource_type': q_entry['resource_type'],
                        'resource_subtype': q_entry['resource_subtype'],
                        'flag': q_entry['flag'],
                        'speech_id': q_entry['speech_id'],
                    }

                    if bpq == 6:
                        entry['intro'] = texts[1]
                        entry['correct'] = texts[2]
                        entry['wrong1'] = texts[3]
                        entry['wrong2'] = texts[4]
                        entry['wrong3'] = texts[5]
                    elif bpq == 5:
                        entry['intro'] = ''
                        entry['correct'] = texts[1]
                        entry['wrong1'] = texts[2]
                        entry['wrong2'] = texts[3]
                        entry['wrong3'] = texts[4]
                    elif bpq == 2:
                        entry['intro'] = texts[1]
                        entry['correct'] = ''
                        entry['wrong1'] = ''
                        entry['wrong2'] = ''
                        entry['wrong3'] = ''

                    results.append(entry)

            except Exception as e:
                print(f"  ERROR s{snum} {rtype}: {e}", file=sys.stderr)

    return results


def print_frame_summary(mapping: List[dict]):
    """Print summary of frame usage."""
    # Questions with pictures
    picture_qs = [m for m in mapping if m['frame_index'] is not None]
    all_frames = set(m['frame_index'] for m in picture_qs)

    print(f"\n{'='*70}")
    print(f"SUMMARY OF THE QUESTION → RSV FRAME MAPPING")
    print(f"{'='*70}")
    print(f"Total questions:           {len(mapping)}")
    print(f"Questions with picture:   {len(picture_qs)}")
    print(f"Questions without picture:{len(mapping) - len(picture_qs)}")
    print(f"Referenced RSV frames:    {len(all_frames)}")
    print(f"Frame range:              {min(all_frames)} - {max(all_frames)}")

    # Frame usage distribution
    frame_usage = {}
    for m in picture_qs:
        f = m['frame_index']
        frame_usage.setdefault(f, []).append(m)

    print(f"\n--- Frame usage distribution ---")
    usage_counts = {}
    for f, qs in frame_usage.items():
        n = len(qs)
        usage_counts.setdefault(n, 0)
        usage_counts[n] += 1

    for n in sorted(usage_counts.keys()):
        print(f"  {usage_counts[n]:4d} frames used by {n} question(s)")

    # Frames NOT referenced by any question (in range 1..max)
    max_frame = max(all_frames)
    unreferenced = set(range(1, max_frame + 1)) - all_frames
    print(f"\n  Unreferenced frames (1..{max_frame}): {len(unreferenced)}")

    # By round type
    print(f"\n--- By round type ---")
    by_round = {}
    for m in picture_qs:
        by_round.setdefault(m['round_type'], []).append(m)
    for rt in sorted(by_round.keys()):
        frames = set(m['frame_index'] for m in by_round[rt])
        print(f"  {rt:20s}: {len(by_round[rt]):4d} questions, {len(frames):4d} unique frames")

    # By subject
    print(f"\n--- By subject (questions with picture) ---")
    by_subject = {}
    for m in picture_qs:
        by_subject.setdefault(m['subject'], []).append(m)
    for s in sorted(by_subject.keys(), key=lambda x: int(x[1:])):
        frames = set(m['frame_index'] for m in by_subject[s])
        name = by_subject[s][0]['subject_name']
        print(f"  {s:4s} {name:35s}: {len(by_subject[s]):3d} qs, frames {min(frames)}-{max(frames)}")


def search_questions(mapping: List[dict], query: str):
    """Search questions by text content."""
    query_upper = query.upper()
    results = []
    for m in mapping:
        if query_upper in m['question_text'].upper():
            results.append(m)
        elif query_upper in m.get('correct', '').upper():
            results.append(m)
        elif query_upper in m.get('intro', '').upper():
            results.append(m)
    return results


def main():
    parser = argparse.ArgumentParser(description="Map QAK questions to RSV frame indices")
    parser.add_argument("--rounds-dir", help="Directory containing p0001sN_*.{hdr,hst,qak}")
    parser.add_argument("--fraround", help="Path to FRAROUND.PAK (will extract automatically)")
    parser.add_argument("--output", "-o", help="Output JSON file path")
    parser.add_argument("--search", "-s", help="Search for questions containing this text")
    parser.add_argument("--frame", "-f", type=int, help="Show questions using this frame index")
    parser.add_argument("--summary", action="store_true", default=True,
                        help="Print summary (default: true)")
    args = parser.parse_args()

    # Determine rounds directory
    rounds_dir = args.rounds_dir
    tmp_dir = None

    if args.fraround:
        tmp_dir = tempfile.mkdtemp(prefix="fraround_")
        print(f"Extracting {args.fraround}...")
        with zipfile.ZipFile(args.fraround, 'r') as z:
            z.extractall(tmp_dir)
        rounds_dir = os.path.join(tmp_dir, "BOB", "SK_FRA", "Rounds", "FRA")
        if not os.path.isdir(rounds_dir):
            # Try alternate paths
            for root, dirs, files in os.walk(tmp_dir):
                if any(f.endswith('.qak') for f in files):
                    rounds_dir = root
                    break

    if not rounds_dir or not os.path.isdir(rounds_dir):
        print("Error: provide --rounds-dir or --fraround", file=sys.stderr)
        sys.exit(1)

    print(f"Parsing QAK files from: {rounds_dir}")
    mapping = build_mapping(rounds_dir)
    print(f"Parsed {len(mapping)} questions total")

    if args.summary:
        print_frame_summary(mapping)

    if args.search:
        print(f"\n{'='*70}")
        print(f"SEARCH: '{args.search}'")
        print(f"{'='*70}")
        results = search_questions(mapping, args.search)
        for r in results:
            frame_str = f"frame {r['frame_index']}" if r['frame_index'] is not None else "no picture"
            print(f"\n  [{r['subject']}] {r['round_type']} Q{r['question_idx']}")
            print(f"  Question: {r['question_text']}")
            if r.get('correct'):
                print(f"  Answer:    {r['correct']}")
            print(f"  Frame:    {frame_str}")
            if r.get('intro'):
                print(f"  Intro:    {r['intro'][:80]}...")

    if args.frame is not None:
        print(f"\n{'='*70}")
        print(f"QUESTIONS USING FRAME {args.frame}")
        print(f"{'='*70}")
        for m in mapping:
            if m['frame_index'] == args.frame:
                print(f"\n  [{m['subject']}] {m['round_type']} Q{m['question_idx']}")
                print(f"  Question: {m['question_text']}")
                if m.get('correct'):
                    print(f"  Answer:    {m['correct']}")

    if args.output:
        with open(args.output, 'w', encoding='utf-8') as f:
            json.dump(mapping, f, ensure_ascii=False, indent=2)
        print(f"\nMapping saved to {args.output}")

    # Cleanup
    if tmp_dir:
        import shutil
        shutil.rmtree(tmp_dir, ignore_errors=True)


if __name__ == "__main__":
    main()
