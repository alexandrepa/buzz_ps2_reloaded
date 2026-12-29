"""Main dashboard window: Category -> Theme -> Question tree + editor panel.

Depends only on :mod:`buzz_repack.core`. Long operations (extract/build) run on
a background thread via :mod:`buzz_repack.gui.worker`.
"""
from __future__ import annotations

import os

from PyQt6.QtCore import Qt
from PyQt6.QtGui import QAction
from PyQt6.QtWidgets import (QCheckBox, QFileDialog, QFormLayout, QGroupBox,
                             QHBoxLayout, QLabel, QLineEdit, QMainWindow,
                             QMessageBox, QPlainTextEdit, QPushButton,
                             QSplitter, QStatusBar, QTreeWidget,
                             QTreeWidgetItem, QVBoxLayout, QWidget)

from ..core import MediaType, Workspace
from .worker import run_in_thread

_ROLE_PACK = Qt.ItemDataRole.UserRole + 1
_ROLE_QIDX = Qt.ItemDataRole.UserRole + 2
_ROLE_CAT = Qt.ItemDataRole.UserRole + 3    # canonical category name
_ROLE_THEME = Qt.ItemDataRole.UserRole + 4  # subject number (1..20)

_ASSET_FILTERS = {
    MediaType.PICTURE: ("images", "Images (*.png *.jpg *.jpeg *.bmp)"),
    MediaType.VIDEO: ("video", "Video (*.mp4 *.avi *.mkv *.mov *.webm)"),
    MediaType.AUDIO: ("audio", "Audio (*.wav *.mp3 *.ogg *.flac *.m4a)"),
}


class MainWindow(QMainWindow):
    def __init__(self):
        super().__init__()
        self.setWindowTitle("Buzz! Repack Tool")
        self.resize(1100, 720)
        self.ws: Workspace | None = None
        self._thread = None  # keep worker thread alive
        self._current = None  # (pack, qidx)

        self._build_menu()
        self._build_body()
        self.setStatusBar(QStatusBar())
        self._set_enabled(False)
        self.status("Open an ISO to extract, or open an existing workspace.")

    # ---------------------------------------------------------------- chrome
    def _build_menu(self) -> None:
        m = self.menuBar().addMenu("&File")
        self._act("Extract ISO…", m, self.on_extract_iso)
        self._act("Open Workspace…", m, self.on_open_workspace)
        m.addSeparator()
        self.act_save = self._act("Save", m, self.on_save)
        self.act_build = self._act("Build ISO…", m, self.on_build)
        m.addSeparator()
        self._act("Quit", m, self.close)

    def _act(self, text, menu, slot) -> QAction:
        a = QAction(text, self)
        a.triggered.connect(slot)
        menu.addAction(a)
        return a

    def _build_body(self) -> None:
        split = QSplitter(self)
        self.tree = QTreeWidget()
        self.tree.setHeaderLabels(["Category / Theme / Round / Question"])
        self.tree.itemSelectionChanged.connect(self._on_select)
        split.addWidget(self.tree)
        split.addWidget(self._build_editor())
        split.setStretchFactor(0, 1)
        split.setStretchFactor(1, 2)
        self.setCentralWidget(split)

    def _build_editor(self) -> QWidget:
        w = QWidget()
        lay = QVBoxLayout(w)

        # Rename panel — shown when a Category or Theme node is selected.
        self.name_box = QGroupBox("Rename")
        nl = QFormLayout(self.name_box)
        self.lbl_name_kind = QLabel("—")
        self.ed_name = QLineEdit()
        self.ed_name.returnPressed.connect(self.on_apply_name)
        nrow = QHBoxLayout()
        self.btn_name_apply = QPushButton("Rename")
        self.btn_name_apply.clicked.connect(self.on_apply_name)
        self.btn_name_revert = QPushButton("Reset to original")
        self.btn_name_revert.clicked.connect(self.on_revert_name)
        nrow.addWidget(self.btn_name_apply)
        nrow.addWidget(self.btn_name_revert)
        nrow.addStretch(1)
        nl.addRow(self.lbl_name_kind, self.ed_name)
        nl.addRow("", nrow)
        self._name_target = None  # ("cat", canonical) | ("theme", subject_n)
        lay.addWidget(self.name_box)
        self.name_box.setVisible(False)

        form_box = QGroupBox("Question")
        form = QFormLayout(form_box)
        self.ed_question = QPlainTextEdit()
        self.ed_question.setFixedHeight(70)
        self.ed_intro = QLineEdit()
        self.ed_a = [QLineEdit() for _ in range(4)]
        form.addRow("Question", self.ed_question)
        form.addRow("Intro", self.ed_intro)
        for i, e in enumerate(self.ed_a):
            form.addRow(f"Answer {i + 1}", e)
        self._form = form
        self._answer_row0 = 2          # rows 2..5 are the four answers
        lay.addWidget(form_box)

        # Pointstealer: 4 scrolling answer images (pics002) instead of text.
        self.img_box = QGroupBox("Answer images (scrolling) — pointstealer")
        igl = QVBoxLayout(self.img_box)
        self.img_labels, self.img_btns, self.img_reverts = [], [], []
        roles = ["① Correct", "② Wrong", "③ Wrong", "④ Wrong"]
        for k in range(4):
            r = QHBoxLayout()
            lbl = QLabel(roles[k])
            lbl.setMinimumWidth(260)
            rep = QPushButton("Replace image…")
            rep.clicked.connect(lambda _=False, idx=k: self.on_replace_answer_image(idx))
            rev = QPushButton("Original")
            rev.clicked.connect(lambda _=False, idx=k: self.on_revert_answer_image(idx))
            r.addWidget(lbl, 1)
            r.addWidget(rep)
            r.addWidget(rev)
            igl.addLayout(r)
            self.img_labels.append(lbl)
            self.img_btns.append(rep)
            self.img_reverts.append(rev)
        lay.addWidget(self.img_box)

        media_box = QGroupBox("Media")
        self.media_box = media_box
        ml = QVBoxLayout(media_box)
        self.lbl_media = QLabel("—")
        row = QHBoxLayout()
        self.btn_replace = QPushButton("Replace media…")
        self.btn_replace.clicked.connect(self.on_replace_media)
        self.btn_revert = QPushButton("Revert to original")
        self.btn_revert.clicked.connect(self.on_revert_media)
        row.addWidget(self.btn_replace)
        row.addWidget(self.btn_revert)
        row.addStretch(1)
        ml.addWidget(self.lbl_media)
        ml.addLayout(row)
        lay.addWidget(media_box)

        voice_box = QGroupBox("Voiceover (spoken question)")
        vl = QVBoxLayout(voice_box)
        self.lbl_voice = QLabel("—")
        self.chk_tts = QCheckBox("Generate with TTS (uses question text)")
        self.chk_tts.toggled.connect(self.on_toggle_tts)
        vrow = QHBoxLayout()
        self.btn_voice = QPushButton("Replace voiceover audio…")
        self.btn_voice.clicked.connect(self.on_replace_voice)
        self.btn_voice_revert = QPushButton("Revert voiceover")
        self.btn_voice_revert.clicked.connect(self.on_revert_voice)
        vrow.addWidget(self.btn_voice)
        vrow.addWidget(self.btn_voice_revert)
        vrow.addStretch(1)
        vl.addWidget(self.lbl_voice)
        vl.addWidget(self.chk_tts)
        vl.addLayout(vrow)
        lay.addWidget(voice_box)

        self.btn_apply = QPushButton("Apply changes to this question")
        self.btn_apply.clicked.connect(self.on_apply_question)
        lay.addWidget(self.btn_apply)
        lay.addStretch(1)
        self._editor = w
        return w

    # ---------------------------------------------------------------- helpers
    def status(self, msg: str) -> None:
        self.statusBar().showMessage(msg)

    def _set_enabled(self, on: bool) -> None:
        for wdg in (self.act_save, self.act_build, self._editor):
            wdg.setEnabled(on)

    def _busy(self, on: bool, msg: str = "") -> None:
        self.setEnabled(not on)
        if msg:
            self.status(msg)

    # ---------------------------------------------------------------- actions
    def on_extract_iso(self) -> None:
        iso, _ = QFileDialog.getOpenFileName(self, "Select Buzz! ISO", "",
                                             "ISO images (*.iso *.ISO)")
        if not iso:
            return
        wsdir = QFileDialog.getExistingDirectory(self, "Choose empty workspace folder")
        if not wsdir:
            return
        self._busy(True, f"Extracting {os.path.basename(iso)} …")
        self._thread, _ = run_in_thread(
            self, Workspace.create_from_iso, iso, wsdir,
            on_done=self._after_open, on_error=self._on_error,
            on_progress=self.status)

    def on_open_workspace(self) -> None:
        wsdir = QFileDialog.getExistingDirectory(self, "Open workspace folder")
        if not wsdir:
            return
        self._busy(True, "Loading workspace …")
        self._thread, _ = run_in_thread(
            self, Workspace.load, wsdir,
            on_done=self._after_open, on_error=self._on_error)

    def _after_open(self, ws: Workspace) -> None:
        self.ws = ws
        self._busy(False)
        self._set_enabled(True)
        self._populate_tree()
        nq = sum(len(p.questions) for p in ws.iter_packs())
        self.status(f"{ws.project.name}: {len(ws.packs)} packs, {nq} questions.")

    def _on_error(self, msg: str) -> None:
        self._busy(False)
        QMessageBox.critical(self, "Error", msg)
        self.status("Error: " + msg)

    def _populate_tree(self) -> None:
        """Category (channel) → Theme (subject) → Round → Questions."""
        from ..core.subjects import (CHANNEL_ORDER, category_of_subject,
                                     channel_index, subject_number)
        self.tree.clear()
        cats: dict[int, QTreeWidgetItem] = {}      # channel index -> item
        themes: dict[int, QTreeWidgetItem] = {}    # subject number -> item

        # order: channel (game order) → subject number → round type. Ranking is
        # driven by the subject number, so it survives category/theme renames.
        ordered = sorted(self.ws.packs,
                         key=lambda n: (channel_index(subject_number(n) or 80),
                                        subject_number(n) or 99,
                                        self.ws.get_pack(n).round_type))
        for name in ordered:
            pack = self.ws.get_pack(name)
            n = subject_number(name)
            ci_key = channel_index(n) if n else 99
            canon_cat = category_of_subject(n) if n else (pack.chain or "Autres")
            cat = pack.chain or canon_cat
            theme = pack.subject_name or pack.subject or "?"
            if ci_key not in cats:
                ci = QTreeWidgetItem([cat])
                if n:
                    ci.setData(0, _ROLE_CAT, canon_cat)
                self.tree.addTopLevelItem(ci)
                cats[ci_key] = ci
            tkey = n if n else -id(pack)
            if tkey not in themes:
                ti = QTreeWidgetItem([theme])
                if n:
                    ti.setData(0, _ROLE_THEME, n)
                cats[ci_key].addChild(ti)
                themes[tkey] = ti
            pitem = QTreeWidgetItem([f"{pack.round_type}  ({len(pack.questions)})"])
            pitem.setData(0, _ROLE_PACK, name)
            themes[tkey].addChild(pitem)
            for q in pack.questions:
                label = (q.text[:60] or f"(question {q.index})")
                qi = QTreeWidgetItem([f"{q.index:>3}  {label}"])
                qi.setData(0, _ROLE_PACK, name)
                qi.setData(0, _ROLE_QIDX, q.index)
                pitem.addChild(qi)

    def _on_select(self) -> None:
        items = self.tree.selectedItems()
        if not items:
            return
        it = items[0]
        cat = it.data(0, _ROLE_CAT)
        theme = it.data(0, _ROLE_THEME)
        if theme is not None:
            self._load_name("theme", theme)
            return
        if cat is not None:
            self._load_name("cat", cat)
            return
        pack = it.data(0, _ROLE_PACK)
        qidx = it.data(0, _ROLE_QIDX)
        if pack is None or qidx is None:
            return
        self._load_question(pack, qidx)

    def _load_name(self, kind: str, key) -> None:
        """Show the rename panel for a Category (kind='cat') or Theme node."""
        self._name_target = (kind, key)
        if kind == "theme":
            cur = self.ws.theme_name(key)
            self.lbl_name_kind.setText(f"Theme {key}")
        else:
            cur = self.ws.category_name(key)
            self.lbl_name_kind.setText("Category")
        self.ed_name.setText(cur)
        self.name_box.setVisible(True)
        self._editor_form_visible(False)

    def _editor_form_visible(self, on: bool) -> None:
        """Toggle the question editor widgets (hidden while renaming)."""
        for wdg in (self.btn_apply,):
            wdg.setVisible(on)
        # the group boxes
        for box in (self._editor.findChildren(QGroupBox)):
            if box is not self.name_box:
                box.setVisible(on)
        if on:
            self.name_box.setVisible(False)

    def on_apply_name(self) -> None:
        if not self._name_target:
            return
        kind, key = self._name_target
        name = self.ed_name.text()
        if kind == "theme":
            self.ws.set_theme_name(key, name)
        else:
            self.ws.set_category_name(key, name)
        self.ws.save()
        self._populate_tree()
        self.status(f"Renamed {kind} -> {name!r} (rebuild to apply in-game).")

    def on_revert_name(self) -> None:
        if not self._name_target:
            return
        self.ed_name.setText("")
        self.on_apply_name()

    def _load_question(self, pack: str, qidx: int) -> None:
        self._name_target = None
        self._editor_form_visible(True)
        self._current = (pack, qidx)
        q = self.ws.get_pack(pack).questions[qidx]
        self.ed_question.setPlainText(q.text)
        self.ed_intro.setText(q.intro)
        self.ed_intro.setEnabled("intro" in q.columns)
        ptb = q.is_pointstealer

        # Text answers vs scrolling answer images.
        ans = q.answers
        for i, e in enumerate(self.ed_a):
            e.setText("" if ptb else (ans[i] if i < len(ans) else ""))
            self._form.setRowVisible(self._answer_row0 + i, not ptb)
        self.img_box.setVisible(ptb)
        self.media_box.setVisible(not ptb)
        if ptb:
            roles = ["① Correct answer", "② Wrong", "③ Wrong", "④ Wrong"]
            for k, ai in enumerate(q.answer_images):
                src = "original" if not ai.is_replaced else ai.source
                self.img_labels[k].setText(
                    f"{roles[k]}  ·  pics002 #{ai.frame}\n{src}")
                self.img_reverts[k].setEnabled(ai.is_replaced)

        m = q.media
        slot = ""
        if m.type == MediaType.PICTURE:
            slot = f"{m.atlas} frame {m.frame}"
        elif m.clip_id:
            slot = str(m.clip_id)
        src = "original" if not m.is_replaced else m.source
        self.lbl_media.setText(f"Type: {m.type.value}   Slot: {slot or '—'}\n"
                               f"Source: {src}")
        has_media = m.type != MediaType.NONE
        self.btn_replace.setEnabled(has_media)
        self.btn_revert.setEnabled(has_media and m.is_replaced)

        v = q.voice
        has_slot = v.vo_id is not None
        rec = "recorded" if v.recorded else "no original recording"
        vsrc = ("TTS" if v.tts.enabled
                else "original" if not v.is_replaced else v.source)
        note = ""
        if v.is_replaced and not v.recorded:
            note = "\n⚠ text-only question — confirm \"add\" at build to voice it"
        self.lbl_voice.setText(
            f"File: {v.filename or '—'} ({rec})\nSource: {vsrc}{note}")
        self.chk_tts.blockSignals(True)
        self.chk_tts.setChecked(v.tts.enabled)
        self.chk_tts.blockSignals(False)
        self.chk_tts.setEnabled(has_slot)
        self.btn_voice.setEnabled(has_slot)
        self.btn_voice_revert.setEnabled(has_slot and v.is_replaced)

    def on_apply_question(self) -> None:
        if not self._current:
            return
        pack, qidx = self._current
        q = self.ws.get_pack(pack).questions[qidx]
        q.text = self.ed_question.toPlainText()
        if "intro" in q.columns:
            q.intro = self.ed_intro.text()
        # Pointstealer "answers" are images (adt_* are numeric refs we must not
        # touch); only write back editable text answers for other round types.
        if not q.is_pointstealer:
            ans_cols = ([c for c in ("correct", "wrong1", "wrong2", "wrong3")
                         if c in q.columns]
                        or [c for c in ("answer1", "answer2", "answer3",
                                        "answer4") if c in q.columns])
            for c, e in zip(ans_cols, self.ed_a):
                q.values[c] = e.text()
        self.ws.save()
        self._populate_tree()
        self.status(f"Saved {pack}#{qidx}.")

    def on_replace_media(self) -> None:
        if not self._current:
            return
        pack, qidx = self._current
        q = self.ws.get_pack(pack).questions[qidx]
        sub_filter = _ASSET_FILTERS.get(q.media.type)
        if not sub_filter:
            return
        sub, flt = sub_filter
        src, _ = QFileDialog.getOpenFileName(self, "Choose asset", "", flt)
        if not src:
            return
        import shutil
        dst_dir = self.ws.asset_subdir(sub)
        os.makedirs(dst_dir, exist_ok=True)
        dst = os.path.join(dst_dir, f"{pack}_{qidx}{os.path.splitext(src)[1]}")
        shutil.copyfile(src, dst)
        q.media.source = os.path.relpath(dst, self.ws.path)
        self.ws.save()
        self._load_question(pack, qidx)
        self.status(f"Linked asset for {pack}#{qidx}.")

    def on_revert_media(self) -> None:
        if not self._current:
            return
        pack, qidx = self._current
        q = self.ws.get_pack(pack).questions[qidx]
        q.media.source = "original"
        self.ws.save()
        self._load_question(pack, qidx)

    def on_replace_answer_image(self, idx: int) -> None:
        if not self._current:
            return
        pack, qidx = self._current
        q = self.ws.get_pack(pack).questions[qidx]
        if idx >= len(q.answer_images):
            return
        src, _ = QFileDialog.getOpenFileName(
            self, f"Choose answer image {idx + 1}", "",
            "Images (*.png *.jpg *.jpeg *.bmp)")
        if not src:
            return
        import shutil
        dst_dir = self.ws.asset_subdir("images")
        os.makedirs(dst_dir, exist_ok=True)
        ext = os.path.splitext(src)[1]
        dst = os.path.join(dst_dir, f"{pack}_{qidx}_ans{idx}{ext}")
        shutil.copyfile(src, dst)
        q.answer_images[idx].source = os.path.relpath(dst, self.ws.path)
        self.ws.save()
        self._load_question(pack, qidx)
        self.status(f"Linked answer image {idx + 1} for {pack}#{qidx}.")

    def on_revert_answer_image(self, idx: int) -> None:
        if not self._current:
            return
        pack, qidx = self._current
        q = self.ws.get_pack(pack).questions[qidx]
        if idx < len(q.answer_images):
            q.answer_images[idx].source = "original"
            self.ws.save()
            self._load_question(pack, qidx)

    def on_replace_voice(self) -> None:
        if not self._current:
            return
        pack, qidx = self._current
        q = self.ws.get_pack(pack).questions[qidx]
        src, _ = QFileDialog.getOpenFileName(
            self, "Choose voiceover audio", "",
            "Audio (*.wav *.mp3 *.ogg *.flac *.m4a)")
        if not src:
            return
        import shutil
        dst_dir = self.ws.asset_subdir("speech")
        os.makedirs(dst_dir, exist_ok=True)
        dst = os.path.join(dst_dir, f"{pack}_{qidx}{os.path.splitext(src)[1]}")
        shutil.copyfile(src, dst)
        q.voice.source = os.path.relpath(dst, self.ws.path)
        q.voice.tts.enabled = False
        self.ws.save()
        self._load_question(pack, qidx)

    def on_toggle_tts(self, checked: bool) -> None:
        if not self._current:
            return
        pack, qidx = self._current
        q = self.ws.get_pack(pack).questions[qidx]
        q.voice.tts.enabled = checked
        if checked:
            q.voice.source = "original"
        self.ws.save()
        self._load_question(pack, qidx)

    def on_revert_voice(self) -> None:
        if not self._current:
            return
        pack, qidx = self._current
        q = self.ws.get_pack(pack).questions[qidx]
        q.voice.source = "original"
        q.voice.tts.enabled = False
        self.ws.save()
        self._load_question(pack, qidx)

    def on_save(self) -> None:
        if self.ws:
            self.ws.save()
            self.status("Workspace saved.")

    def on_build(self) -> None:
        if not self.ws:
            return
        out, _ = QFileDialog.getSaveFileName(self, "Build modded ISO", "",
                                             "ISO images (*.iso)")
        if not out:
            return
        # Count voiceovers set on questions the game never voiced; offer to add
        # them (adds files + flips the QAK voiced-flag, relocates FRASPEAK).
        pending_new = sum(1 for p in self.ws.iter_packs() for q in p.questions
                          if q.voice.is_replaced and not q.voice.recorded)
        add_new = False
        if pending_new:
            r = QMessageBox.question(
                self, "Voice text-only questions?",
                f"{pending_new} question(s) you set a voiceover for had no "
                "original recording.\n\nAdd them anyway? This writes the new "
                "audio and flips the game's voiced-flag so they play "
                "(grows/relocates the FRASPEAK archive — harmless).",
                QMessageBox.StandardButton.Yes | QMessageBox.StandardButton.No,
                QMessageBox.StandardButton.Yes)
            add_new = r == QMessageBox.StandardButton.Yes
        self.ws.save()
        self._busy(True, "Building ISO (this can take a while) …")
        self._thread, _ = run_in_thread(
            self, self.ws.build, out, add_new_voiceovers=add_new,
            on_done=lambda *_: self._after_build(out),
            on_error=self._on_error, on_progress=self.status)

    def _after_build(self, out: str) -> None:
        self._busy(False)
        size = os.path.getsize(out)
        QMessageBox.information(self, "Done",
                               f"Wrote {out}\n{size:,} bytes")
        self.status(f"Built {out}")
