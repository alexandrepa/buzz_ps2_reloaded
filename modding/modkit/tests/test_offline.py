"""Codecs and layouts the engine depends on. The first tests need no game data; the last ones run on your dumps
(BUZZ_ISO_SCES_55386, BUZZ_ISO_SCES_55213, BUZZ_ISO_SCES_55388, BUZZ_ISO_SCES_55423, else game/original.iso,
game/escuela.iso, game/quesabes.iso, game/brainworld.iso) and are skipped without them.
No emulator needed."""
import os
import struct
import sys
import tempfile
import zlib

import pytest

ROOT = os.path.join(os.path.dirname(__file__), '..')
sys.path[:0] = [os.path.join(ROOT, 'tools'), os.path.join(ROOT, 'tools', 'analysis')]
import buzz_round_codec as C        # noqa: E402
import locstr_add as L              # noqa: E402


def test_huffman_text_round_trip():
    texts = ['QUEL HÉRISSON BLEU EST LA MASCOTTE DE SEGA ?', 'SONIC', 'KNUCKLES', 'TAILS', 'SHADOW', '']
    blocks = [[ord(c) for c in t] for t in texts]
    hdr, ent = C.build_hdr(blocks)
    hst = C.build_hst(blocks, ent)
    nb, ent2 = C.parse_hdr(hdr)
    assert nb == len(blocks)
    assert [''.join(map(chr, b)) for b in C.decode_hst(hst, ent2, nb)] == texts


def test_string_key_hash_is_crc32_with_final_xor():
    # engine: standard CRC-32 table, init 0xFFFFFFFF, final XOR 0xFABCDEF7
    for key in ('ChannelNameKnowledge', 'SUBJECT_P52PEOPLEEVENTS', 'MenuOtherModes'):
        assert L.key_hash(key) == (zlib.crc32(key.encode()) ^ 0x05432108) & 0xFFFFFFFF


def test_ndx_round_trip():
    entries = [(L.key_hash('A'), 1), (0xFFFFFFFE, 2), (5, 3)]
    assert L.parse_ndx(L.build_ndx(entries)) == entries


def test_voice_vgp_sector_layout():
    pytest.importorskip('numpy')
    import voice
    import audio_to_vgp
    samples = [int(8000 * ((i // 20) % 2 * 2 - 1)) for i in range(5000)]       # 2 sectors
    blocks = voice.encode_vag_blocks(samples, audio_to_vgp.VAG_COEF)
    vgp = voice.pack_voice_vgp(blocks, len(samples), audio_to_vgp.VAG_COEF)
    assert len(vgp) == 2 * 2336
    for s in range(2):
        trailer = vgp[s * 2336 + 2304:(s + 1) * 2336]
        assert trailer[30:32] == b'\x16\x01'
    assert struct.unpack_from('<H', vgp, 2336 + 2332)[0] == 5000 - 4032       # valid samples, last sector
    assert vgp[2304:2308] == b'\0\0\0\0'                                          # history starts at 0


def _make_rsv(path, nframes, padding=0):
    first = (0x20 + nframes * 4 + 0xF) & ~0xF
    frames = [bytes([0, i % 251]) + b'\x00' * 13 + b'\xb0' for i in range(nframes)]
    offs, o = [], first
    for fr in frames:
        offs.append(o)
        o += len(fr)
    hdr = b'rsv1' + struct.pack('<IHHII', o - 0x20, 320, 240, nframes, 25) + b'\x00' * 8 + b'\x01\x00\x00\x00'
    body = hdr + b''.join(struct.pack('<I', x) for x in offs)
    body += b'\x00' * (first - len(body)) + b''.join(frames) + b'\x00' * padding
    open(path, 'wb').write(body)
    return body


@pytest.mark.parametrize('nframes', [1, 2, 3, 405, 3676])
def test_rsv_frames_aligned_like_the_engine(nframes):
    """Regression of the picture-question freeze: first frame at (n*4 + 0x2F) & ~0xF, header flag kept."""
    rsv_tool = pytest.importorskip('rsv_tool')
    with tempfile.TemporaryDirectory() as tmp:
        src, dst = os.path.join(tmp, 'a.rsv'), os.path.join(tmp, 'b.rsv')
        original = _make_rsv(src, nframes)
        rsv_tool.RSVFile(src).save(dst)
        out = open(dst, 'rb').read()
        assert out == original
        offs = struct.unpack_from(f'<{nframes}I', out, 0x20)
        assert offs[0] == (nframes * 4 + 0x2F) & ~0xF and all(x % 16 == 0 for x in offs)
        assert out[0x1C] == 1


def test_rsv_ignores_zero_padding_after_data_size():
    rsv_tool = pytest.importorskip('rsv_tool')
    with tempfile.TemporaryDirectory() as tmp:
        src, dst = os.path.join(tmp, 'a.rsv'), os.path.join(tmp, 'b.rsv')
        original = _make_rsv(src, 405, padding=4096)
        r = rsv_tool.RSVFile(src)
        assert len(r.frame_data[-1]) == 16
        r.save(dst)
        assert open(dst, 'rb').read() == original[:-4096]


# ---------------------------------------------------------------------------- editions (no game data needed)

def test_edition_files_are_complete():
    import editions as E
    eds = {e.serial: e for e in E.all_editions()}
    assert {'SCES-55386', 'SCES-55213', 'SCES-55388', 'SCES-55423'} <= set(eds)
    for e in eds.values():
        assert E.serial_of_elf(e.elf) == e.serial
        assert e.qak_sections in C.LAYOUTS
        assert set(e.unpack) <= set(e.roles())
        assert e.rounds_prefix.endswith('/')
    assert eds['SCES-55386'].feature('hidden_modes') and not eds['SCES-55213'].feature('hidden_modes')
    assert eds['SCES-55213'].pack_kind('y3_trivia_nonasset')[0] == 'trivia'
    assert eds['SCES-55386'].pack_kind('p0001s7_highstakes')[0] == 'standard'
    with pytest.raises(E.EditionError, match='not supported for SCES-55213'):
        eds['SCES-55213'].require('channels')


def test_multilingual_edition():
    """SCES-55388: one disc, two languages; per-language PAKs and texts, shared scripts and clips."""
    import editions as E
    es = E.get('SCES-55388')
    assert es.languages == ['es', 'pt'] and es.multilingual and es.language == 'es'
    pt = es.for_language('pt')
    assert (es.pak('rounds'), pt.pak('rounds')) == ('ESP/ESPROUND.PAK', 'PRT/PRTROUND.PAK')
    assert es.pak('scripts') == pt.pak('scripts') == 'SCRIPTS.PAK' and es.pak('clips') == pt.pak('clips')
    assert pt.rounds_prefix == 'BOB/SK_IBE/Rounds/PRT/' and pt.lang_code == 'PRT' and pt.serial == 'SCES-55388'
    assert '{theme}' in pt.text('betit_intro') and pt.text('betit_intro') != es.text('betit_intro')
    assert [e.language for e in pt.all_languages()] == ['pt', 'es']
    assert E.get('SCES-55388', 'pt').string_table == pt.string_table
    with pytest.raises(E.EditionError, match="no language 'fr'"):
        es.for_language('fr')
    bw = E.get('SCES-55423')
    assert bw.languages == ['en', 'da', 'no'] and bw.lang_code == 'INE'          # "no" quoted in the YAML
    assert [e.pak('rounds') for e in bw.all_languages()] == ['INE/INEROUND.PAK', 'DNK/DNKROUND.PAK', 'NOR/NORROUND.PAK']
    assert len({e.text('betit_intro') for e in bw.all_languages()}) == 3
    assert bw.for_language('no').pak('media') == 'BOB/SK_SCA1/VIDNOR.PAK' and bw.pak('scripts') == 'SCRIPTS.PAK'
    assert bw.pack_kind('p0001s3_allthatapply')[1]['blocks'] == 6
    fr = E.get('SCES-55386')
    assert fr.languages == ['fr'] and not fr.multilingual and fr.all_languages() == [fr]


def test_id_index_checkpoint_rule():
    # rule of every original index of both editions: stride isqrt(n), n // stride - 1 checkpoints
    for n, nck, stride in ((95, 10, 9), (204, 14, 14), (4078, 64, 63), (15, 5, 3), (1, 1, None)):
        s = C.make_listsec(range(1000, 1000 + n))
        assert len(s['checkpoints']) + 1 == nck
        if stride:
            assert s['checkpoints'][0] == [1000 + stride, stride]


def test_flat_adt_round_trip():
    rows = [['14991', 'non-asset ', 'SIGNOS, SONIDOS.'], ['14992', 'non-asset ', "EN EL CIRCO 'ROMANO'."]]
    data = C.build_adt_flat(C.ADT_HEADER, rows, 'utf-8')
    assert not data.endswith(b'\r\n') and data.endswith(b'\t')
    assert C.parse_adt_flat(data, 'utf-8') == (C.ADT_HEADER, rows)


# ---------------------------------------------------------------------------- your dumps (skipped when absent)

ISOS = {'SCES-55386': os.environ.get('BUZZ_ISO_SCES_55386') or os.path.join(ROOT, 'game', 'original.iso'),
        'SCES-55213': os.environ.get('BUZZ_ISO_SCES_55213') or os.path.join(ROOT, 'game', 'escuela.iso'),
        'SCES-55388': os.environ.get('BUZZ_ISO_SCES_55388') or os.path.join(ROOT, 'game', 'quesabes.iso'),
        'SCES-55423': os.environ.get('BUZZ_ISO_SCES_55423') or os.path.join(ROOT, 'game', 'brainworld.iso')}
LANGS = [('SCES-55386', None), ('SCES-55213', None), ('SCES-55388', 'es'), ('SCES-55388', 'pt'),
         ('SCES-55423', 'en'), ('SCES-55423', 'da'), ('SCES-55423', 'no')]
_CACHE = {}


def rounds_of(serial, language=None):
    """(edition, {name: bytes}) of the rounds PAK of the dump (in LANGUAGE), or skip."""
    iso = ISOS[serial]
    if not os.path.exists(iso):
        pytest.skip(f'{serial} ISO not present (BUZZ_ISO_{serial.replace("-", "_")})')
    if (serial, language) not in _CACHE:
        import buzz_iso_tool as T
        import editions as E
        ed = E.detect(iso, language)
        assert ed.serial == serial
        with open(iso, 'rb') as f:
            lba, size, _ = T.iso_find(f, ed.pak('rounds'))
            f.seek(lba * T.SECTOR)
            data = f.read(size)
        entries, contents, pad = T.parse_pak(data)
        assert T.build_pak(entries, contents.__getitem__, pad) == data
        _CACHE[(serial, language)] = (ed, contents)
    return _CACHE[(serial, language)]


def pack_files(contents, ed, name):
    return {e: contents[f'{ed.rounds_prefix}{name}.{e}'] for e in ('qak', 'hdr', 'hst', 'str', 'adt')}


def pack_names(ed, contents):
    p = ed.rounds_prefix
    return sorted(n[len(p):-4] for n in contents if n.startswith(p) and n.endswith('.qak'))


@pytest.mark.parametrize('serial,language', LANGS)
def test_every_pack_round_trips_byte_exact(serial, language):
    """unpack -> CSV + meta -> repack and pack_edit split -> assemble give the original bytes, every pack."""
    import buzz_iso_tool as T
    import pack_edit as P
    ed, contents = rounds_of(serial, language)
    names = pack_names(ed, contents)
    assert len(names) == {'SCES-55386': 180, 'SCES-55213': 20, 'SCES-55388': 180, 'SCES-55423': 180}[serial]
    for name in names:
        files = pack_files(contents, ed, name)
        rows, meta = T.round_to_editable(files, ed.adt_encoding, (ed.pack_kind(name)[1] or {}).get('roles'))
        assert T.editable_to_round(rows, meta) == files, name
        assert C.build_qak(C.parse_qak(files['qak'])) == files['qak'], name
        pk = P.Pack.load(files, ed.adt_encoding, name)
        pk.changed = True
        assert pk.build() == files, name


def test_spanish_trivia_all_is_picture_plus_nonasset():
    import pack_edit as P
    ed, contents = rounds_of('SCES-55213')
    for lvl in ('y3', 'y4', 'y5', 'y6'):
        load = lambda r: P.Pack.load(pack_files(contents, ed, f'{lvl}_{r}'), ed.adt_encoding, r)  # noqa: E731
        base = load('trivia_all')
        original = dict(base.files)
        assert P.combine(base, [load('trivia_picture'), load('trivia_nonasset')]).build() == original, lvl


def test_spanish_pack_edited_then_reread():
    import buzz_iso_tool as T
    import pack_edit as P
    ed, contents = rounds_of('SCES-55213')
    ids = iter(range(100000, 100100))

    def edited(name, op, items):
        pk = P.Pack.load(pack_files(contents, ed, name), ed.adt_encoding, name)
        getattr(pk, op)(items, lambda: next(ids)) if op != 'edit' else pk.edit(items)
        files = pk.build()
        rows, meta = T.round_to_editable(files, ed.adt_encoding, ed.pack_kind(name)[1]['roles'])
        assert T.editable_to_round(rows, meta) == files
        return pk, files, rows

    # order: 109 -> 3 questions (fewer: original ids kept, picked evenly over the pack)
    new = [{'texts': [f'MODKIT {k}:', 'UNO', 'DOS', 'TRES', 'CUATRO']} for k in range(3)]
    pk, files, rows = edited('y3_order', 'replace', new)
    assert [r[2:] for r in rows[1:]] == [n['texts'] for n in new]
    q = C.parse_qak(files['qak'])
    assert len(q['s1']) == 3 and set(q['db_ids']) <= set(q['s7']['ids'])
    assert all(r[0] | r[1] << 16 == P.NO_VOICE_BASE + i for r, i in zip(q['s3'], q['db_ids']))   # voice dropped
    # trivia: more questions than the original -> new ids, added to the S7 question index
    n = 800
    pk, files, rows = edited('y3_trivia_nonasset', 'replace',
                             [{'texts': [f'P{k}?', 'A', 'B', 'C', 'D']} for k in range(n)])
    q = C.parse_qak(files['qak'])
    assert len(q['s1']) == n and len(set(q['db_ids'])) == n and set(q['db_ids']) <= set(q['s7']['ids'])
    assert C.make_listsec(q['s7']['ids']) == q['s7']
    # factfiction: append one statement marked false (S1 byte 0x1A = 6, FICTION)
    pk, files, rows = edited('y3_factfiction', 'append', [{'texts': ['MODKIT: X.', 'Y.'], 'truth': False}])
    q = C.parse_qak(files['qak'])
    assert rows[-1][2:] == ['MODKIT: X.', 'Y.'] and (q['s1'][-1][P.I9_TYPE_WORD] >> 16) & 0xFF == P.QTYPE_FICTION
    # by id, a picture question: picture resource and other texts untouched
    pk, files, rows = edited('y3_trivia_picture', 'edit', {10718: {'texts': ['MODKIT?', None, None, None, None]}})
    old = T.round_to_editable(pack_files(contents, ed, 'y3_trivia_picture'), ed.adt_encoding,
                              ed.pack_kind('y3_trivia_picture')[1]['roles'])[0]
    assert rows[1][2] == 'MODKIT?' and rows[1][3:] == old[1][3:] and rows[2:] == old[2:]
    assert C.parse_qak(files['qak'])['s0'] == C.parse_qak(pack_files(contents, ed, 'y3_trivia_picture')['qak'])['s0']


def test_spanish_example_builds(tmp_path):
    """examples/09 on your dump (dry run + real build to a mod folder), French-only keys refused."""
    import subprocess
    import yaml
    rounds_of('SCES-55213')
    src = os.path.join(ROOT, 'examples', '09_escuela_edit_questions')
    cfg = yaml.safe_load(open(os.path.join(src, 'content.yaml'), encoding='utf-8'))
    cfg['base_iso'] = os.path.abspath(ISOS['SCES-55213'])
    del cfg['output_iso']
    cfg['output_mod_dir'] = str(tmp_path / 'mod')
    for f in os.listdir(src):
        if f.endswith('.csv'):
            open(tmp_path / f, 'wb').write(open(os.path.join(src, f), 'rb').read())
    (tmp_path / 'c.yaml').write_text(yaml.safe_dump(cfg, allow_unicode=True), encoding='utf-8')
    builder = os.path.join(ROOT, 'tools', 'content_builder', 'build_content.py')
    r = subprocess.run([sys.executable, builder, str(tmp_path / 'c.yaml')], capture_output=True, text=True)
    assert r.returncode == 0, r.stdout + r.stderr
    assert 'y3_trivia_all: rebuilt' in r.stdout
    assert (tmp_path / 'mod' / 'ESP' / 'ESPROUND.PAK').exists()
    cfg['hidden_modes'] = True
    (tmp_path / 'c.yaml').write_text(yaml.safe_dump(cfg, allow_unicode=True), encoding='utf-8')
    r = subprocess.run([sys.executable, builder, str(tmp_path / 'c.yaml'), '--dry-run'], capture_output=True, text=True)
    assert r.returncode != 0 and 'not supported for SCES-55213' in r.stderr


@pytest.mark.parametrize('serial', sorted(ISOS))
def test_edition_detection(serial):
    import editions as E
    rounds_of(serial)
    assert E.detect(ISOS[serial]).serial == serial


def test_portuguese_questions_without_intro():
    """PRT p0001s2_pointbuilder / _fastestfinger: 3 questions stored with 5 blocks (no intro): empty intro cell,
    kept through unpack/repack and pack_edit (edit and replace)."""
    import buzz_iso_tool as T
    import pack_edit as P
    ed, contents = rounds_of('SCES-55388', 'pt')
    files = pack_files(contents, ed, 'p0001s2_pointbuilder')
    rows, meta = T.round_to_editable(files, ed.adt_encoding, ed.pack_kind('p0001s2_pointbuilder')[1]['roles'])
    assert len(meta['no_intro']) == 3
    short = [r for r in rows[1:] if int(r[0]) in meta['no_intro']]
    assert all(r[3] == '' for r in short) and all(r[2] for r in short)
    pk = P.Pack.load(files, ed.adt_encoding, 'p0001s2_pointbuilder')
    qid = meta['no_intro'][0]
    pk.edit({qid: {'texts': ['MODKIT?', None, 'A', 'B', 'C', 'D']}})
    out = pk.build()
    rows2, meta2 = T.round_to_editable(out, ed.adt_encoding)
    assert meta2['no_intro'] == meta['no_intro']
    assert next(r for r in rows2[1:] if int(r[0]) == qid)[2:] == ['MODKIT?', '', 'A', 'B', 'C', 'D']
    with pytest.raises(P.PackError, match='no intro'):
        pk.edit({qid: {'texts': [None, 'INTRO', None, None, None, None]}})


def test_multilingual_new_theme_goes_to_every_language(tmp_path):
    """examples/10 (Spanish) on your dump: the new theme's packs and names also go to the Portuguese PAK (one
    SCRIPTS.PAK for both languages), the Portuguese renames are left alone."""
    import subprocess
    import yaml
    import buzz_iso_tool as T
    import locstr_add as Ls
    import editions as E
    rounds_of('SCES-55388', 'es')
    src = os.path.join(ROOT, 'examples', '10_espana_new_channel')
    cfg = yaml.safe_load(open(os.path.join(src, 'content.yaml'), encoding='utf-8'))
    cfg['base_iso'] = os.path.abspath(ISOS['SCES-55388'])
    del cfg['output_iso']
    cfg['output_mod_dir'] = str(tmp_path / 'mod')
    cfg['themes']['espana']['questions'] = os.path.join(src, cfg['themes']['espana']['questions'])
    (tmp_path / 'c.yaml').write_text(yaml.safe_dump(cfg, allow_unicode=True), encoding='utf-8')
    builder = os.path.join(ROOT, 'tools', 'content_builder', 'build_content.py')
    r = subprocess.run([sys.executable, builder, str(tmp_path / 'c.yaml')], capture_output=True, text=True)
    assert r.returncode == 0, r.stdout + r.stderr
    pt = E.get('SCES-55388', 'pt')
    _, contents, _ = T.parse_pak(open(tmp_path / 'mod' / 'PRT' / 'PRTROUND.PAK', 'rb').read())
    assert f'{pt.rounds_prefix}p0001s21_pointbuilder.qak' in contents
    loc = {e: contents[f'{pt.string_table}.{e}'] for e in ('str', 'hdr', 'hst', 'ndx')}
    assert Ls.lookup(loc, 'ChannelNameModkit') == 'CANAL MODKIT'
    assert Ls.lookup(loc, 'ChannelNameKnowledge') == 'CANAL CONHECIMENTO'
    assert (tmp_path / 'mod' / 'SCRIPTS.PAK').exists() and (tmp_path / 'mod' / 'ESP' / 'ESPROUND.PAK').exists()
