#!/usr/bin/env python3
"""
editions.py — Which Buzz! disc is this? Edition definitions (editions/<family>/*.yaml) and auto-detection.

Every disc-specific fact the tools need (PAK paths, folder of the round packs, QAK variant, .adt encoding,
game structure, what the content builder may do) lives in one YAML file per edition, named after the
serial: editions/le-plus-malin/SCES-55386.yaml, editions/schools-quiz/SCES-55213.yaml... The edition of an ISO is found from the ELF
named by SYSTEM.CNF (BOOT2 = cdrom0:\\SCES_553.86;1 -> serial SCES-55386).

Library:
    ed = editions.detect(iso_path)          # or editions.get('SCES-55213'), editions.resolve(iso, forced)
    ed.pak('rounds')                         # 'FRA/FRAROUND.PAK'
    ed.rounds_prefix, ed.qak_sections, ed.adt_encoding, ed.feature('hidden_modes')

CLI:
    python3 tools/editions.py list
    python3 tools/editions.py detect ISO
    python3 tools/editions.py probe ISO [--out new.yaml]   # unknown disc: find the PAKs, test the codecs,
                                                            # propose an edition YAML (see CONTRIBUTING.md)
"""
import argparse
import os
import re
import struct
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, '..'))
EDITIONS_DIR = os.path.join(ROOT, 'editions')
SECTOR = 2048

ROLES = ('rounds', 'speech', 'clips', 'media', 'scripts')
FEATURES = ('channels', 'themes', 'pictures', 'sounds', 'videos', 'pointstealer', 'voices', 'game_plans',
            'hidden_modes', 'edit_packs')


class EditionError(Exception):
    pass


class Edition:
    """One edition definition (a parsed editions/<family>/<serial>.yaml), seen in one of its languages.

    A disc may hold several languages (`languages:` in the YAML, e.g. SCES-55388 Spanish + Portuguese, chosen
    by the player at start-up): each language has its own rounds / speech / media PAKs, folder of the packs,
    string table, voice and generated texts, while the other keys (scripts, clips, structure, features) are
    shared. The first language is the default; `ed.for_language('pt')` gives the same edition in another one.
    A single-language file (no `languages:`) is one language, `language:`."""

    LANGUAGE_KEYS = ('name', 'lang_code', 'paks', 'rounds_prefix', 'string_table', 'tts_voice', 'texts', 'features')

    def __init__(self, data, path=None, language=None):
        self.raw = data
        self.path = path
        langs = data.get('languages') or {}
        for code in langs:
            if not isinstance(code, str):
                raise EditionError(f'{path}: languages: key {code!r} is not a language code (quote it: "no", "on"...)')
        self.languages = list(langs) or [data.get('language', '')]
        self.multilingual = len(langs) > 1
        if language in (None, ''):
            language = self.languages[0]
        if language not in self.languages:
            raise EditionError(f"{data.get('serial', path)}: no language {language!r} on this disc "
                               f"(languages: {', '.join(self.languages)})")
        if langs:
            lang = langs[language] or {}
            for key in lang:
                if key not in self.LANGUAGE_KEYS:
                    raise EditionError(f'{path}: languages.{language}.{key}: unknown key '
                                       f'(per-language keys: {", ".join(self.LANGUAGE_KEYS)})')
            data = dict(data)
            data.pop('languages')
            for key, value in lang.items():
                if isinstance(value, dict) and isinstance(data.get(key), dict):
                    data[key] = {**data[key], **value}          # paks, texts, features: shared + own
                else:
                    data[key] = value
            data['language'] = language
        self.data = data
        for key in ('serial', 'name', 'elf', 'paks', 'rounds_prefix', 'text', 'structure', 'features'):
            if key not in data:
                raise EditionError(f'{path}: missing key {key!r}' + (f' (language {language})' if langs else ''))
        self.serial = data['serial']
        self.name = data['name']
        self.elf = data['elf']
        self.lang_code = data.get('lang_code', '')
        self.language = data.get('language', '')
        self.rounds_prefix = data['rounds_prefix']
        self.string_table = data.get('string_table', self.rounds_prefix + 'default')
        self.qak_sections = int(data['text'].get('qak_sections', 11))
        self.adt_encoding = data['text'].get('adt_encoding', 'cp1252')
        self.structure = data['structure']
        self.features = data['features']
        self.unpack = list(data.get('unpack') or [r for r in ROLES if r != 'scripts' and r in data['paks']])

    def for_language(self, language):
        """The same edition in LANGUAGE (one of self.languages)."""
        return Edition(self.raw, self.path, language)

    def all_languages(self):
        """This edition in each of its languages (the current one first)."""
        return [self] + [self.for_language(code) for code in self.languages if code != self.language]

    def text(self, key, default=None):
        """A text the content builder generates in the disc's language (edition `texts:`)."""
        return (self.data.get('texts') or {}).get(key, default)

    def __repr__(self):
        return f'<Edition {self.serial} {self.name}>'

    def pak(self, role):
        """Disc path of the PAK playing ROLE (rounds, speech, clips, media, scripts)."""
        try:
            return self.data['paks'][role]
        except KeyError:
            raise EditionError(f'{self.serial}: no {role!r} PAK in {self.path}') from None

    @staticmethod
    def pak_key(path):
        """Short name of a PAK (file stem, upper case): FRA/FRAROUND.PAK -> FRAROUND."""
        return os.path.splitext(os.path.basename(path))[0].upper()

    def key(self, role):
        return self.pak_key(self.pak(role))

    def roles(self):
        return {r: p for r, p in self.data['paks'].items()}

    def feature(self, name):
        return bool(self.features.get(name))

    def require(self, name, what=None):
        """Raise a clear error when the content asks for something this edition does not describe."""
        if not self.feature(name):
            can = ', '.join(f for f in FEATURES if self.feature(f)) or 'nothing'
            raise EditionError(f'{what or name}: not supported for {self.serial} ({self.name}); this edition '
                               f'supports: {can} (see {os.path.relpath(self.path or EDITIONS_DIR, ROOT)})')

    def pack_kind(self, pack):
        """(kind, {'blocks': n, 'roles': [...]}) of a round pack, from structure.rounds (round file -> kind)
        and structure.pack_kinds; (None, None) when the pack name matches no known round."""
        name = pack.rsplit('/', 1)[-1]
        rounds = self.structure.get('rounds') or {}
        for rnd in sorted(rounds, key=len, reverse=True):
            if name.endswith('_' + rnd):
                kind = rounds[rnd]
                return kind, (self.structure.get('pack_kinds') or {}).get(kind)
        return None, None


def _load_yaml(path):
    import yaml
    with open(path, encoding='utf-8') as fh:
        return yaml.safe_load(fh)


def all_editions():
    eds = []
    for p in _edition_files():
        eds.append(Edition(_load_yaml(p), p))
    return eds


def _edition_files():
    """editions/<family>/<SERIAL>.yaml (one folder per game family), or editions/<family>/<SERIAL>.yaml"""
    out = []
    for d in [EDITIONS_DIR] + sorted(os.path.join(EDITIONS_DIR, f) for f in os.listdir(EDITIONS_DIR)
                                     if os.path.isdir(os.path.join(EDITIONS_DIR, f))):
        out += [os.path.join(d, fn) for fn in sorted(os.listdir(d)) if re.match(r'^[A-Z]{4}-\d{5}\.yaml$', fn)]
    return out


def get(serial, language=None):
    serial = serial.upper().replace('_', '-').replace('.', '')
    p = next((f for f in _edition_files() if os.path.basename(f) == serial + '.yaml'), None)
    if p is None:
        known = ', '.join(e.serial for e in all_editions())
        raise EditionError(f'unknown edition {serial} (known: {known}); see CONTRIBUTING.md to add one')
    return Edition(_load_yaml(p), p, language)


# ---------------------------------------------------------------------------- ISO9660 (read only)

def iso_root(f):
    f.seek(16 * SECTOR)
    pvd = f.read(SECTOR)
    if pvd[0] != 1 or pvd[1:6] != b'CD001':
        raise EditionError('not an ISO9660 image')
    return (struct.unpack('<I', pvd[158:162])[0], struct.unpack('<I', pvd[166:170])[0],
            pvd[40:72].decode('ascii', 'replace').strip())


def iso_dir(f, lba, size):
    f.seek(lba * SECTOR)
    data = f.read(size)
    pos, out = 0, []
    while pos < len(data):
        ln = data[pos]
        if ln == 0:
            pos = (pos // SECTOR + 1) * SECTOR
            continue
        rec = data[pos:pos + ln]
        name = rec[33:33 + rec[32]].decode('ascii', 'replace').split(';')[0]
        if name not in ('\x00', '\x01'):
            out.append((name, struct.unpack('<I', rec[2:6])[0], struct.unpack('<I', rec[10:14])[0],
                        bool(rec[25] & 2)))
        pos += ln
    return out


def iso_walk(f):
    """Every file of the ISO: [(path, lba, size)]."""
    lba, size, _ = iso_root(f)
    out, todo = [], [('', lba, size)]
    while todo:
        base, lba, size = todo.pop()
        for name, elba, esize, is_dir in iso_dir(f, lba, size):
            p = base + name
            if is_dir:
                todo.append((p + '/', elba, esize))
            else:
                out.append((p, elba, esize))
    return sorted(out)


def iso_read(f, path):
    for p, lba, size in iso_walk(f):
        if p.upper() == path.upper():
            f.seek(lba * SECTOR)
            return f.read(size)
    raise FileNotFoundError(path)


def pak_names(f, lba, size):
    """File names of a PAK (zip) read from its central directory only."""
    f.seek(lba * SECTOR + size - 22)
    eocd = f.read(22)
    if eocd[:4] != b'PK\x05\x06':
        return []
    cd_size, cd_off = struct.unpack_from('<II', eocd, 12)
    f.seek(lba * SECTOR + cd_off)
    cd = f.read(cd_size)
    names, pos = [], 0
    while cd[pos:pos + 4] == b'PK\x01\x02':
        nlen, elen, clen = struct.unpack_from('<HHH', cd, pos + 28)
        names.append(cd[pos + 46:pos + 46 + nlen].decode('ascii', 'replace'))
        pos += 46 + nlen + elen + clen
    return names


def boot_elf(iso_path):
    """ELF named by SYSTEM.CNF (e.g. 'SCES_553.86')."""
    with open(iso_path, 'rb') as f:
        cnf = iso_read(f, 'SYSTEM.CNF').decode('ascii', 'replace')
    m = re.search(r'BOOT2\s*=\s*cdrom0:\\?([^;\r\n]+)', cnf)
    if not m:
        raise EditionError(f'{iso_path}: no BOOT2 line in SYSTEM.CNF')
    return m.group(1).strip().lstrip('\\')


def serial_of_elf(elf):
    """SCES_553.86 -> SCES-55386."""
    return elf.replace('_', '-').replace('.', '').upper()


def detect(iso_path, language=None):
    elf = boot_elf(iso_path)
    for ed in all_editions():
        if ed.elf.upper() == elf.upper():
            return ed.for_language(language) if language else ed
    raise EditionError(f'{iso_path}: unknown edition (boots {elf}, serial {serial_of_elf(elf)}). '
                       f'Run `python3 tools/editions.py probe ISO` and see CONTRIBUTING.md, or force one with '
                       f'--edition / `edition:`')


def resolve(iso_path, forced=None, language=None):
    """The forced edition (serial) if given, else the detected one; in LANGUAGE (default: the first)."""
    return get(forced, language) if forced else detect(iso_path, language)


# ---------------------------------------------------------------------------- probe

def probe(iso_path, out=None):
    """Survey an unknown disc and propose an edition YAML (one block per language when the disc holds
    several rounds PAKs, e.g. ESP/ESPROUND.PAK + PRT/PRTROUND.PAK)."""
    sys.path.insert(0, HERE)
    import buzz_iso_tool as T
    elf = boot_elf(iso_path)
    serial = serial_of_elf(elf)
    with open(iso_path, 'rb') as f:
        _, _, volume = iso_root(f)
        files = iso_walk(f)
        paks = [(p, lba, size) for p, lba, size in files if p.upper().endswith('.PAK')]
        print(f'{iso_path}\n  boots {elf} -> serial {serial}, volume {volume!r}, {len(files)} files, {len(paks)} PAKs')
        known = [e for e in all_editions() if e.elf.upper() == elf.upper()]
        if known:
            print(f'  already known: {known[0].path}')
        shared, rounds, speech = {}, [], []
        for p, lba, size in paks:
            stem = os.path.splitext(os.path.basename(p))[0].upper()
            if stem.endswith('ROUND'):
                rounds.append((p, lba, size))
            elif stem.endswith('SPEAK'):
                speech.append(p)
            elif stem == 'SONGCLIP':
                shared['clips'] = p
            elif stem == 'SCRIPTS':
                shared['scripts'] = p
        for role, p in sorted(shared.items()):
            print(f'  {role:8s} {p} (shared)')
        if not rounds:
            print('  no *ROUND.PAK found: question packs not located, stopping')
            return 1
        # media PAKs: the ones holding Videos/pics001.rsv (central directory only: PAKs can be huge)
        media = [pp for pp, plba, psize in paks if 'Videos/pics001.rsv' in pak_names(f, plba, psize)]
        langs, status = [], 0
        for p, lba, size in rounds:
            f.seek(lba * SECTOR)
            _, contents, _ = T.parse_pak(f.read(size))
            code = os.path.splitext(os.path.basename(p))[0].upper()[:-len('ROUND')]
            print(f'  language {code}: rounds {p} ({size:,} bytes)')
            lang = {'code': code, 'paks': {'rounds': p}}
            sp = [x for x in speech if os.path.basename(x).upper().startswith(code)]
            if sp:
                lang['paks']['speech'] = sp[0]
                print(f'    speech   {sp[0]}')
            md = [x for x in media if code in os.path.basename(x).upper()] or (media if len(rounds) == 1 else [])
            if md:
                lang['paks']['media'] = md[0]
                print(f'    media    {md[0]} (holds Videos/pics001.rsv)')
            r = _probe_rounds(contents, lang)
            if r is None:
                return 1
            status = max(status, r)
            langs.append(lang)
    first = langs[0]
    roles = sorted(set(shared) | set(first['paks']))
    unpack = ', '.join(r for r in ROLES if r in roles and r != 'scripts')
    if len(langs) == 1:
        yaml_text = PROPOSAL.format(serial=serial, elf=elf, volume=volume, lang=first['code'].lower()[:2],
                                    lang_code=first['code'], prefix=first['prefix'], nsec=first['nsec'],
                                    enc=first['enc'], unpack=unpack, packs=first['packs'],
                                    paks='\n'.join(f'  {r}: {p}' for r, p in sorted({**shared, **first['paks']}.items())))
    else:
        blocks = []
        for lang in langs:
            blocks.append(f"  {lang['code'].lower()[:2]}:                          # TODO: ISO 639-1 code; the first is the default\n"
                          f"    name: \"Buzz! ...\"\n    lang_code: {lang['code']}\n    paks:\n"
                          + ''.join(f'      {r}: {p}\n' for r, p in sorted(lang['paks'].items()))
                          + f"    rounds_prefix: {lang['prefix']}\n    string_table: {lang['prefix']}default\n")
        yaml_text = PROPOSAL_MULTI.format(serial=serial, elf=elf, volume=volume, nsec=first['nsec'], enc=first['enc'],
                                          unpack=unpack, packs=first['packs'], languages=''.join(blocks),
                                          paks='\n'.join(f'  {r}: {p}' for r, p in sorted(shared.items())))
    if out:
        with open(out, 'w', encoding='utf-8') as fh:
            fh.write(yaml_text)
        print(f'  proposal written to {out}: complete name/structure, then move it to editions/<family>/{serial}.yaml')
    else:
        print('\n' + yaml_text)
    return status


def _probe_rounds(contents, lang):
    """Folder, QAK variant, .adt encoding and byte-exact round trip of the packs of one rounds PAK; fills LANG.
    Returns 0 (every pack round-trips), 2 (failures) or None (no packs)."""
    import buzz_iso_tool as T
    import buzz_round_codec as C
    qaks = sorted(n for n in contents if n.endswith('.qak'))
    if not qaks:
        print('    no .qak in the rounds PAK')
        return None
    prefix = qaks[0].rsplit('/', 1)[0] + '/'
    print(f'    rounds_prefix {prefix}  ({len(qaks)} packs)')
    nsec = {struct.unpack_from('<I', contents[n], 8)[0] for n in qaks}
    print(f'    QAK variant: sections {sorted(nsec)}')
    encs = []
    for enc in ('cp1252', 'utf-8', 'latin-1'):
        try:
            for n in qaks:
                C.adt_decode(contents[n[:-4] + '.adt'], enc)
            encs.append(enc)
        except (UnicodeError, ValueError, KeyError):
            pass
    enc = 'utf-8' if 'utf-8' in encs else (encs[0] if encs else '?')
    print(f'    .adt encodings that decode every pack: {encs} -> {enc}')
    ok, bad, kinds = 0, [], {}
    for n in qaks:
        files = {e: contents[n[:-4] + '.' + e] for e in ('qak', 'hdr', 'hst', 'str', 'adt')}
        try:
            rows, meta = T.round_to_editable(files, enc)
            rebuilt = T.editable_to_round(rows, meta)
            if all(rebuilt[e] == files[e] for e in files):
                ok += 1
                kinds.setdefault((meta['bpq'], meta.get('adt_style', 'rows')), []).append(n.rsplit('/', 1)[-1][:-4])
            else:
                bad.append((n, 'rebuilt bytes differ: ' + ','.join(e for e in files if rebuilt[e] != files[e])))
        except Exception as e:      # noqa: BLE001 - report every failure, keep probing
            bad.append((n, f'{type(e).__name__}: {e}'))
    print(f'    byte-exact round trip: {ok}/{len(qaks)} packs')
    for (bpq, style), names in sorted(kinds.items()):
        print(f'      {bpq} blocks/question, adt {style}: {len(names)} packs, e.g. {names[:4]}')
    for n, err in bad[:15]:
        print(f'      FAIL {n}: {err}')
    lang.update(prefix=prefix, nsec=min(nsec), enc=enc,
                packs=', '.join(sorted({q.rsplit('/', 1)[-1][:-4] for q in qaks})[:12]))
    return 0 if not bad else 2


PROPOSAL = """# Proposed by tools/editions.py probe -- check every line, then save as editions/<family>/{serial}.yaml
serial: {serial}
name: "Buzz! ..."                # TODO: the title on the box
region: PAL                      # TODO
language: {lang}                 # TODO: ISO 639-1 code
lang_code: {lang_code}
elf: {elf}
volume_id: {volume}

paks:
{paks}
unpack: [{unpack}]
rounds_prefix: {prefix}
string_table: {prefix}default

text:
  qak_sections: {nsec}
  adt_encoding: {enc}

structure:
  kind: TODO                     # channels (wheel + themes) | levels | ... ; packs seen: {packs}...
  pack_pattern: "TODO"
  rounds: []
  pack_kinds: {{}}                 # e.g. trivia: {{blocks: 5, roles: [question, correct, wrong1, wrong2, wrong3]}}

features:                        # start with edit_packs only; enable more once validated in-game
  edit_packs: true
"""


PROPOSAL_MULTI = """# Proposed by tools/editions.py probe -- check every line, then save as editions/<family>/{serial}.yaml
serial: {serial}
name: "Buzz! ..."                # TODO: the title on the box
region: PAL                      # TODO
elf: {elf}
volume_id: {volume}

paks:                            # shared by every language
{paks}
languages:                       # one block per language of the disc (paths, folder of the packs, strings)
{languages}unpack: [{unpack}]

text:
  qak_sections: {nsec}
  adt_encoding: {enc}

structure:
  kind: TODO                     # channels (wheel + themes) | levels | ... ; packs seen: {packs}...
  pack_pattern: "TODO"
  rounds: []
  pack_kinds: {{}}

features:                        # start with edit_packs only; enable more once validated in-game
  edit_packs: true
"""


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest='cmd', required=True)
    sub.add_parser('list')
    d = sub.add_parser('detect')
    d.add_argument('iso')
    p = sub.add_parser('probe')
    p.add_argument('iso')
    p.add_argument('--out')
    a = ap.parse_args()
    try:
        if a.cmd == 'list':
            for e in all_editions():
                feats = ', '.join(f for f in FEATURES if e.feature(f))
                print(f'{e.serial}  {e.name} ({e.language}, {e.elf})\n    features: {feats}')
        elif a.cmd == 'detect':
            e = detect(a.iso)
            print(f'{e.serial}  {e.name}  ({os.path.relpath(e.path, os.getcwd())})')
        else:
            sys.exit(probe(a.iso, a.out))
    except EditionError as e:
        sys.exit(f'error: {e}')


if __name__ == '__main__':
    main()
