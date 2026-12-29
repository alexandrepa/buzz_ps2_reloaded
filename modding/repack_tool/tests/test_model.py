"""Unit tests for the data model (no ISO required)."""
from buzz_repack.core.model import (MediaRef, MediaType, Project, Question,
                                    RoundPack, TTSRef, VoiceRef)


def _question(bpq6=True):
    cols = (["id", "resource", "question", "intro", "correct",
             "wrong1", "wrong2", "wrong3"] if bpq6
            else ["id", "resource", "question", "answer1", "answer2",
                  "answer3", "answer4"])
    vals = {c: c.upper() for c in cols}
    vals["id"] = "42"
    return Question(index=0, db_id=42, columns=cols, values=vals,
                    media=MediaRef(type=MediaType.PICTURE, atlas="pics001",
                                   frame=7))


def test_question_views():
    q = _question()
    assert q.text == "QUESTION"
    q.text = "new?"
    assert q.values["question"] == "new?"
    assert q.answers == ["CORRECT", "WRONG1", "WRONG2", "WRONG3"]


def test_question_roundtrip_dict():
    q = _question()
    q2 = Question.from_dict(q.to_dict(), q.columns)
    assert q2.values == q.values
    assert q2.media.type == MediaType.PICTURE
    assert q2.media.frame == 7


def test_mediaref_replacement_flag():
    assert not MediaRef().is_replaced
    assert MediaRef(source="assets/x.png").is_replaced


def test_voiceref():
    assert not VoiceRef().is_replaced
    assert VoiceRef(source="assets/speech/x.wav").is_replaced
    assert VoiceRef(tts=TTSRef(enabled=True)).is_replaced
    assert VoiceRef(vo_id=9703).filename == "6000009703.vgp"
    v = VoiceRef.from_dict(VoiceRef(vo_id=42, recorded=True).to_dict())
    assert v.vo_id == 42 and v.recorded


def test_mediatype_from_s0():
    assert MediaType.from_s0_type(1) == MediaType.AUDIO
    assert MediaType.from_s0_type(2) == MediaType.VIDEO
    assert MediaType.from_s0_type(3) == MediaType.PICTURE
    assert MediaType.from_s0_type(0) == MediaType.NONE


def test_roundpack_roundtrip():
    rp = RoundPack(pack_name="p0001s1_x", bpq=6,
                   columns=_question().columns, round_type="x",
                   questions=[_question()], meta={"k": 1}, subject="s1")
    rp2 = RoundPack.from_dict(rp.to_dict())
    assert rp2.pack_name == rp.pack_name
    assert rp2.meta == {"k": 1}
    assert rp2.questions[0].db_id == 42


def test_mark_voiced_two_row_s3():
    # passthebomb-style: 2 S3 rows per question, col 1 = voiced flag
    qs = [_question(), _question()]
    qs[1].index = 1
    s3 = [[100, 1, 1, 1], [100, 1, 2, 2],   # q0 unvoiced
          [200, 0, 3, 1], [200, 0, 4, 2]]   # q1 voiced
    rp = RoundPack(pack_name="p", bpq=6, columns=qs[0].columns,
                   round_type="passthebomb", questions=qs, meta={"s3": s3})
    assert rp._s3_step() == 2
    assert rp.mark_voiced(0, True) is True      # flips both q0 rows 1->0
    assert s3[0][1] == 0 and s3[1][1] == 0
    assert rp.mark_voiced(1, True) is False     # already voiced -> no change


def test_subjects_mapping():
    from buzz_repack.core.subjects import (SUBJECTS, subject_number,
                                           theme_and_category, CHANNEL_ORDER)
    assert len(SUBJECTS) == 20
    assert subject_number("p0001s11_pointstealer") == 11
    assert subject_number("p0001s1_stoptheclock") == 1
    assert theme_and_category("p0001s11_pointstealer") == \
        ("Autour de la France", "Culture")
    assert theme_and_category("p0001s20_piefight")[1] == "Mode de Vie"
    # every channel referenced exists in the ordered list
    assert {c for _, c in SUBJECTS.values()} == set(CHANNEL_ORDER)


def test_subjects_channel_index_matches_category():
    from buzz_repack.core.subjects import (SUBJECTS, category_of_subject,
                                           channel_index)
    for n in range(1, 21):
        # the derived channel must equal the hard-coded category for the subject
        assert category_of_subject(n) == SUBJECTS[n][1]
    assert channel_index(1) == 0 and channel_index(20) == 4


def test_project_loc_fields_roundtrip():
    p = Project(name="x", source_iso="a.iso", source_sha256="d",
                loc_overrides={"925": "Légendes du Rock"},
                loc_originals={"925": "CLASSIQUES DU ROCK"})
    p2 = Project.from_dict(p.to_dict())
    assert p2.loc_overrides == {"925": "Légendes du Rock"}
    assert p2.loc_originals == {"925": "CLASSIQUES DU ROCK"}


def test_project_loc_fields_default_empty():
    p = Project.from_dict({"name": "x", "source_iso": "a.iso",
                           "source_sha256": "d"})
    assert p.loc_overrides == {} and p.loc_originals == {}


def test_project_roundtrip():
    p = Project(name="m", source_iso="/x.iso", source_sha256="abc",
                game_id="SCES-55386", packs=["a", "b"])
    p2 = Project.from_dict(p.to_dict())
    assert p2.packs == ["a", "b"]
    assert p2.game_id == "SCES-55386"
