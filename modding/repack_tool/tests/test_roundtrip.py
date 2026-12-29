"""Integration test: extract + rebuild must be byte-identical.

Opt-in — set ``BUZZ_TEST_ISO`` to the path of an original Buzz! ISO::

    BUZZ_TEST_ISO=/path/Buzz.iso pytest -q

Skipped automatically when the env var is unset (CI has no game data).
"""
import os
import tempfile

import pytest

ISO = os.environ.get("BUZZ_TEST_ISO")
pytestmark = pytest.mark.skipif(not ISO, reason="set BUZZ_TEST_ISO to run")


def test_byte_identical_roundtrip():
    from buzz_repack.core import Workspace
    with tempfile.TemporaryDirectory() as tmp:
        ws = Workspace.create_from_iso(ISO, os.path.join(tmp, "ws"), quiet=True)
        assert ws.packs, "no packs extracted"
        out = os.path.join(tmp, "out.iso")
        ws.build(out, apply_media=False, quiet=True)
        assert ws.verify_roundtrip(out), "rebuilt ISO is not byte-identical"


def test_text_edit_changes_iso_only_minimally():
    from buzz_repack.core import Workspace
    with tempfile.TemporaryDirectory() as tmp:
        ws = Workspace.create_from_iso(ISO, os.path.join(tmp, "ws"), quiet=True)
        pack = ws.packs[0]
        ws.get_pack(pack).questions[0].text = "QUI EST LE PLUS BEAU ?"
        ws.save()
        out = os.path.join(tmp, "out.iso")
        ws.build(out, apply_media=False, quiet=True)
        # an edit must make the output differ from the pristine source
        assert not ws.verify_roundtrip(out)
        # reload and confirm the edit persisted in the JSON model
        ws2 = Workspace.load(os.path.join(tmp, "ws"))
        assert ws2.get_pack(pack).questions[0].text == "QUI EST LE PLUS BEAU ?"
