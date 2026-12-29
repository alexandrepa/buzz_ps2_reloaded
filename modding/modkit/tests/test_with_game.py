"""Tests on YOUR copy of the French game (BUZZ_ISO_SCES_55386, else game/original.iso); skipped when absent.
Edition-independent round trips on every disc: tests/test_offline.py."""
import glob
import os
import subprocess
import sys

import pytest

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), '..'))
ISO = os.environ.get('BUZZ_ISO_SCES_55386') or os.path.join(ROOT, 'game', 'original.iso')
pytestmark = pytest.mark.skipif(not os.path.exists(ISO), reason='French ISO not present (BUZZ_ISO_SCES_55386)')
sys.path[:0] = [os.path.join(ROOT, 'tools'), os.path.join(ROOT, 'tools', 'analysis'),
                os.path.join(ROOT, 'tools', 'content_builder')]


def test_lua_scripts_bytecode_round_trip():
    import build_content as B
    import clu_disasm as D
    paks = B.Paks(ISO)
    scripts = [n for n in paks.names('scripts') if n.endswith('.clu')]
    assert len(scripts) == 406
    for n in scripts:
        data = paks.get('scripts', n)
        assert D.dump_bytes(D.load(data)) == data, n


def test_string_table_rebuild_is_identical():
    import build_content as B
    import locstr_add as L
    paks = B.Paks(ISO)
    files = {e: paks.get('rounds', f'{paks.edition.string_table}.{e}') for e in ('str', 'hdr', 'hst', 'ndx')}
    assert L.set_strings(files, {}) == files


def test_every_original_standard_pack_resizes_consistently():
    import build_content as B
    import resize_pack as R
    paks = B.Paks(ISO)
    for theme in range(1, 21):
        base = f'{paks.edition.rounds_prefix}p0001s{theme}_pointbuilder'
        files = {e: paks.get('rounds', f'{base}.{e}') for e in ('qak', 'hdr', 'hst', 'str', 'adt')}
        assert R.check(R.resize(files, 37, 900000))[0] == 37


@pytest.mark.parametrize('example', sorted(glob.glob(os.path.join(ROOT, 'examples', '*', 'content.yaml'))))
def test_examples_plan(example):
    r = subprocess.run([sys.executable, os.path.join(ROOT, 'tools', 'content_builder', 'build_content.py'),
                        example, '--dry-run'], capture_output=True, text=True)
    assert r.returncode == 0, r.stdout + r.stderr
