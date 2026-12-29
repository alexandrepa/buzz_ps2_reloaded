#!/usr/bin/env python3
"""
refresh.py — the "2026 edition" pipeline around a judge LLM, without showing questions to the player.

    python3 tools/refresh/refresh.py batch  WORK [--size 45]          # WORK/judge/in_NN.json + WORK/judge/prompt.md
    (judge: each in_NN.json -> out_NN.json with prompts/judge.md; claude -p or sub-agents)
    python3 tools/refresh/refresh.py second WORK [--since 1995]       # WORK/judge2/: kept questions judged again
    python3 tools/refresh/refresh.py verify WORK [--size 30]          # WORK/verify/in_NN.json + prompt.md
    (verify: each in_NN.json -> out_NN.json with prompts/verify.md, an independent model)
    python3 tools/refresh/refresh.py decide WORK                      # WORK/edits.csv, WORK/decisions.json
    python3 tools/refresh/refresh.py report WORK                      # counts only (no question text)

WORK comes from extract.py (questions.jsonl, meta.json). A change is applied only when the verifier accepts it;
everything else keeps the original question. `decide` also lists the questions whose text changed (new voice
needed) in WORK/voice_todo.json. WORK holds game text and spoilers: keep it out of Git and away from the player.
"""
import argparse
import collections
import csv
import glob
import json
import os
import re
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
CHANGE = ('actualiser_reponse', 'rajeunir', 'remplacer')
ALLOWED = re.compile(r"^[A-Z0-9ÀÁÂÃÄÇÉÈÊËÍÎÏÑÓÔÖÙÚÛÜŸŒÆ '’\-,.?!:()&%°/\"+…]*$")
DEFAULTS = {'year': 2026, 'year_plus1': 2027, 'month_year': 'November 2026', 'date': '22 November 2026',
            'max_question': 100, 'max_answer': 24}
GAMES = {   # serial (+ language) -> prompt values
    'SCES-55386': {'game': 'Buzz! Le Plus Malin des Français', 'country': 'France', 'language_name': 'French',
                   'game_year': 2009,
                   'themes': {**{f'p0001s{i}': 'Musique' for i in range(1, 5)},
                              **{f'p0001s{i}': 'Télé et cinéma' for i in range(5, 9)},
                              **{f'p0001s{i}': 'Culture générale' for i in range(9, 13)},
                              **{f'p0001s{i}': 'Sport' for i in range(13, 17)},
                              **{f'p0001s{i}': 'Société et loisirs' for i in range(17, 21)}}},
}


def load(work):
    meta = json.load(open(os.path.join(work, 'meta.json'), encoding='utf-8'))
    qs = [json.loads(l) for l in open(os.path.join(work, 'questions.jsonl'), encoding='utf-8')]
    return meta, qs


def fill(template, meta):
    vals = dict(DEFAULTS)
    vals.update(GAMES.get(meta['serial'], {}))
    vals.update(meta.get('prompt', {}))
    return re.sub(r'\{(\w+)\}', lambda m: str(vals.get(m.group(1), m.group(0))), template)


def write_batches(work, stage, items, size, meta, template=None):
    d = os.path.join(work, stage)
    os.makedirs(d, exist_ok=True)
    for f in glob.glob(os.path.join(d, 'in_*.json')):
        os.remove(f)
    n = 0
    for i in range(0, len(items), size):
        with open(os.path.join(d, f'in_{n:02d}.json'), 'w', encoding='utf-8') as fh:
            json.dump(items[i:i + size], fh, ensure_ascii=False, indent=1)
        n += 1
    tpl = open(os.path.join(HERE, 'prompts', f'{template or stage}.md'), encoding='utf-8').read()
    with open(os.path.join(d, 'prompt.md'), 'w', encoding='utf-8') as fh:
        fh.write(fill(tpl, meta))
    print(f'{stage}: {len(items)} questions in {n} batches -> {d}/in_NN.json (+ prompt.md)')


def outputs(work, stage):
    """Results of a stage by id; for the judge, later passes (judge2/, judge3/ ...) override the first."""
    res = {}
    dirs = [stage] + (sorted(d for d in os.listdir(work) if re.fullmatch(r'judge\d+', d)) if stage == 'judge' else [])
    for f in [f for d in dirs for f in sorted(glob.glob(os.path.join(work, d, 'out_*.json')))]:
        for r in json.load(open(f, encoding='utf-8')):
            res[int(r['id'])] = r
    return res


def judge_items(meta, qs):
    themes = GAMES.get(meta['serial'], {}).get('themes', {})
    items = [{'id': q['id'], 'theme': themes.get(q['packs'][0].split('_')[0], ''),
              'rounds': sorted(set(q['rounds'])), 'picture': q['picture'], 'media': q.get('media', []), 'question': q['question'],
              'correct': q['correct'], 'wrong': q['wrong'], 'pack': q['packs'][0]} for q in qs if q['editable']]
    items.sort(key=lambda it: (int(re.sub(r'\D', '', it['pack'].split('_')[0]) or 0), it['id']))
    for it in items:
        del it['pack']
    return items


def cmd_batch(a):
    meta, qs = load(a.work)
    done = outputs(a.work, 'judge')             # already judged (e.g. results copied from a pilot): skipped
    write_batches(a.work, 'judge', [it for it in judge_items(meta, qs) if it['id'] not in done], a.size, meta)


def cmd_second(a):
    """Second opinion on the kept questions most likely to have aged: a first judge tends to keep too much. Kept
    (`garder`), text only (a picture or a video cannot be judged without seeing it), reference year >= --since;
    a stronger model judges them again with the same prompt in WORK/judge2/ (overrides judge/ for these ids)."""
    meta, qs = load(a.work)
    first = {}
    for f in sorted(glob.glob(os.path.join(a.work, 'judge', 'out_*.json'))):
        for r in json.load(open(f, encoding='utf-8')):
            first[int(r['id'])] = r
    done = {}
    for f in sorted(glob.glob(os.path.join(a.work, 'judge2', 'out_*.json'))):
        done.update((int(r['id']), r) for r in json.load(open(f, encoding='utf-8')))
    def aged(it):
        r = first.get(it['id']) or {}
        y = r.get('reference_year')
        return (r.get('verdict') == 'garder' and not it['picture'] and isinstance(y, int) and y >= a.since
                and it['id'] not in done)
    write_batches(a.work, 'judge2', [it for it in judge_items(meta, qs) if aged(it)], a.size, meta, 'judge')


def form_problems(new, meta, orig=()):
    vals = dict(DEFAULTS, **meta.get('prompt', {}))
    p = []
    texts = [new['question'], new['correct']] + list(new['wrong'])
    if len(new['wrong']) != 3:
        p.append('3 wrong answers')
    if len(new['question']) > vals['max_question']:
        p.append('question too long')
    if any(len(t) > vals['max_answer'] and t not in orig for t in texts[1:]):   # an original answer keeps its length
        p.append('answer too long')
    if any(not t.strip() for t in texts):
        p.append('empty text')
    if len({t.strip() for t in texts[1:]}) != 4:
        p.append('duplicate answers')
    for t in texts:
        if not ALLOWED.match(t):
            p.append('characters: ' + ''.join(sorted({c for c in t if not ALLOWED.match(c)})))
        try:
            t.encode(meta.get('encoding', 'cp1252'))
        except UnicodeEncodeError:
            p.append('not encodable')
    return p


def cmd_verify(a):
    meta, qs = load(a.work)
    by = {q['id']: q for q in qs}
    judged = outputs(a.work, 'judge')
    items = []
    for i, r in judged.items():
        if r['verdict'] in CHANGE and r.get('new'):
            n = r['new']
            n = {'question': n['question'].upper(), 'correct': n['correct'].upper(),
                 'wrong': [w.upper() for w in n['wrong']]}
            items.append({'id': i, 'kind': 'new', 'question': n['question'], 'correct': n['correct'],
                          'wrong': n['wrong']})
        elif r['verdict'] == 'garder' and r.get('time_sensitive'):
            q = by[i]
            items.append({'id': i, 'kind': 'kept', 'question': q['question'], 'correct': q['correct'],
                          'wrong': q['wrong']})
    done = outputs(a.work, 'verify')
    items = [it for it in items if it['id'] not in done]
    # the verifier does not see why: drop 'kind'
    write_batches(a.work, 'verify', [{k: v for k, v in it.items() if k != 'kind'} for it in items], a.size, meta)
    json.dump({it['id']: it['kind'] for it in items}, open(os.path.join(a.work, 'verify', 'kinds.json'), 'w'))


STOP = {'QUEL', 'QUELLE', 'QUELS', 'QUELLES', 'COMBIEN', 'COMMENT', 'DANS', 'POUR', 'AVEC', 'ÉTAIT', 'SONT',
        'CETTE', 'CELUI', 'CELLE', 'PREMIER', 'PREMIÈRE', 'ANNÉE', 'NOMME', 'APPELLE', "S'APPELLE", 'FAIT', 'PLUS',
        'DEPUIS', 'ENTRE', 'LEQUEL', 'LAQUELLE', 'LESQUELS', 'PARMI', 'AVAIT', 'SELON', 'APRÈS', 'AVANT', 'TOUS'}


def words(text):
    """Content words of a question (4+ letters, without the usual question words)."""
    return {w for w in re.findall(r"[A-ZÀ-Ÿ0-9]{4,}", text.upper()) if w not in STOP}


def dup(new, seen, known):
    """Same correct answer and half of the question's words shared with an accepted or original question."""
    w = words(new['question'])
    for corr, ws in list(seen) + known:
        if corr == new["correct"] and len(w & ws) >= max(2, len(w) / 2):
            return True
    return False


def cmd_decide(a):
    meta, qs = load(a.work)
    by = {q['id']: q for q in qs}
    judged, checked = outputs(a.work, 'judge'), outputs(a.work, 'verify')
    decisions, edits, voice = {}, [], []
    seen = {}       # accepted new texts: (correct answer, question words) -> id, to refuse near-duplicates
    known = {q['id']: (q['correct'], frozenset(words(q['question']))) for q in qs if q.get('correct')}
    for q in qs:
        i = q['id']
        d = {'id': i, 'editable': q['editable']}
        r = judged.get(i)
        if not q['editable']:
            d['status'] = 'non_editable'
        elif r is None:
            d['status'] = 'not_judged'
        elif r['verdict'] in CHANGE:
            n = r.get('new') or {}
            new = {'question': n.get('question', '').upper(), 'correct': n.get('correct', '').upper(),
                   'wrong': [w.upper() for w in n.get('wrong', [])]}
            if r['verdict'] == 'actualiser_reponse':
                new['question'] = q['question']
            prob = form_problems(new, meta, [q['correct']] + list(q['wrong']))
            v = checked.get(i)
            if prob:
                d['status'] = 'kept_form'
                d['problems'] = prob
            elif not v or not v.get('ok'):
                d['status'] = 'kept_unverified'
                d['problem'] = (v or {}).get('problem', 'not verified')
            elif dup(new, seen, [k for j, k in known.items() if j != i]):
                d['status'] = 'kept_duplicate'
            else:
                seen[(new['correct'], frozenset(words(new['question'])))] = i
                d['status'] = r['verdict']
                d['new'] = new
                text_changed = new['question'] != q['question']
                edits.append([i, new['question'] if text_changed else '', new['correct']] + new['wrong'])
                if text_changed:
                    voice.append({'id': i, 'text': new['question'], 'old_voice_seconds': q['voice_seconds']})
        elif r['verdict'] == 'garder':
            v = checked.get(i)
            d['status'] = 'kept' if not r.get('time_sensitive') else (
                'kept_checked' if v and v.get('ok') else 'kept_doubtful')
        else:
            d['status'] = 'uncertain'
        if r:
            d['verdict'] = r['verdict']
            d['reference_year'] = r.get('reference_year')
            d['time_sensitive'] = r.get('time_sensitive')
        decisions[i] = d
    with open(os.path.join(a.work, 'edits.csv'), 'w', encoding='utf-8', newline='') as fh:
        w = csv.writer(fh, delimiter=';', lineterminator='\n')
        w.writerow(['id', 'question', 'correct', 'wrong1', 'wrong2', 'wrong3'])
        w.writerows(edits)
    json.dump(decisions, open(os.path.join(a.work, 'decisions.json'), 'w', encoding='utf-8'),
              ensure_ascii=False, indent=1)
    json.dump(voice, open(os.path.join(a.work, 'voice_todo.json'), 'w', encoding='utf-8'), ensure_ascii=False, indent=1)
    print(f'{len(edits)} edits ({len(voice)} new voices) -> {a.work}/edits.csv')


def cmd_report(a):
    """Counts only: safe to show to the player."""
    meta, qs = load(a.work)
    dec = json.load(open(os.path.join(a.work, 'decisions.json'), encoding='utf-8'))
    st = collections.Counter(d['status'] for d in dec.values())
    verdicts = collections.Counter(d.get('verdict') for d in dec.values() if d.get('verdict'))
    years = collections.Counter((d.get('reference_year') or 0) // 5 * 5 for d in dec.values()
                                if d.get('reference_year'))
    voice = json.load(open(os.path.join(a.work, 'voice_todo.json'), encoding='utf-8'))
    lines = [f"# 2026 edition — {meta['serial']} ({meta.get('language', '')}), {meta.get('scope', '')}", '',
             f'Unique questions: {len(qs)} (editable {sum(q["editable"] for q in qs)})', '',
             '| Outcome | Count |', '|---|---|']
    labels = {'kept': 'kept (judged still current)', 'kept_checked': 'kept, verified up to date',
              'actualiser_reponse': 'answer updated', 'rajeunir': 'refreshed', 'remplacer': 'replaced',
              'kept_unverified': 'change rejected by the verifier (original kept)',
              'kept_form': 'change rejected (form, original kept)',
              'kept_duplicate': 'change rejected (duplicate, original kept)', 'kept_doubtful': 'kept, verification doubtful',
              'uncertain': 'uncertain (original kept)', 'non_editable': 'not editable (picture answers)',
              'not_judged': 'not judged'}
    for k, lab in labels.items():
        if st.get(k):
            lines.append(f'| {lab} | {st[k]} |')
    chk = os.path.join(a.work, 'voices', 'check.json')
    silent = sum(1 for r in json.load(open(chk)).values() if r.get('silence')) if os.path.exists(chk) else 0
    lines += ['', f'Voices redone: {len(voice)}' + (f' ({silent} of them silent after check)' if silent else ''), '', 'Judge verdicts: ' +
              ', '.join(f'{k} {v}' for k, v in verdicts.most_common()), '',
              'Reference years (5-year bins): ' +
              ', '.join(f'{y}–{y + 4}: {n}' for y, n in sorted(years.items()))]
    text = '\n'.join(lines) + '\n'
    open(os.path.join(a.work, 'report.md'), 'w', encoding='utf-8').write(text)
    print(text)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest='cmd', required=True)
    for name, fn, size in (('batch', cmd_batch, 45), ('second', cmd_second, 22), ('verify', cmd_verify, 30),
                           ('decide', cmd_decide, 0), ('report', cmd_report, 0)):
        p = sub.add_parser(name)
        p.add_argument('work')
        if size:
            p.add_argument('--size', type=int, default=size)
        if name == 'second':
            p.add_argument('--since', type=int, default=1995, help='reference years judged again (default 1995)')
        p.set_defaults(fn=fn)
    a = ap.parse_args()
    a.fn(a)


if __name__ == '__main__':
    main()
