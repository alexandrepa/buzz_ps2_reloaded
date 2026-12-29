#!/usr/bin/env python3
"""
build_content.py — Build a customised Buzz! ISO from a YAML content file.

The edition of the base ISO is detected (SYSTEM.CNF; `edition: SERIAL` in the YAML forces/checks it) and
its definition (editions/<family>/<serial>.yaml) says where everything is and which keys below are supported:
the channel wheel, themes, media, voices and hidden modes exist on Buzz! Le Plus Malin des Français
(SCES-55386); editing the questions of existing packs (`packs:`, `edit_questions:`) works on every edition.

Everything here relies on mechanisms validated in-game (docs/experiments.md, E1–E5):
  * scripts are written as plain-text Lua (RoundSetup, GameSetup) or patched as bytecode
    (RotaryWheelSetup, which contains functions);
  * the channel wheel = 4 parallel lists (game type prefix, name key, SetGame index, icon);
  * a theme = a text key SUBJECT_* + 8 round packs pXXXXsNN_<round> + its AddRound rows;
  * text keys live in the rounds PAK default.{str,hdr,hst,ndx} (hash = crc32(key) ^ 0x05432108);
  * round packs of any size are rebuilt with resize_pack (structure from a template pack);
  * new question voices are synthesised with Piper and encoded as speech-PAK VGPs.

Content file (YAML) — see example/content.yaml:

  base_iso: ../../original.iso          # paths are relative to the YAML file
  output_iso: ../../buzz_custom.iso
  output_mod_dir: ../../mod/            # optional: also write the changed PAKs as files (disc overlay)
  tts: {voice: fr_FR-siwis-medium}      # optional: binary / voices_dir (default: $PIPER, $PIPER_VOICES)
  channels:                             # the wheel, in order (Zapping is always first)
    Knowledge: {name: "CHAÎNE CULTURE", themes: [p0001s9, p0001s10, bretagne]}
    BestOf:    {name: "CHAÎNE BEST OF", themes: [p0001s1, p0001s5, p0001s13, p0001s17]}
  themes:
    p0001s1:  {name: "ROCK DE LÉGENDE"}             # existing theme: rename
    bretagne:                                        # new theme
      name: "HISTOIRE DE BRETAGNE"
      template: p0001s9                              # packs whose structure is reused
      questions: themes/bretagne.csv                 # question;correct;wrong1;wrong2;wrong3[;media]
  game_plans: {4p: [PointBuilder, FastestFingerFirst, FinalCountdown]}   # optional
  questions_per_round: {PointBuilder: 8}                                  # optional

Existing channels: TVCinema, Music, Sport, Knowledge, Lifestyle. Any other key is a new
channel (game types <Key>Game1p/4p/8p cloned from Knowledge, name key ChannelName<Key>).
Channels omitted from `channels` disappear from the wheel. The Zapping draws from every
theme present on the wheel.

Existing packs (any edition, see docs/content-builder.md):
  packs:
    y3_order: {questions: order.csv}            # replace the text questions (count may change)
    y3_trivia_nonasset: {questions: more.csv, mode: append}
  edit_questions: edits.csv                     # id;texts... change single questions, wherever they are
  voices: drop                                  # edited questions: drop (default) or keep the old voice

Usage: python3 build_content.py content.yaml [--dry-run] [--edition SERIAL]
"""
import argparse
import csv
import hashlib
import os
import re
import shutil
import struct
import subprocess
import sys
import tempfile

import yaml

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, '..', '..'))
THIRD_PARTY = os.path.join(ROOT, 'third_party')
sys.path.insert(0, os.path.join(ROOT, 'tools', 'analysis'))
sys.path.insert(0, os.path.join(ROOT, 'tools'))
import buzz_iso_audit as A      # noqa: E402
import clu_disasm as D          # noqa: E402
import editions as E            # noqa: E402
import locstr_add as L          # noqa: E402
import pack_edit as PE          # noqa: E402
import resize_pack as R         # noqa: E402

C, T = A.C, A.T
IMAGE_EXT = ('.png', '.jpg', '.jpeg', '.bmp', '.gif', '.webp')
SOUND_EXT = ('.mp3', '.wav', '.ogg', '.flac', '.m4a', '.aac', '.opus')
VIDEO_EXT = ('.mp4', '.avi', '.mkv', '.mov', '.webm', '.mpg', '.mpeg')
MEDIA_ID2_BASE = 900000        # new sound/video files: SONGCLIP Sound/1900000.vgp, media Videos/1900001.rsv ...
SIZES = ('1p', '4p', '8p')
ROUND_FILE = {'PointBuilder': 'pointbuilder', 'FastestFingerFirst': 'fastestfinger', 'BetIt': 'highstakes',
              'TriggerFinger': 'stoptheclock', 'FinalCountdown': 'finalcountdown',
              'PassTheBomb': 'passthebomb', 'PieFight': 'piefight', 'PointStealer': 'pointstealer'}
EXISTING_CHANNELS = {          # exposedName -> (game type prefix, name key, wheel icon)
    'TVCinema': ('TVCinemaGame', 'ChannelNameTV', 'BM2_RULES_ICONS_VS'),
    'Music': ('MusicGame', 'ChannelNameMusic', 'BM2_RULES_ICONS_WOS'),
    'Sport': ('SportGame', 'ChannelNameSport', 'BM2_RULES_ICONS_QF'),
    'Knowledge': ('KnowledgeGame', 'ChannelNameKnowledge', 'BM2_RULES_ICONS_PP'),
    'Lifestyle': ('LifestyleGame', 'ChannelNameLifestyle', 'BM2_RULES_ICONS_NTT'),
}
ZAPPING = ('ChannelHopperGame', 'MenuChannelHopper', 'BM2_RULES_ICONS_PS')
ROW_RE = re.compile(r"AddRound\((\d+), '(\w+)', '(\w+)', '(\w+)', '(\w+)', '(\w+)', '(\w+)', '(\w+)', "
                    r"'(\w+)', (-?\d+), (-?\d+), (-?\d+), '(\w*)'\)$")
ROW_FIELDS = ('id', 'game', 'channel', 'rtype', 'subject', 'pack', 'file', 'plan', 'event',
              'nb', 'x1', 'x2', 'voice')
VOICE_BASE = 300000            # new question voices: Sound/6000300000.vgp ...
VOICE_FILE_BASE = 800000000     # voice_files: voice id of an edited question = this + db id (Sound/6800xxxxxx.vgp)
DB_BASE = 100000               # new question db ids
FR_TEXTS = {                   # generated texts when the edition gives none (edition `texts:`)
    'betit_intro': "CETTE QUESTION PORTE SUR {theme}. PRÊTS, ALORS MISEZ !",
    'pointstealer_auto': "LAQUELLE DE CES IMAGES CORRESPOND À \"{answer}\" ?",
    'other_modes': 'AUTRES MODES',
}


class BuildError(Exception):
    pass


def log(*a):
    print(*a, flush=True)


# ----------------------------------------------------------------------------- ISO / PAK

class Paks:
    """The PAKs the builder edits, by role (rounds, speech, clips, media, scripts: paths from the edition),
    parsed on first use; files can be replaced or added. PAKs are held by disc path: `view(edition)` gives
    the same PAKs seen through another language of the disc (its rounds/speech/media, the shared scripts and
    clips)."""

    def __init__(self, iso, edition=None, _shared=None):
        self.iso = iso
        self.edition = edition or E.detect(iso)
        self._paks, self.changed = _shared if _shared else ({}, set())

    def view(self, edition):
        return Paks(self.iso, edition, (self._paks, self.changed))

    def _load(self, key):
        path = self.edition.pak(key)
        if path not in self._paks:
            with open(self.iso, 'rb') as f:
                lba, size, rec = T.iso_find(f, path)
                f.seek(lba * T.SECTOR)
                entries, contents, pad = T.parse_pak(f.read(size))
            self._paks[path] = {'lba': lba, 'size': size, 'rec': rec, 'entries': entries,
                                'contents': contents, 'pad': pad}
        return self._paks[path]

    def get(self, key, name):
        return self._load(key)['contents'][name]

    def names(self, key):
        return list(self._load(key)['contents'])

    def has(self, key, name):
        return name in self._load(key)['contents']

    def put(self, key, name, data, like=None):
        p = self._load(key)
        if name not in p['contents']:
            proto = next(e for e in p['entries'] if not e['is_dir'] and
                         (like is None or e['name'].startswith(like)))
            e = dict(proto)
            e['name'] = name
            p['entries'].append(e)
        p['contents'][name] = data
        self.changed.add(self.edition.pak(key))

    def write_dir(self, out_dir):
        """Changed PAKs as plain files under OUT_DIR, at their disc paths (a file overlay of the disc, e.g.
        PS2X_MOD_DIR of the native port)."""
        for path in sorted(self.changed, key=E.Edition.pak_key):
            p = self._paks[path]
            dst = os.path.join(out_dir, *path.split('/'))
            os.makedirs(os.path.dirname(dst), exist_ok=True)
            with open(dst, 'wb') as fh:
                fh.write(T.build_pak(p['entries'], lambda n, c=p['contents']: c[n], p['pad']))
            log(f'  {dst}')

    def write(self, out):
        shutil.copyfile(self.iso, out)
        end_lba = (os.path.getsize(out) + T.SECTOR - 1) // T.SECTOR
        with open(out, 'r+b') as f:
            for path in sorted(self.changed, key=E.Edition.pak_key):     # PAK name order (relocation LBAs)
                p = self._paks[path]
                blob = T.build_pak(p['entries'], lambda n, c=p['contents']: c[n], p['pad'])
                old = (p['size'] + T.SECTOR - 1) // T.SECTOR
                new = (len(blob) + T.SECTOR - 1) // T.SECTOR
                if new <= old:
                    lba = p['lba']
                    f.seek(lba * T.SECTOR)
                    f.write(blob + b'\0' * (old * T.SECTOR - len(blob)))
                else:
                    lba = end_lba
                    f.seek(lba * T.SECTOR)
                    f.write(blob + b'\0' * (new * T.SECTOR - len(blob)))
                    end_lba += new
                f.seek(p['rec'] + 2)
                f.write(struct.pack('<I', lba) + struct.pack('>I', lba))
                f.seek(p['rec'] + 10)
                f.write(struct.pack('<I', len(blob)) + struct.pack('>I', len(blob)))
                log(f'  {path}: {len(blob):,} bytes' + (' (relocated)' if lba != p['lba'] else ''))


# ----------------------------------------------------------------------------- scripts

def script_text(data):
    """A .clu as Lua source lines (bytecode is converted, text is kept)."""
    if data[:4] == b'\x1bLua':
        return D.emit_lua(D.load(data)).splitlines()
    return data.decode('latin1').splitlines()


def parse_rows(lines):
    rows, other = [], []
    for line in lines:
        m = ROW_RE.match(line.strip())
        if m:
            r = dict(zip(ROW_FIELDS, m.groups()))
            for k in ('id', 'nb', 'x1', 'x2'):
                r[k] = int(r[k])
            rows.append(r)
        elif line.strip() and not line.startswith('--'):
            other.append(line)
    return rows, other


def row_line(r):
    return (f"AddRound({r['id']}, '{r['game']}', '{r['channel']}', '{r['rtype']}', '{r['subject']}', "
            f"'{r['pack']}', '{r['file']}', '{r['plan']}', '{r['event']}', {r['nb']}, {r['x1']}, "
            f"{r['x2']}, '{r['voice']}')")


def parse_games(lines):
    """GameSetup -> ordered {game: {'add': line, 'plan': [(round, x)]}}."""
    games = {}
    for line in lines:
        m = re.match(r"AddGame\('(\w+)', (.*)\)$", line.strip())
        if m:
            games[m.group(1)] = {'args': m.group(2), 'plan': []}
            continue
        m = re.match(r"AddGamePlanRounds\('(\w+)', '(\w+)', (-?\d+)\)$", line.strip())
        if m:
            games[m.group(1)]['plan'].append((m.group(2), int(m.group(3))))
    return games


def games_lines(games):
    out = []
    for g, d in games.items():
        out.append(f"AddGame('{g}', {d['args']})")
        out += [f"AddGamePlanRounds('{g}', '{r}', {x})" for r, x in d['plan']]
    return out


HIDDEN_GAMES = ('PointBuilderOnly', 'PassTheBombOnly', 'FastestFingerOnly', 'PieFightOnly', 'PointStealerOnly',
                'BetItOnly', 'FinalCountdownOnly', 'StopTheClockOnly',      # cheat menu (GameSetup has them)
                'TeamGame', 'QuickFireQuizMultiplayerGame', 'CustomGame')   # "autres modes" (not in GameSetup)
# rounds offered by PARTIE PERSO (multiplayer ones; TriggerFinger is a 1-player round): type -> name text key
CUSTOM_ROUNDS = [('PointBuilder', 'RoundNamePointBuilder'), ('PassTheBomb', 'RoundNamePassTheBomb'),
                 ('FastestFingerFirst', 'RoundNameFastestFinger'), ('PieFight', 'RoundNamePieFight'),
                 ('PointStealer', 'RoundNamePointStealer'), ('BetIt', 'RoundNameBetIt'),
                 ('FinalCountdown', 'RoundNameFinalCountdown')]


def _find_code(f, *pattern):
    """Index of the first run of instructions matching PATTERN = (opcode, constant or None)..."""
    for i in range(len(f.code) - len(pattern) + 1):
        if all(D.OPS[f.code[i + k] & 0x3F] == op and (c is None or f.consts[f.code[i + k] >> 14] == c)
               for k, (op, c) in enumerate(pattern)):
            return i
    raise BuildError(f'MenuDefinition: pattern not found {pattern}')


def patch_hidden_menus(data):
    """MenuDefinition.clu bytecode (validated E11/E12): cheat menu on the main menu red button
    (IsFinalBuild() -> false) and otherModesMenu (TEAM PLAY / PARTIE PERSO / QUICKFIRE QUIZ) on YELLOW."""
    top = D.load(data)
    f = top.protos[0]
    i = _find_code(f, ('GETGLOBAL', 'IsFinalBuild'), ('CALL', None))
    f.code[i:i + 2] = [D.enc_abc('LOADBOOL', 0, 0, 0), D.enc_abc('MOVE', 0, 0, 0)]
    j = _find_code(f, ('GETGLOBAL', 'mainMenu'), ('SELF', None), ('GETGLOBAL', 'GREEN'),
                   ('GETGLOBAL', 'optionsMenu'), ('LOADK', 'MenuOptions'), ('CALL', None))
    block = list(f.code[j:j + 6])
    for k, new in ((2, 'YELLOW'), (3, 'otherModesMenu'), (4, 'MenuOtherModes')):
        block[k] = (block[k] & 0x3FFF) | (D.const_index(f, new) << 14)
    D.insert_code(f, j + 6, block)
    return D.dump_bytes(top)


def unluac(data):
    """Lua source of a .clu (tools/unluac.jar; variable names are lost, structure is kept)."""
    with tempfile.NamedTemporaryFile(suffix='.clu', delete=False) as tmp:
        tmp.write(data)
    try:
        jar = os.environ.get('UNLUAC_JAR') or os.path.join(THIRD_PARTY, 'unluac.jar')
        if not os.path.exists(jar):
            raise BuildError(f'unluac not found ({jar}): download unluac.jar (https://sourceforge.net/projects/unluac/) '
                             'into third_party/ or set UNLUAC_JAR (needed by hidden_modes)')
        r = subprocess.run(['java', '-jar', jar, tmp.name],
                           capture_output=True, text=True, encoding='latin1')
    finally:
        os.unlink(tmp.name)
    if r.returncode:
        raise BuildError(f'unluac failed: {r.stderr[-300:]}')
    return r.stdout


def patch_custom_game(data):
    """CustomGameMenu.clu -> Lua text for the French rounds. The original (from Buzz! Music) maps
    round names to texts and rebuilds the CustomGame plan with an old 12-argument AddRound for
    NameThatBand, WallOfSound...; both are replaced: names -> CUSTOM_ROUNDS text keys, plan ->
    AddGamePlanRounds('CustomGame', type, 8 for FinalCountdown else 0). The plan is only appended to:
    the ticked rounds of one custom game per session (a second custom game would add its rounds after)."""
    src = unluac(data)
    lines = src.split('\n')
    table = '\n'.join([
        'CustomGameRoundTypes = {' + ', '.join(f'{t.lower()} = {{"{t}", "{k}"}}' for t, k in CUSTOM_ROUNDS) + '}',
        # the native round list (FinaliseCustomGame / AddRoundTypeForCustomGame) resolves every entry to the
        # first round type on this disc: the list is kept in Lua instead (only this script uses these)
        'CustomGameRoundList = {' + ', '.join(f'"{t.lower()}"' for t, _ in CUSTOM_ROUNDS) + '}',
        'CustomGameToggles = {}',
        'function GetNumberOfRoundsInCustomGame() return #CustomGameRoundList end',
        'function GetRoundNameAndToggleState(i)',
        '  local n = CustomGameRoundList[i]',
        '  if n == nil then return nil, false end',
        '  if CustomGameToggles[i] == nil then CustomGameToggles[i] = true end',
        '  return n, CustomGameToggles[i]',
        'end',
        'function SetRoundToggleState(i, s) CustomGameToggles[i] = s end'])
    # 1. GetNamedTextFromRoundName
    a = next(i for i, l in enumerate(lines) if l.startswith('function L0_1(A0_2)'))
    b = next(i for i, l in enumerate(lines) if l.strip() == 'GetNamedTextFromRoundName = L0_1')
    lines[a:b] = [table, 'function L0_1(A0_2)', '  local r = CustomGameRoundTypes[A0_2]',
                  '  if r then', '    return r[2]', '  end', '  return "CantFindRoundName_?"', 'end', '']
    # 2. ClearGameRounds('CustomGame') breaks the game on this disc (validated: it starts then returns
    #    to the position screen): CustomGame has an empty plan in GameSetup instead
    c = next(i for i, l in enumerate(lines) if l.strip() == 'L6_2 = ClearGameRounds')
    lines[c] = lines[c].replace('ClearGameRounds', 'function() end   -- ClearGameRounds: see build_content.py')
    # 3. the if/elseif AddRound chain
    a = next(i for i, l in enumerate(lines) if l.strip() == 'if L11_2 == "namethatband" then')
    indent = lines[a][:len(lines[a]) - len(lines[a].lstrip())]
    b = next(i for i in range(a + 1, len(lines)) if lines[i] == indent + 'end')
    lines[a:b + 1] = [indent + 'if CustomGameRoundTypes[L11_2] then',
                      indent + '  AddGamePlanRounds("CustomGame", CustomGameRoundTypes[L11_2][1], '
                               'L11_2 == "finalcountdown" and 8 or 0)',
                      indent + 'end']
    text = '-- CustomGameMenu.lua (PARTIE PERSO) rewritten by tools/content_builder/build_content.py\n' + '\n'.join(lines)
    if 'AddRound(' in text.replace('AddGamePlanRounds', '') or 'L13_2 = AddRound' in text:
        raise BuildError('CustomGameMenu: old AddRound calls left')
    lua_check(text, 'CustomGameMenu')
    return text.encode('latin1')


SINGLE_ROUND_GAMES = {'PointBuilderOnly': 'PointBuilder', 'PassTheBombOnly': 'PassTheBomb',
                      'FastestFingerOnly': 'FastestFingerFirst', 'PieFightOnly': 'PieFight',
                      'PointStealerOnly': 'PointStealer', 'BetItOnly': 'BetIt',
                      'FinalCountdownOnly': 'FinalCountdown', 'StopTheClockOnly': 'TriggerFinger'}
QUICKFIRE_GAME = 'QuickFireQuizMultiplayerGame'
QUICKFIRE_ROUND = 'QuickFireQuiz'          # name tested by FastestFingerFirstRound (IsCurrentRound)
QUICKFIRE_COUNTS = range(10, 101, 10)      # the menu offers 10..100 questions: one game type per count


def patch_quickfire(paks):
    """Real QUICKFIRE QUIZ (one Fastest-Finger round of N questions, N from the menu).
    On this disc the menu calls AdvancedCapNumberOfRoundIterations(N) (undefined: the choice was lost) and
    no QuickFireQuiz round type / package exists. A Lua global does not survive until the game (validated:
    the round went on past 50 questions), so the function selects the game type
    QuickFireQuizMultiplayerGame<N> whose AddRound rows ask N questions. Also adds the QuickFireQuiz
    package (copy of FastestFingerFirst's) and round type."""
    setup = unluac(paks.get('scripts', 'Scripts/QuickfireQuizSetup.clu'))
    setup = ('-- QuickfireQuizSetup.lua patched by tools/content_builder/build_content.py\n'
             f"function AdvancedCapNumberOfRoundIterations(n) SetGameTypeName('{QUICKFIRE_GAME}' .. n) end\n" + setup)
    lua_check(setup, 'QuickfireQuizSetup')
    paks.put('scripts', 'Scripts/QuickfireQuizSetup.clu', setup.encode('latin1'))

    pk = unluac(paks.get('scripts', 'Scripts/RoundPackages.clu'))
    pk = ('-- RoundPackages.lua patched by tools/content_builder/build_content.py\n' + pk + '\n'
          'local DefineRoundPackages_original = DefineRoundPackages\n'
          'function DefineRoundPackages()\n'
          '  DefineRoundPackages_original()\n'
          f"  NewPackage('{QUICKFIRE_ROUND}')\n"
          "  AddPackageData_RWStream('CA_COM')\n"
          "  AddPackageData_RWStream('BS_BTV_AUDIENCE_' .. Localisation.GetCurrentGameFlagCode())\n"
          "  AddPackageData_RuntimeRWStreams('%s_Anims01')\n"
          "  AddPackageData_RuntimeRoundFile('FastestFingerFirst')\n"
          'end\n')
    lua_check(pk, 'RoundPackages')
    paks.put('scripts', 'Scripts/RoundPackages.clu', pk.encode('latin1'))

    rt = script_text(paks.get('scripts', 'Scripts/RoundTypes.clu'))
    fff = next(l for l in rt if l.startswith("AddRoundType('FastestFingerFirst',"))
    qf = fff.replace("'FastestFingerFirst', 3, 'FastestFingerFirstRoundStart'",
                     f"'{QUICKFIRE_ROUND}', 31, 'QuickFireQuizRoundStart'", 1)
    if qf == fff:
        raise BuildError('RoundTypes: unexpected FastestFingerFirst line')
    rt_text = '\n'.join(['-- RoundTypes.lua generated by tools/content_builder/build_content.py'] + rt + [qf]) + '\n'
    lua_check(rt_text, 'RoundTypes')
    paks.put('scripts', 'Scripts/RoundTypes.clu', rt_text.encode('latin1'))


def lua_check(text, label):
    if shutil.which('luac5.1'):
        with tempfile.NamedTemporaryFile('w', suffix='.lua', delete=False, encoding='latin1') as fh:
            fh.write(text)
        r = subprocess.run(['luac5.1', '-p', fh.name], capture_output=True, text=True)
        os.unlink(fh.name)
        if r.returncode:
            raise BuildError(f'{label}: Lua syntax error: {r.stderr.strip()}')


# ----------------------------------------------------------------------------- content

def read_questions(path, upper=True):
    """[question, correct, w1, w2, w3, media path or None] per CSV line (media relative to the CSV:
    image, sound or video, chosen by extension)."""
    out = []
    with open(path, encoding='utf-8-sig', newline='') as fh:
        for row in csv.reader(fh, delimiter=';'):
            if not row or row[0].startswith('#') or row[0].strip().lower() in ('question', 'q'):
                continue
            row = [c.strip() for c in row]
            if len(row) < 5 or not all(row[:5]):
                raise BuildError(f'{path}: line needs question;correct;wrong1;wrong2;wrong3: {row}')
            image = os.path.join(os.path.dirname(os.path.abspath(path)), row[5]) if len(row) > 5 and row[5] else None
            if image and not os.path.exists(image):
                raise BuildError(f'{path}: media not found: {image}')
            if image and not image.lower().endswith(IMAGE_EXT + SOUND_EXT + VIDEO_EXT):
                raise BuildError(f'{path}: unknown media type (extension): {image}')
            out.append([c.upper() if upper else c for c in row[:5]] + [image])
    if not out:
        raise BuildError(f'{path}: no questions')
    return out


def read_pointstealer(path, upper=True):
    """[question, [correct image, wrong1, wrong2, wrong3]] per CSV line (images relative to the CSV)."""
    out = []
    with open(path, encoding='utf-8-sig', newline='') as fh:
        for row in csv.reader(fh, delimiter=';'):
            if not row or row[0].startswith('#') or row[0].strip().lower() in ('question', 'q'):
                continue
            row = [c.strip() for c in row]
            if len(row) < 5 or not all(row[:5]):
                raise BuildError(f'{path}: line needs question;correct_image;wrong1;wrong2;wrong3: {row}')
            imgs = [os.path.join(os.path.dirname(os.path.abspath(path)), c) for c in row[1:5]]
            for i in imgs:
                if not os.path.exists(i):
                    raise BuildError(f'{path}: image not found: {i}')
            out.append([row[0].upper() if upper else row[0], imgs])
    if not out:
        raise BuildError(f'{path}: no questions')
    return out


def auto_pointstealer(items, text=FR_TEXTS['pointstealer_auto']):
    """Pointstealer questions made from the theme's picture questions: 'which image shows <answer>?',
    the 3 wrong pictures taken from the other picture questions."""
    pics = [it for it in items if 'image' in it]
    out = []
    for k, it in enumerate(pics):
        others = [p['image'] for p in pics if p['frame'] != it['frame']]
        wrong = [others[(k + j) % len(others)] for j in range(3)]
        out.append([text.format(answer=it['texts'][2]), [it['image']] + wrong])
    return out


class Pictures:
    """New question pictures. Picture questions: one frame appended to the media PAK's Videos/pics001.rsv (E7: the game
    reads frames past 405). Pointstealer: one 5-frame block appended to Videos/pics002.rsv ([2x2 overview,
    4 answers], see resize_pack.pointstealer_block_frames). Images are letterboxed to 320x240 and IPU-encoded
    once (cache by content)."""

    def __init__(self, paks, cache):
        import rsv_tool
        self.rt, self.paks, self.cache = rsv_tool, paks, cache
        os.makedirs(cache, exist_ok=True)
        self.tmp = tempfile.mkdtemp()
        self.rsv, self.first, self.frames = {}, {}, {}

    def _atlas(self, name):
        if name not in self.rsv:
            src = os.path.join(self.tmp, name + '.rsv')
            open(src, 'wb').write(self.paks.get('media', f'Videos/{name}.rsv'))
            self.rsv[name] = self.rt.RSVFile(src)
            self.first[name] = self.rsv[name].num_frames
        return self.rsv[name]

    def _card(self, path, w, h):
        from PIL import Image
        img = Image.open(path).convert('RGB')
        img.thumbnail((w, h), Image.LANCZOS)
        card = Image.new('RGB', (w, h))
        card.paste(img, ((w - img.width) // 2, (h - img.height) // 2))
        return card

    def _ipu(self, key, make):
        ipu = os.path.join(self.cache, key + '.ipu')
        if not os.path.exists(ipu):
            png = os.path.join(self.tmp, key + '.png')
            make().save(png)
            open(ipu, 'wb').write(self.rt.encode_image_to_ipu(png, 320, 240, 3))
        return open(ipu, 'rb').read()

    def _append(self, name, data):
        rsv = self._atlas(name)
        rsv.frame_data.append(data)
        rsv.num_frames = len(rsv.frame_data)
        return rsv.num_frames - 1

    @staticmethod
    def _key(path):
        return hashlib.sha1(open(path, 'rb').read()).hexdigest()[:16]

    def add(self, path):
        """pics001 frame index showing image PATH (the same image is stored once)."""
        key = self._key(path)
        if ('pics001', key) not in self.frames:
            data = self._ipu(key, lambda: self._card(path, 320, 240))
            self.frames[('pics001', key)] = self._append('pics001', data)
        return self.frames[('pics001', key)]

    def add_block(self, paths):
        """pics002 block number N for a pointstealer question (PATHS = correct, wrong1, wrong2, wrong3)."""
        from PIL import Image
        rsv = self._atlas('pics002')
        n = (rsv.num_frames - 1) // 5 + 1
        if R.pointstealer_block_frames(n)[0] != rsv.num_frames:
            raise BuildError(f'pics002.rsv has {rsv.num_frames} frames: not aligned on 5-frame blocks')
        keys = [self._key(p) for p in paths]

        def overview():
            grid = Image.new('RGB', (320, 240))
            for j, p in enumerate(paths):
                grid.paste(self._card(p, 160, 120), ((j % 2) * 160, (j // 2) * 120))
            return grid
        self._append('pics002', self._ipu('grid_' + hashlib.sha1(''.join(keys).encode()).hexdigest()[:16], overview))
        for p, key in zip(paths, keys):
            self._append('pics002', self._ipu(key, lambda p=p: self._card(p, 320, 240)))
        return n

    def commit(self):
        for name, rsv in self.rsv.items():
            if rsv.num_frames != self.first[name]:
                out = os.path.join(self.tmp, name + '_new.rsv')
                rsv.save(out)
                self.paks.put('media', f'Videos/{name}.rsv', open(out, 'rb').read())
                log(f'  {name}.rsv: {self.first[name]} -> {rsv.num_frames} frames')


class Clips:
    """New sound / video question media. Sound: SONGCLIP Sound/1%06d.vgp (Sony VAG ADPCM 22050 Hz mono,
    tools/audio_to_vgp.py); video: media PAK Videos/1%06d.rsv (IPU + embedded stereo ADPCM, tools/video_to_rsv.py).
    id2 numbers from MEDIA_ID2_BASE; files encoded once (cache by content + duration)."""

    def __init__(self, paks, cache, duration, done=None):
        self.paks, self.cache, self.duration = paks, cache, duration
        os.makedirs(cache, exist_ok=True)
        # DONE is shared between the languages of a disc: a clip keeps its id2 in every language (sounds go to
        # the shared SONGCLIP once, videos to each language's media PAK)
        self.next_id2, self.done = MEDIA_ID2_BASE, ({} if done is None else done)

    def add(self, path):
        """(resource type, id2) for media file PATH."""
        video = path.lower().endswith(VIDEO_EXT)
        key = hashlib.sha1(open(path, 'rb').read()).hexdigest()[:16] + f'_{self.duration}'
        out = os.path.join(self.cache, key + ('.rsv' if video else '.vgp'))
        if not os.path.exists(out):
            tool = 'video_to_rsv.py' if video else 'audio_to_vgp.py'
            log(f'  encoding {os.path.basename(path)} ({tool}, {self.duration} s)')
            r = subprocess.run([sys.executable, os.path.join(ROOT, 'tools', tool), path, out + '.tmp',
                                '--duration', str(self.duration)], capture_output=True, text=True)
            if r.returncode or not os.path.exists(out + '.tmp'):
                raise BuildError(f'{tool} failed on {path}: {(r.stderr or r.stdout)[-400:]}')
            os.replace(out + '.tmp', out)
        if (video, key) in self.done:
            id2 = self.done[(video, key)][1]
            if video and not self.paks.has('media', f'Videos/1{id2:06d}.rsv'):
                self.paks.put('media', f'Videos/1{id2:06d}.rsv', open(out, 'rb').read(), like='Videos/1')
            return self.done[(video, key)]
        while self.paks.has('clips', f'Sound/1{self.next_id2:06d}.vgp') or \
                self.paks.has('media', f'Videos/1{self.next_id2:06d}.rsv'):
            self.next_id2 += 1
        id2 = self.next_id2
        self.next_id2 += 1
        if video:
            self.paks.put('media', f'Videos/1{id2:06d}.rsv', open(out, 'rb').read(), like='Videos/1')
        else:
            self.paks.put('clips', f'Sound/1{id2:06d}.vgp', open(out, 'rb').read(), like='Sound/1')
        self.done[(video, key)] = (R.VIDEO if video else R.WAVE, id2)
        return self.done[(video, key)]


class Voices:
    """Piper TTS -> speech-PAK voice VGP (tools/voice.py), cached by text."""

    def __init__(self, cfg, cache, default_voice=None):
        import voice as V
        self.V = V
        cfg = cfg or {}
        self.binary = cfg.get('binary') or os.environ.get('PIPER') or os.path.join(THIRD_PARTY, 'piper', 'piper')
        self.voices_dir = cfg.get('voices_dir') or os.environ.get('PIPER_VOICES') or os.path.join(THIRD_PARTY, 'piper_voices')
        self.voice = cfg.get('voice', default_voice or V.DEFAULT_VOICE)
        try:
            V.find_piper(self.binary if os.path.isfile(self.binary) else None)
            V.voice_model(self.voice, self.voices_dir)
        except V.VoiceError as e:
            raise BuildError(f'{e} -- or use "tts: none" to build without voices')
        self.cache = cache
        os.makedirs(cache, exist_ok=True)

    def render(self, texts):
        """{text: vgp bytes} for every text (batch synthesis, cached)."""
        out, todo = {}, []
        for t in texts:
            key = hashlib.sha1((self.voice + '|' + t).encode()).hexdigest()[:16]
            vgp = os.path.join(self.cache, key + '.vgp')
            if not os.path.exists(vgp):
                todo.append((t, os.path.join(self.cache, key + '.wav'), vgp))
            out[t] = vgp
        if todo:
            log(f'  tts: {len(todo)} voice line(s) with Piper ({self.voice})')
            binary = self.binary if os.path.isfile(self.binary) else None
            self.V.synthesize_batch([(t, w) for t, w, _ in todo], self.voice, binary, self.voices_dir)
            for _, wav, vgp in todo:
                open(vgp, 'wb').write(self.V.encode_voice_vgp(wav))
                os.remove(wav)
        return {t: open(p, 'rb').read() for t, p in out.items()}


WHEEL_KEYS = {'channels': 'channels', 'themes': 'themes', 'hidden_modes': 'hidden_modes',
              'game_plans': 'game_plans', 'questions_per_round': 'game_plans', 'other_modes_name': 'hidden_modes'}
PACK_KEYS = {'packs': 'edit_packs', 'edit_questions': 'edit_packs', 'voice_files': 'edit_packs'}


def resolve_edition(base_iso, cfg, forced=None, language=None):
    """--edition forces; `edition:` in the YAML must match the disc (or names it when it is unknown).
    --language / `language:` picks the language of a disc that has several (default: the first)."""
    language = language or cfg.get('language')
    if forced:
        return E.get(forced, language)
    want = cfg.get('edition')
    try:
        ed = E.detect(base_iso, language)
    except E.EditionError:
        if not want:
            raise
        return E.get(want, language)
    if want and E.get(want).serial != ed.serial:
        raise BuildError(f'edition: {want} in the content file, but {base_iso} is {ed.serial} ({ed.name})')
    return ed


def check_features(cfg, ed):
    for key, feat in {**WHEEL_KEYS, **PACK_KEYS}.items():
        if cfg.get(key):
            ed.require(feat, f'`{key}`')


def build(cfg_path, dry_run=False, edition=None, language=None):
    base_dir = os.path.dirname(os.path.abspath(cfg_path))
    cfg = yaml.safe_load(open(cfg_path, encoding='utf-8'))

    def path(p):
        return os.path.normpath(os.path.join(base_dir, p))

    if not cfg.get('output_iso') and not cfg.get('output_mod_dir'):
        raise BuildError('give output_iso (and/or output_mod_dir)')
    base_iso = path(cfg['base_iso'])
    out_iso = path(cfg['output_iso']) if cfg.get('output_iso') else None
    if out_iso and os.path.abspath(base_iso) == os.path.abspath(out_iso):
        raise BuildError('output_iso must differ from base_iso')
    if out_iso:
        os.makedirs(os.path.dirname(os.path.abspath(out_iso)), exist_ok=True)   # fail-free output folder, created up front
    log(f'base: {base_iso}')
    ed = resolve_edition(base_iso, cfg, edition, language)
    log(f'edition: {ed.serial} {ed.name}' + (f' (language {ed.language} of {", ".join(ed.languages)})'
                                              if ed.multilingual else ''))
    check_features(cfg, ed)
    paks = Paks(base_iso, ed)
    wheel = any(k in cfg for k in WHEEL_KEYS)
    if not wheel and not any(cfg.get(k) for k in PACK_KEYS):
        raise BuildError('nothing to build: give `channels` (wheel and themes) and/or `packs` / `edit_questions`')
    if wheel and not build_wheel(cfg, paks, ed, path, dry_run):
        return
    edit_existing_packs(cfg, paks, ed, path, dry_run)
    if dry_run:
        return

    if cfg.get('output_mod_dir'):
        log(f"writing changed PAKs to {path(cfg['output_mod_dir'])}")
        paks.write_dir(path(cfg['output_mod_dir']))
    if not out_iso:
        return
    log(f'writing {out_iso}')
    paks.write(out_iso)
    log('audit:')
    subprocess.run([sys.executable, os.path.join(ROOT, 'tools', 'analysis', 'buzz_iso_audit.py'),
                    base_iso, out_iso, '--only', 'pak,text,voice', '--edition', ed.serial]
                   + (['--language', ed.language] if ed.multilingual else []))


def build_wheel(cfg, paks, ed, path, dry_run):
    """Channels, themes, game plans and hidden modes (editions with the channel wheel). False on dry run."""
    ROUNDS = ed.rounds_prefix

    # --- base data
    rs_lines = script_text(paks.get('scripts', 'Scripts/RoundSetup.clu'))
    rows, rs_other = parse_rows(rs_lines)
    games = parse_games(script_text(paks.get('scripts', 'Scripts/GameSetup.clu')))
    wheel = D.load(paks.get('scripts', 'Scripts/RotaryWheelSetup.clu'))
    loc = {e: paks.get('rounds', f'{ed.string_table}.{e}') for e in ('str', 'hdr', 'hst', 'ndx')}

    existing = {}                       # theme id -> {subject, channel}
    for r in rows:
        tid = r['file'].rsplit('_', 1)[0]
        existing.setdefault(tid, {'subject': r['subject'], 'channel': r['channel']})
    used_numbers = {int(t.split('s')[-1]) for t in existing}

    themes_cfg = cfg.get('themes') or {}
    channels_cfg = cfg.get('channels') or {}
    if not channels_cfg:
        raise BuildError('`channels` is empty: at least one channel is needed on the wheel')

    # --- themes
    strings, themes = {}, {}
    next_number = max(used_numbers) + 1
    new_theme_index = 0
    for ch, chc in channels_cfg.items():
        for tid in chc.get('themes') or []:
            if tid in themes:
                continue
            tc = themes_cfg.get(tid) or {}
            if tid in existing:
                themes[tid] = {'id': tid, 'subject': existing[tid]['subject'], 'source': tid,
                               'channel': existing[tid]['channel'], 'new': False}
                if tc.get('name'):
                    strings[existing[tid]['subject']] = tc['name']
                continue
            if not tc.get('template') or not tc.get('questions') or not tc.get('name'):
                raise BuildError(f'new theme {tid}: needs name, template and questions')
            tpl = tc['template']
            if tpl not in existing:
                raise BuildError(f'theme {tid}: unknown template {tpl}')
            pid = f'p0001s{next_number}'
            next_number += 1
            key = 'SUBJECT_' + re.sub(r'\W', '', tid).upper()
            strings[key] = tc['name']
            themes[tid] = {'id': pid, 'subject': key, 'source': tpl, 'channel': existing[tpl]['channel'],
                           'new': True, 'name': tc['name'], 'csv': path(tc['questions']),
                           'ps_csv': path(tc['pointstealer']) if tc.get('pointstealer') else None,
                           'index': new_theme_index}
            new_theme_index += 1
    for tid in themes_cfg:
        if tid not in themes:
            log(f'  warning: theme {tid} is not on any channel (ignored)')

    # --- wheel / channel game types
    wheel_items = [ZAPPING]
    new_channels = []
    for ch, chc in channels_cfg.items():
        if ch in EXISTING_CHANNELS:
            prefix, namekey, icon = EXISTING_CHANNELS[ch]
        else:
            if not re.match(r'^[A-Za-z][A-Za-z0-9]*$', ch):
                raise BuildError(f'channel id {ch!r}: letters and digits only')
            prefix, namekey, icon = f'{ch}Game', f'ChannelName{ch}', chc.get('icon', 'BM2_RULES_ICONS_PS')
            new_channels.append(prefix)
            if not chc.get('name'):
                raise BuildError(f'new channel {ch}: needs a name')
        if chc.get('name'):
            strings[namekey] = chc['name']
        wheel_items.append((prefix, namekey, icon))
        chc['_prefix'] = prefix

    # --- RoundSetup rows
    by_key = {(r['game'], r['subject'], r['rtype']): r for r in rows}
    max_id = max(r['id'] for r in rows)
    channel_games = {EXISTING_CHANNELS[c][0] for c in EXISTING_CHANNELS} | {p for p in new_channels} | {ZAPPING[0]}
    kept = [r for r in rows if not any(r['game'] == g + s for g in channel_games for s in SIZES)]

    def source_rows(theme, src_prefix=None):
        """Rows of the theme's source subject in its original channel game (or in SRC_PREFIX)."""
        tpl = existing[theme['source']]
        prefix = src_prefix or EXISTING_CHANNELS[tpl['channel']][0]
        return [r for r in rows if r['subject'] == tpl['subject']
                and r['game'] in (prefix + s for s in SIZES)]

    new_rows = []

    def add_rows(game_prefix, theme, src_prefix=None):
        nonlocal max_id
        src = source_rows(theme, src_prefix)
        if not src:
            raise BuildError(f"no AddRound rows found for theme {theme['source']} in {src_prefix or 'its channel'}")
        for r in src:
            nr = dict(r)
            nr['game'] = game_prefix + r['game'][-2:]
            nr['subject'] = theme['subject']
            nr['file'] = theme['id'] + '_' + r['file'].rsplit('_', 1)[1]
            old = by_key.get((nr['game'], nr['subject'], nr['rtype']))
            if old:
                nr['id'] = old['id']
            else:
                max_id += 1
                nr['id'] = max_id
            new_rows.append(nr)

    seen_zap = set()
    for ch, chc in channels_cfg.items():
        for tid in chc.get('themes') or []:
            add_rows(chc['_prefix'], themes[tid])
            if tid not in seen_zap:
                seen_zap.add(tid)
                add_rows(ZAPPING[0], themes[tid], src_prefix=ZAPPING[0])
    all_rows = kept + new_rows
    ids = [r['id'] for r in all_rows]
    if len(ids) != len(set(ids)):
        raise BuildError('internal error: duplicate AddRound ids')
    for rtype, nb in (cfg.get('questions_per_round') or {}).items():
        if rtype not in ROUND_FILE:
            raise BuildError(f'questions_per_round: unknown round {rtype} (use {sorted(ROUND_FILE)})')
        for r in all_rows:
            if r['rtype'] == rtype:
                r['nb'] = int(nb)

    # --- GameSetup
    for prefix in new_channels:
        for s in SIZES:
            src = games[f'KnowledgeGame{s}']
            gid = max(int(d['args'].split(',')[0]) for d in games.values() if d['args'].split(',')[0].strip().isdigit()) + 1
            games[prefix + s] = {'args': f"{gid}," + src['args'].split(',', 1)[1], 'plan': list(src['plan'])}
    for size, plan in (cfg.get('game_plans') or {}).items():
        if size not in SIZES:
            raise BuildError(f'game_plans: size must be one of {SIZES}')
        for r in plan:
            if r not in ROUND_FILE:
                raise BuildError(f'game_plans: unknown round {r}')
        targets = [g + size for g in channel_games]
        for g in targets:
            if g in games:
                games[g]['plan'] = [(r, 8 if r == 'FinalCountdown' else 0) for r in plan]

    # --- hidden modes: a game type only plays themes that have AddRound rows for it, so the cheat-menu
    # single-round games and the "autres modes" games get a copy of the Zapping rows
    if cfg.get('hidden_modes'):
        base4 = [r for r in all_rows if r['game'] == ZAPPING[0] + '4p']
        types4 = {r['rtype'] for r in base4}
        trigger = [r for r in all_rows if r['game'] == ZAPPING[0] + '1p' and r['rtype'] not in types4]
        for g in HIDDEN_GAMES + tuple(f'{QUICKFIRE_GAME}{n}' for n in QUICKFIRE_COUNTS):
            # TriggerFinger rows only exist for 1-player games: only StopTheClockOnly gets them
            if g.startswith(QUICKFIRE_GAME):    # one QuickFireQuiz round: the Fastest-Finger rows renamed
                n = int(g[len(QUICKFIRE_GAME):] or max(QUICKFIRE_COUNTS))
                src_rows = [dict(r, rtype=QUICKFIRE_ROUND, nb=n) for r in base4
                            if r['rtype'] == 'FastestFingerFirst']
            elif g in SINGLE_ROUND_GAMES:       # cheat menu: only the rows of its own round type
                src_rows = [r for r in base4 + trigger if r['rtype'] == SINGLE_ROUND_GAMES[g]]
            else:
                src_rows = base4
            for r in src_rows:
                max_id += 1
                all_rows.append(dict(r, game=g, id=max_id))
            if g not in games:
                src = games[ZAPPING[0] + '4p']
                gid = max(int(d['args'].split(',')[0]) for d in games.values()
                          if d['args'].split(',')[0].strip().isdigit()) + 1
                args = src['args'].split(',', 1)[1]
                if g == 'TeamGame':             # player mode known by the ELF: teams of buzzers
                    args = args.replace("'Max4Players'", "'Max4PlayersTeamplay'")
                # CustomGame: empty plan, PARTIE PERSO appends the ticked rounds (AddGamePlanRounds)
                plan = ([] if g == 'CustomGame' else [(QUICKFIRE_ROUND, 0)] if g.startswith(QUICKFIRE_GAME)
                        else list(src['plan']))
                games[g] = {'args': f"{gid}," + args, 'plan': plan}
        # retail bug: StopTheClockOnly reuses PointBuilderOnly's game id 1400 (their plans get mixed:
        # an ACCUMUL' POINTS game went on with a StopTheClock round) -> give it a free id
        ids = {d['args'].split(',')[0].strip() for g, d in games.items() if g != 'StopTheClockOnly'}
        if 'StopTheClockOnly' in games and games['StopTheClockOnly']['args'].split(',')[0].strip() in ids:
            free = next(n for n in range(1407, 2000) if str(n) not in ids)
            games['StopTheClockOnly']['args'] = f"{free}," + games['StopTheClockOnly']['args'].split(',', 1)[1]
        strings['MenuOtherModes'] = cfg.get('other_modes_name', ed.text('other_modes', FR_TEXTS['other_modes']))
        log(f'hidden modes: cheat menu + autres modes, {len(base4)} rows copied for {len(HIDDEN_GAMES)} game types')

    # --- report
    log('wheel: ' + ' | '.join(n for _, n, _ in wheel_items))
    for ch, chc in channels_cfg.items():
        log(f"  {ch:10s} -> " + ', '.join(f"{t}{'*' if themes[t]['new'] else ''}" for t in chc['themes']))
    log(f'AddRound rows: {len(rows)} -> {len(all_rows)}; strings: {len(strings)}; '
        f'new themes: {sum(t["new"] for t in themes.values())}')
    if dry_run:
        return False

    # --- new theme packs + voices (every language of the disc: the scripts are shared, so a theme on the
    # wheel needs its packs in each language or the other language loads forever)
    others = [e for e in ed.all_languages()[1:]] if ed.multilingual else []
    if others and cfg.get('other_languages', 'mirror') not in ('mirror', 'ignore'):
        raise BuildError('other_languages: mirror (default) or ignore')
    if cfg.get('other_languages', 'mirror') == 'ignore':
        others = []
    clips_done = {}
    new_round_files = build_theme_packs(cfg, paks, ed, themes, True, clips_done)
    for other in others:
        if any(t['new'] for t in themes.values()):
            log(f'  language {other.language}: the same new themes (texts as given, no voice)')
        build_theme_packs(cfg, paks.view(other), other, themes, False, clips_done)

    # --- strings (other languages: only the new keys, the renames stay in the chosen language)
    if strings:
        loc2 = L.set_strings(loc, strings)
        for e, data in loc2.items():
            paks.put('rounds', f'{ed.string_table}.{e}', data)
        for k in strings:
            assert L.lookup(loc2, k) == strings[k]
    for other in others:
        view = paks.view(other)
        oloc = {e: view.get('rounds', f'{other.string_table}.{e}') for e in ('str', 'hdr', 'hst', 'ndx')}
        new = {k: v for k, v in strings.items() if L.lookup(oloc, k) is None}
        if 'MenuOtherModes' in new and not cfg.get('other_modes_name'):
            new['MenuOtherModes'] = other.text('other_modes', FR_TEXTS['other_modes'])
        if new:
            for e, data in L.set_strings(oloc, new).items():
                view.put('rounds', f'{other.string_table}.{e}', data)
            log(f'  language {other.language}: {len(new)} new string(s)')

    # --- scripts
    # Every round file must be declared as a data package (PS3RoundPackages, included by FrontEnd1 on
    # PS2 too): an undeclared file leaves the game on the loading screen forever.
    if new_round_files:
        pk_lines = script_text(paks.get('scripts', 'Scripts/PS3RoundPackages.clu'))
        nxt = 1 + max(int(m.group(1)) for m in
                      (re.match(r'PackageData\.AddRoundFile\((\d+),', l) for l in pk_lines) if m)
        for k, name in enumerate(new_round_files):
            pk_lines += [f"PackageData.NewPackage('{name}')",
                         f"PackageData.AddRoundFile({nxt + k}, 0, '{name}', '{name}')"]
        pk_text = '\n'.join(['-- PS3RoundPackages.lua generated by tools/content_builder/build_content.py']
                            + pk_lines) + '\n'
        lua_check(pk_text, 'PS3RoundPackages')
        paks.put('scripts', 'Scripts/PS3RoundPackages.clu', pk_text.encode('latin1'))
        log(f'  {len(new_round_files)} round files declared in PS3RoundPackages ({nxt}..)')
    rs_text = '\n'.join(['-- RoundSetup.lua generated by tools/content_builder/build_content.py']
                        + rs_other + [row_line(r) for r in all_rows]) + '\n'
    gs_text = '\n'.join(['-- GameSetup.lua generated by tools/content_builder/build_content.py']
                        + games_lines(games)) + '\n'
    lua_check(rs_text, 'RoundSetup')
    lua_check(gs_text, 'GameSetup')
    paks.put('scripts', 'Scripts/RoundSetup.clu', rs_text.encode('latin1'))
    paks.put('scripts', 'Scripts/GameSetup.clu', gs_text.encode('latin1'))
    D.set_list_constructor(wheel, 'ChannelGameTypes', [p for p, _, _ in wheel_items])
    D.set_list_constructor(wheel, 'ChannelMenuGroup', [n for _, n, _ in wheel_items])
    D.set_list_constructor(wheel, 'ChannelMenuFunctionParameters', list(range(1, len(wheel_items) + 1)))
    D.set_list_constructor(wheel, 'ChannelMenuIcons', [i for _, _, i in wheel_items])
    paks.put('scripts', 'Scripts/RotaryWheelSetup.clu', D.dump_bytes(wheel))
    if cfg.get('hidden_modes'):
        paks.put('scripts', 'Scripts/MenuDefinition.clu',
                 patch_hidden_menus(paks.get('scripts', 'Scripts/MenuDefinition.clu')))
        paks.put('scripts', 'Scripts/CustomGameMenu.clu',
                 patch_custom_game(paks.get('scripts', 'Scripts/CustomGameMenu.clu')))
        patch_quickfire(paks)
    return True

def build_theme_packs(cfg, paks, ed, themes, voiced, clips_done):
    """The 8 round packs of every new theme in the language of ED (PAKS seen through that language): media,
    pointstealer, voices (VOICED: the chosen language; the others get no voice). Returns the new round files."""
    ROUNDS = ed.rounds_prefix
    voices = None
    pictures = None
    clips = None
    new_round_files = []
    for t in themes.values():
        if not t['new']:
            continue
        qs = read_questions(t['csv'], upper=cfg.get('uppercase', True))
        intro = ed.text('betit_intro', FR_TEXTS['betit_intro']).format(theme=t['name'].upper())
        vbase = VOICE_BASE + t['index'] * 2000
        dbase = DB_BASE + t['index'] * 2000
        items = []
        for k, q in enumerate(qs):
            it = {'texts': [q[0], intro, q[1], q[2], q[3], q[4]], 'voice': vbase + k, 'db': dbase + k}
            if q[5] and q[5].lower().endswith(IMAGE_EXT):
                if pictures is None:
                    pictures = Pictures(paks, os.path.join(HERE, '.cache', 'pictures'))
                it['frame'] = pictures.add(q[5])
                it['image'] = q[5]
            elif q[5]:
                if clips is None:
                    clips = Clips(paks, os.path.join(HERE, '.cache', 'clips'), cfg.get('media_duration', 15),
                                  clips_done)
                it['media'] = clips.add(q[5])
            items.append(it)
        n_pic = sum('frame' in it for it in items)
        n_snd = sum(it.get('media', (0,))[0] == R.WAVE for it in items)
        n_vid = sum(it.get('media', (0,))[0] == R.VIDEO for it in items)

        # pointstealer: 4 answer pictures per question (own CSV, else made from the picture questions)
        ps_items = []
        if t['ps_csv']:
            ps_rows = read_pointstealer(t['ps_csv'], cfg.get('uppercase', True))
        elif len({it['frame'] for it in items if 'frame' in it}) >= 4:
            ps_rows = auto_pointstealer(items, ed.text('pointstealer_auto', FR_TEXTS['pointstealer_auto']))
        else:
            ps_rows = []
        for k, (qtext, imgs) in enumerate(ps_rows):
            if len(set(imgs)) != 4:
                raise BuildError(f"theme {t['id']}: pointstealer question needs 4 different images: {qtext}")
            if pictures is None:
                pictures = Pictures(paks, os.path.join(HERE, '.cache', 'pictures'))
            ps_items.append({'texts': [qtext, intro], 'block': pictures.add_block(imgs),
                             'voice': vbase + 1000 + k, 'db': dbase + 1000 + k})
        if not voiced:
            qs_voiced = []
        elif cfg.get('tts') in ('none', False):
            log(f"  warning: tts none -> no voice file for theme {t['id']} (6{vbase:09d}..)")
            qs_voiced = []
        else:
            if voices is None:
                ed.require('voices', 'voices for new questions (use "tts: none")')
                voices = Voices(cfg.get('tts'), os.path.join(HERE, '.cache', 'voices'), ed.data.get('tts_voice'))
            qs_voiced = items + ps_items
            rendered = voices.render([it['texts'][0] for it in qs_voiced])
        for it in qs_voiced:
            name = f"Sound/6{it['voice']:09d}.vgp"
            if paks.has('speech', name):
                raise BuildError(f'voice id clash: {name} already exists')
            paks.put('speech', name, rendered[it['texts'][0]], like='Sound/6')
        for rnd in sorted(set(ROUND_FILE.values())):
            src = ROUNDS + f"{t['source']}_{rnd}"
            dst = f"{t['id']}_{rnd}"
            files = {e: paks.get('rounds', f'{src}.{e}') for e in ('qak', 'hdr', 'hst', 'str', 'adt')}
            if rnd in R.STANDARD:
                # media questions only go to rounds whose template has a question of the same media type
                tsrc = R.split_template(files)[1]
                ok = {m for m in (R.WAVE, R.VIDEO, R.PICTURE) if R.media_proto(tsrc, m) is not None}
                sel = [it for it in items if R.media_of(it) is None or R.media_of(it)[0] in ok]
                if not sel:
                    raise BuildError(f"theme {t['id']}: {rnd} needs at least one question without media")
                if rnd in ('pointbuilder', 'fastestfinger') and voiced:
                    lost = {R.media_of(it)[0] for it in items if R.media_of(it) and R.media_of(it)[0] not in ok}
                    for m in sorted(lost):
                        log(f"  warning: template {t['source']} has no {('', 'sound', 'video', 'picture')[m]} "
                            f"question in {rnd}: those questions are left out (choose another template)")
                built = R.build_text_pack(files, sel, dbase, pack_name=dst)
                R.check(built)
            elif rnd == 'pointstealer' and ps_items:
                built = R.build_pointstealer_pack(files, ps_items, dbase + 1000, pack_name=dst)
                R.check(built, 2)
            else:
                q = C.parse_qak(files['qak'])
                q['pack_name'] = dst
                built = dict(files, qak=C.build_qak(q))
                if voiced:
                    log(f"  warning: {dst} reuses the questions of {t['source']} (no pointstealer CSV and "
                        f"fewer than 4 picture questions)")
            for e, data in built.items():
                paks.put('rounds', f'{ROUNDS}{dst}.{e}', data, like=ROUNDS)
            new_round_files.append(dst)
        log(f"  theme {t['id']} '{t['name']}'" + (f' [{ed.language}]' if ed.multilingual else '')
            + f": {len(qs)} questions ({n_pic} image, {n_snd} sound, {n_vid} video), "
            f"{len(ps_items)} pointstealer, voices " + (f"6{vbase:09d}.." if voiced else 'none'))
    if pictures:
        pictures.commit()
    return new_round_files


# ----------------------------------------------------------------------------- existing packs (any edition)

TRUE_WORDS = {'true', 'vrai', 'verdadero', 'v', 'yes', 'oui', 'si', 'sí', '1', 'fact', 'hecho'}
FALSE_WORDS = {'false', 'faux', 'falso', 'f', 'no', 'non', '0', 'fiction', 'ficcion', 'ficción'}


def pack_columns(ed, pack):
    """CSV columns for a pack of this edition: (texts roles the CSV gives, 'truth' column or not)."""
    kind, spec = ed.pack_kind(pack)
    if not spec:
        raise BuildError(f'{pack}: unknown kind of pack for {ed.serial} (structure.rounds in {ed.path})')
    roles = list(spec['roles'])
    if kind in ('pointstealer', 'allthatapply'):
        raise BuildError(f'{pack}: {kind} packs cannot be edited from a CSV')
    given = [r for r in roles if r != 'intro']          # the intro (FR BetIt...) is kept from the model
    return roles, given, kind == 'factfiction'


def csv_rows(path):
    with open(path, encoding='utf-8-sig', newline='') as fh:
        for n, row in enumerate(csv.reader(fh, delimiter=';'), 1):
            if not row or not ''.join(row).strip() or row[0].startswith('#'):
                continue
            yield n, [c.strip() for c in row]


def parse_truth(v, where):
    w = v.strip().lower()
    if w in TRUE_WORDS:
        return True
    if w in FALSE_WORDS:
        return False
    if not w:
        return None
    raise BuildError(f'{where}: true/false column: {v!r} (use true or false)')


def read_pack_csv(path, ed, pack, upper, with_id=False, ids=None):
    """Items for pack_edit from a CSV: [id;] texts in the order of the pack kind's roles (intro excluded)
    [; true|false for factfiction]. Empty cell = keep the original text (edit) / not allowed (new)."""
    roles, given, truth = pack_columns(ed, pack)
    ncol = len(given) + (1 if truth else 0) + (1 if with_id else 0)
    items = []
    for n, row in csv_rows(path):
        if row[0].lower() in ('id', 'question', 'q', 'statement', roles[0]):
            continue                                       # header line
        if ids is not None and (not row[0].isdigit() or int(row[0]) not in ids):
            continue
        if len(row) < ncol - (1 if truth else 0) or len(row) > ncol:
            raise BuildError(f'{path}:{n}: {pack} needs {ncol} columns: '
                             + ';'.join((['id'] if with_id else []) + given + (['true|false'] if truth else [])))
        row = row + [''] * (ncol - len(row))
        item = {}
        if with_id:
            if not row[0].isdigit():
                raise BuildError(f'{path}:{n}: first column must be a question id: {row[0]!r}')
            item['id'] = int(row[0])
            row = row[1:]
        cells = dict(zip(given, row[:len(given)]))
        if not with_id and not all(cells.values()):
            raise BuildError(f'{path}:{n}: empty text in a new question: {row}')
        item['texts'] = [(cells[r].upper() if upper else cells[r]) or None if r in cells else None for r in roles]
        item['truth'] = parse_truth(row[len(given)], f'{path}:{n}') if truth else None
        if truth and item['truth'] is None and not with_id:
            raise BuildError(f'{path}:{n}: factfiction question needs true or false')
        items.append(item)
    if not items:
        raise BuildError(f'{path}: no questions')
    return items


def edit_existing_packs(cfg, paks, ed, path, dry_run):
    """`packs:` (replace / append the text questions of a pack) and `edit_questions:` (by id, every pack)."""
    packs_cfg = cfg.get('packs') or {}
    edits_path = cfg.get('edit_questions')
    if not packs_cfg and not edits_path and not cfg.get('voice_files'):
        return
    prefix, enc = ed.rounds_prefix, ed.adt_encoding
    voice = cfg.get('voices', 'drop')
    if voice not in ('drop', 'keep'):
        raise BuildError('voices: drop or keep')
    upper = cfg.get('uppercase', True)
    names = sorted(n[len(prefix):-4] for n in paks.names('rounds') if n.startswith(prefix) and n.endswith('.qak'))
    loaded = {}

    def pack(name):
        if name not in loaded:
            if name not in names:
                raise BuildError(f'unknown pack {name!r} for {ed.serial} (e.g. {", ".join(names[:6])}...)')
            files = {e: paks.get('rounds', f'{prefix}{name}.{e}') for e in ('qak', 'hdr', 'hst', 'str', 'adt')}
            loaded[name] = PE.Pack.load(files, enc, name)
        return loaded[name]

    # ids: every id used by any pack (S1 and the variant-9 id indexes) -> new ids above them
    used = set()
    for n in names:
        q = C.parse_qak(paks.get('rounds', f'{prefix}{n}.qak'))
        used.update(q['db_ids'])
        for k in ('s7',):
            if isinstance(q.get(k), dict) and not q[k]['empty'] and q.get('nsec') == 9:
                used.update(q[k]['ids'])
    counter = [max(max(used) + 1, DB_BASE)]

    def next_id():
        counter[0] += 1
        return counter[0] - 1

    derived = {}                    # derived pack -> parts (same level/theme prefix)
    for rnd, parts in ((ed.structure.get('derived') or {}).items()):
        for n in names:
            if n.endswith('_' + rnd):
                stem = n[:-len(rnd)]
                derived[n] = [stem + p for p in parts]
    for name, pc in packs_cfg.items():
        if name in derived:
            raise BuildError(f'{name} is made of {", ".join(derived[name])}: edit those packs instead '
                             f'(it is rebuilt from them)')
        pc = pc or {}
        if not pc.get('questions'):
            raise BuildError(f'packs: {name}: needs questions: FILE.csv')
        mode = pc.get('mode', 'replace')
        if mode not in ('replace', 'append'):
            raise BuildError(f'packs: {name}: mode is replace or append')
        items = read_pack_csv(path(pc['questions']), ed, name, upper)
        pk = pack(name)
        before = len(pk.entries)
        if mode == 'replace':
            pk.replace(items, next_id, voice)
        else:
            pk.append(items, next_id, voice)
        log(f'  pack {name}: {before} -> {len(pk.entries)} questions ({mode}, {len(items)} from '
            f'{os.path.basename(pc["questions"])})')
    if edits_path:
        rows = []
        for n, row in csv_rows(path(edits_path)):
            if row[0].isdigit():
                rows.append(int(row[0]))
        wanted = set(rows)
        found = set()
        for name in names:
            if name in derived:
                continue
            q = C.parse_qak(paks.get('rounds', f'{prefix}{name}.qak'))
            ids = wanted & set(q['db_ids'])
            if not ids:
                continue
            items = {it['id']: it for it in read_pack_csv(path(edits_path), ed, name, upper, True, ids)}
            found |= pack(name).edit(items, voice)
            log(f'  pack {name}: {len(items)} question(s) edited by id')
        missing = sorted(wanted - found)
        if missing:
            raise BuildError(f'{edits_path}: ids not found in any editable pack: {missing[:10]}')
    voice_dir = cfg.get('voice_files')
    if voice_dir:
        # a recorded voice per question id: VOICE_DIR/<id>.wav (any audio ffmpeg reads) -> Sound/6%09d.vgp with a
        # new voice id (VOICE_FILE_BASE + id), so voice files shared with other questions are never overwritten
        ed.require('voices', '`voice_files` (question voices)')
        import voice as V
        files = {}
        for f in sorted(os.listdir(path(voice_dir))):
            stem, ext = os.path.splitext(f)
            if stem.isdigit() and ext.lower() in SOUND_EXT:
                files[int(stem)] = os.path.join(path(voice_dir), f)
        done = set()
        for name in names:
            if name in derived or not files:
                continue
            q = C.parse_qak(paks.get('rounds', f'{prefix}{name}.qak'))
            ids = set(files) & set(q['db_ids'])
            if not ids:
                continue
            pk = pack(name)
            for e in pk.entries:
                if e['db'] in ids and e['s3']:
                    v = VOICE_FILE_BASE + e['db']
                    e['s3'] = [[v & 0xFFFF, v >> 16, r[2], r[3]] for r in e['s3']]
                    pk.changed = True
                    if e['db'] not in done and not dry_run:
                        paks.put('speech', f'Sound/6{v:09d}.vgp', V.encode_voice_vgp(files[e['db']]),
                                 like='Sound/6')
                    done.add(e['db'])
        log(f'  voice_files: {len(done)} question voice(s) from {voice_dir} ({len(files) - len(done)} unused)')
    for name, parts in derived.items():
        if any(p in loaded and loaded[p].changed for p in parts):
            PE.combine(pack(name), [pack(p) for p in parts])
            log(f'  pack {name}: rebuilt from {", ".join(parts)} ({len(loaded[name].entries)} questions)')
    if dry_run:
        return
    for name, pk in sorted(loaded.items()):
        if pk.changed:
            for e, data in pk.build().items():
                paks.put('rounds', f'{prefix}{name}.{e}', data)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('content')
    ap.add_argument('--dry-run', action='store_true', help='validate and print the plan only')
    ap.add_argument('--edition', help='force an edition (serial, e.g. SCES-55213) instead of detecting it')
    ap.add_argument('--language', help='language of a disc that has several (e.g. pt on SCES-55388; default: '
                                       'the content file\'s `language:`, else the first of the edition)')
    a = ap.parse_args()
    try:
        build(a.content, a.dry_run, a.edition, a.language)
    except (BuildError, E.EditionError, PE.PackError) as e:
        sys.exit(f'error: {e}')


if __name__ == '__main__':
    main()
