#!/usr/bin/env python3
"""8p_all_rounds.py - "seven rounds with 8 players" mod for Buzz! The Big Quiz.

The 8-player games (`<Channel>Game8p`, `Max8Players`) have only 4 rounds (Accumul' points, Réflex-o-quiz, Mise,
Sprint final); the 4-player ones have 7. This script reads the original `SCRIPTS.PAK` (never modified) and writes a
complete `SCRIPTS.PAK` into an override folder that the runner reads before the disc (`PS2X_MOD_DIR`):

  * GameSetup / RoundSetup: the plan of each `X8p` becomes that of `X4p` (`AddGamePlanRounds` lines);
  * RoundSetup: a game type plays only the themes that have `AddRound` lines under its name; the `X4p` lines of
    rounds missing from `X8p` are copied under the name `X8p` (same question packs, new ids after the largest);
  * PointStealerRoundStart (Rapid-o-buzzer): the stealer picks the victim with the colour buttons, and the game ties
    them to seats 1 to 4; with 8 players, players 5 to 8 could not be stolen from. With 8 players only, the choice
    becomes a target that moves from one desk to the next and that the stealer stops with the red buzzer (like the
    pie fight); the script is decompiled with unluac (`third_party/unluac.jar` of the modkit, Java) and gets a call
    inserted after `IncludeOtherQuizSupportFiles()`.

The mod only touches `SCRIPTS.PAK`, shared by all the languages of a disc. It applies to any disc of the "Le Plus
Malin" family whose scripts have this structure: the French SCES-55386 (`disc/`, the default, run by
`tools/h build`) and SCES-55388 (Spanish + Portuguese, same ELF, by hand: `8p_all_rounds.py ../games/SCES_553.88/disc`).
The disc languages are found through their round PAKs (`FRA/FRAROUND.PAK`, `ESP/ESPROUND.PAK`,
`PRT/PRTROUND.PAK`..., pack folder `BOB/SK_xxx/Rounds/<LANG>/`): every pack named by the copied lines must exist in
each of them, otherwise nothing is written.

The scripts are rewritten as text Lua (accepted by the game, like `build_content.py` of the modkit); bytecode
conversion and PAK reading/writing come from the modkit (modding/modkit) (`clu_disasm`, `buzz_iso_tool`), looked up in
`$BUZZ_MODKIT` or `../modding/modkit`. No game data is in this repository.

Usage: python3 tools/mods/8p_all_rounds.py [DISC | --disc DISC] [--out DISC/mods/8p_all_rounds] [--force]
"""
import argparse
import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), '..', '..'))
NAME = '8p_all_rounds'
VERSION = 2
PS_NAME = 'Scripts/PointStealerRoundStart.clu'
PS_ANCHOR = '''    L0_3 = IncludeOtherQuizSupportFiles
    L0_3()
'''
# With 8 players, in Rapid-o-buzzer: AllowActiveContestantToSelectAnotherContestant (QuizSupportCode_Judgements, called by
# DoPointStealingInterface) becomes a rotating target stopped by the stealer's red buzzer; the victim becomes the
# active contestant, as after the native choice. ShowSelectButtonOnPips (colour buttons of seats 1 to 4) is silenced.
# Otherwise the original functions run. Reinstalled at the start of every round (the includes redefine them).
PS_LUA = '''-- buzz_ps2_reloaded tools/mods/8p_all_rounds.py : point stealing with 8 players (rotating target)
function Mod8p_Log(text)
  if Mod8p_Debug and print then print("[mod8p] " .. text) end
end
function Mod8p_InstallPointStealer()
  local origSelect = AllowActiveContestantToSelectAnotherContestant
  local origPips = ShowSelectButtonOnPips
  Mod8p_Log("install " .. tostring(origSelect) .. " " .. tostring(origPips))
  local function active8()
    return AmDoing8PlayerGame() and IsCurrentRound("PointStealer")
  end
  ShowSelectButtonOnPips = function(a)
    Mod8p_Log("pips " .. tostring(active8()))
    if active8() then return end
    return origPips(a)
  end
  AllowActiveContestantToSelectAnotherContestant = function()
    Mod8p_Log("select " .. tostring(active8()))
    if not active8() then return origSelect() end
    local stealer = GetActiveContestantIndex()
    local seat = GetContestantSeatIndex(stealer)
    local seats = GetMaxNumberOfContestants()
    Mod8p_Log("stealer " .. tostring(stealer) .. " seat " .. tostring(seat) .. " seats " .. tostring(seats))
    local victim = nil
    local shown = 0
    AllowActiveContestantToBuzz(0)
    while victim == nil do
      seat = seat % seats + 1
      local idx = GetContestantsIndexFromSeatIndex(seat)
      if idx > 0 and idx ~= stealer then
        PlaySound("BuzzMove")
        ViewportCubeSupport.ActivateContestantCubeBehaviour_Down(idx)
        local ok = pcall(ViewportCubeSupport.AddCustomIconToContestantViewport, idx, Mod8p_Icon, -16, 30, false)
        Mod8p_Log("target " .. tostring(idx) .. " icon " .. tostring(ok) .. " waiting " .. tostring(AmWaitingForJudgement()))
        shown = shown + 1
        SetWaitTimeSeconds(0, 0.4)
        while AmWaitingForJudgement() and AmWaitingForTime(0) do
          coroutine.yield()
        end
        if not AmWaitingForJudgement() and shown < (Mod8p_MinSteps or 0) then
          AllowActiveContestantToBuzz(0)
          ViewportCubeSupport.ActivateContestantCubeBehaviour_Up(idx)
          pcall(ViewportCubeSupport.RemoveCustomIcon, idx, false)
        elseif not AmWaitingForJudgement() or shown >= 60 then
          victim = idx
        else
          ViewportCubeSupport.ActivateContestantCubeBehaviour_Up(idx)
          pcall(ViewportCubeSupport.RemoveCustomIcon, idx, false)
        end
      end
    end
    if AmWaitingForJudgement() then ForceJudgementEnd() end
    ViewportCubeSupport.ActivateContestantCubeBehaviour_Up(victim)
    pcall(ViewportCubeSupport.RemoveCustomIcon, victim, false)
    SetActiveContestantIndex(victim)
    Mod8p_Log("victim " .. tostring(victim))
  end
end
'''
GAME_RE = re.compile(r"AddGame\('(\w+)', (-?\d+), '(\w+)', '(\w+)',")
PLAN_RE = re.compile(r"AddGamePlanRounds\('(\w+)', '(\w+)', (-?\d+)\)$")
ROW_RE = re.compile(r"AddRound\((\d+), '(\w+)', '(\w+)', '(\w+)', ")


def load_modkit(path):
    tools = os.path.join(path, 'tools')
    if not os.path.isfile(os.path.join(tools, 'buzz_iso_tool.py')):
        sys.exit(f'modkit not found ({path}): set BUZZ_MODKIT')
    sys.path[:0] = [tools, os.path.join(tools, 'analysis')]
    import buzz_iso_tool as T      # noqa: E402
    import clu_disasm as D         # noqa: E402
    return T, D


def lua_lines(D, data):
    if data[:4] == b'\x1bLua':
        return D.emit_lua(D.load(data)).splitlines()
    return data.decode('latin1').splitlines()


def plans(lines):
    """{game: (player mode, [plan lines])} from the AddGame / AddGamePlanRounds lines."""
    out = {}
    for line in lines:
        m = GAME_RE.match(line)
        if m:
            out[m.group(1)] = (m.group(4), [])
            continue
        m = PLAN_RE.match(line)
        if m and m.group(1) in out:
            out[m.group(1)][1].append(line)
    return out


def rewrite_plans(lines, games4, stats, only=None):
    """Replace the plan of each X8p (Max8Players) with that of X4p (or with ONLY), in place."""
    own = plans(lines)
    out, skip = [], None
    for line in lines:
        m = GAME_RE.match(line)
        if m:
            skip = None
            g = m.group(1)
            out.append(line)
            src = g[:-2] + '4p'
            if g.endswith('8p') and m.group(4) == 'Max8Players' and src in games4:
                skip = g
                plan = [l.replace(f"('{src}',", f"('{g}',", 1) for l in games4[src][1]]
                if only:    # experiment: only these rounds, in this order
                    plan = [f"AddGamePlanRounds('{g}', '{r}', {8 if r == 'FinalCountdown' else 0})" for r in only]
                out += plan
                stats['plans'].append(f"{g}: {len(own[g][1])} -> {len(plan)} rounds")
            continue
        pm = PLAN_RE.match(line)
        if skip and pm and pm.group(1) == skip:
            continue
        out.append(line)
    return out


def round_files(lines):
    """Round file names (7th string of AddRound) of the given lines."""
    out = set()
    for l in lines:
        if ROW_RE.match(l):
            strs = re.findall(r"'(\w*)'", l)
            if len(strs) >= 6:
                out.add(strs[5])
    return out


def disc_languages(T, disc):
    """{code: (round PAK path, pack folder, {.qak names})} for the disc languages: the
    <LANG>/<LANG>ROUND.PAK files (FRA, ESP, PRT...), the folder being that of the PAK's .qak entries."""
    out = {}
    for d in sorted(os.listdir(disc)):
        if not os.path.isdir(os.path.join(disc, d)) or d == 'mods':
            continue
        for f in sorted(os.listdir(os.path.join(disc, d))):
            if f.upper() == d.upper() + 'ROUND.PAK':
                path = os.path.join(disc, d, f)
                _, contents, _ = T.parse_pak(open(path, 'rb').read())
                qaks = sorted(n for n in contents if n.endswith('.qak'))
                prefix = qaks[0].rsplit('/', 1)[0] + '/' if qaks else ''
                out[d.upper()] = (os.path.relpath(path, disc), prefix,
                                  {n[len(prefix):-4] for n in qaks if n.startswith(prefix)})
    return out


def add_rows(lines, stats):
    rows = [(m, l) for l in lines for m in [ROW_RE.match(l)] if m]
    have = {(m.group(2), m.group(4)) for m, _ in rows}
    next_id = max(int(m.group(1)) for m, _ in rows) + 1
    new = []
    for m, l in rows:
        game, rtype = m.group(2), m.group(4)
        if not game.endswith('4p'):
            continue
        g8 = game[:-2] + '8p'
        if (g8, rtype) in have or not any(g == g8 for g, _ in have):
            continue
        new.append(f"AddRound({next_id}, '{g8}'" + l[m.end(2) + 1:])
        stats['new_lines'].append(new[-1])
        next_id += 1
        stats['rows'][rtype] = stats['rows'].get(rtype, 0) + 1
    return lines + new


def unluac(data, modkit):
    jar = os.environ.get('UNLUAC_JAR') or os.path.join(modkit, 'third_party', 'unluac.jar')
    if not shutil.which('java') or not os.path.isfile(jar):
        sys.exit(f'unluac unavailable (java and {jar}): set UNLUAC_JAR')
    with tempfile.NamedTemporaryFile(suffix='.clu', delete=False) as fh:
        fh.write(data)
    r = subprocess.run(['java', '-jar', jar, fh.name], capture_output=True)
    os.unlink(fh.name)
    if r.returncode:
        sys.exit(f'unluac failed: {r.stderr.decode(errors="replace")[-300:]}')
    return r.stdout.decode('latin1')


PS_CONF = 'Mod8p_Debug = false\nMod8p_Icon = "target_4p"\n'


def patch_point_stealer(src):
    """Insert the Mod8p_InstallPointStealer call after the includes at the start of the round."""
    if src.count(PS_ANCHOR) != 1 or 'goto' in src:
        sys.exit('PointStealerRoundStart: unexpected structure, not replaced')
    return PS_CONF + PS_LUA + src.replace(PS_ANCHOR, PS_ANCHOR + '    Mod8p_InstallPointStealer()\n', 1)


def lua_check(text, label):
    luac = shutil.which('luac5.1')
    if not luac:
        return
    with tempfile.NamedTemporaryFile('w', suffix='.lua', delete=False, encoding='latin1') as fh:
        fh.write(text)
    r = subprocess.run([luac, '-p', fh.name], capture_output=True, text=True)
    os.unlink(fh.name)
    if r.returncode:
        sys.exit(f'{label}: Lua syntax error: {r.stderr.strip()}')


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    ap.add_argument('disc_pos', nargs='?', metavar='DISC', help='extracted disc folder (default: disc/)')
    ap.add_argument('--disc', help='extracted disc folder (default: disc/ of this repo)')
    ap.add_argument('--out', help='override folder (default: <disc>/mods/8p_all_rounds)')
    ap.add_argument('--modkit', default=os.environ.get('BUZZ_MODKIT') or os.path.join(ROOT, '..', 'modding', 'modkit'))
    ap.add_argument('--force', action='store_true', help='regenerate even if the mod is up to date')
    ap.add_argument('--plan', help="experiment: forced 8-player plan, e.g. PointStealer,PieFight (use with another --out)")
    ap.add_argument('--no-steal-patch', action='store_true', help="experiment: original Rapid-o-buzzer (colour choice)")
    ap.add_argument('--debug', action='store_true', help='experiment: [mod8p] traces (print) of the point stealing')
    ap.add_argument('--icon', default='target_4p', help='experiment: icon of the rotating target')
    ap.add_argument('--dump', help='also write the generated Lua scripts into this folder (for review)')
    a = ap.parse_args()
    a.disc = os.path.abspath(a.disc_pos or a.disc or os.path.join(ROOT, 'disc'))
    out_dir = a.out or os.path.join(a.disc, 'mods', NAME)
    src = os.path.join(a.disc, 'SCRIPTS.PAK')
    data = open(src, 'rb').read()
    digest = hashlib.sha1(data).hexdigest()
    tool = hashlib.sha1(open(os.path.abspath(__file__), 'rb').read()).hexdigest()   # a changed tool regenerates the mod
    stamp = os.path.join(out_dir, 'mod.json')
    if not a.force and os.path.isfile(os.path.join(out_dir, 'SCRIPTS.PAK')) and os.path.isfile(stamp):
        try:
            st = json.load(open(stamp))
            if st.get('source_sha1') == digest and st.get('tool_sha1') == tool and st.get('plan') == a.plan and st.get('no_steal_patch') == a.no_steal_patch and not a.debug and a.icon == 'target_4p':
                print(f'{NAME}: up to date ({out_dir})')
                return
        except ValueError:
            pass

    T, D = load_modkit(os.path.abspath(a.modkit))
    entries, contents, pad = T.parse_pak(data)
    gs_name, rs_name = 'Scripts/GameSetup.clu', 'Scripts/RoundSetup.clu'
    gs, rs = lua_lines(D, contents[gs_name]), lua_lines(D, contents[rs_name])
    games4 = {g: v for g, v in {**plans(gs), **plans(rs)}.items() if g.endswith('4p')}
    stats = {'plans': [], 'rows': {}, 'new_lines': []}
    only = a.plan.split(',') if a.plan else None
    gs = rewrite_plans(gs, games4, stats, only)
    rs = add_rows(rewrite_plans(rs, games4, stats, only), stats)
    if not stats['plans']:
        sys.exit('no 8-player plan found: unexpected SCRIPTS.PAK')
    langs = disc_languages(T, a.disc)
    if not langs:
        sys.exit(f'no round PAK <LANG>/<LANG>ROUND.PAK in {a.disc}')
    needed = round_files(stats.pop('new_lines'))
    for code, (pak, prefix, have) in langs.items():
        missing = sorted(needed - have)
        if missing:
            sys.exit(f'{code} ({pak}, {prefix}): {len(missing)} packs of the copied lines are missing, '
                     f'e.g. {missing[:4]}: nothing written')
    stats['languages'] = {code: f'{pak} ({prefix}, {len(needed)} packs checked)' for code, (pak, prefix, _) in langs.items()}
    head = f'-- generated by buzz_ps2_reloaded tools/mods/8p_all_rounds.py (v{VERSION})'
    texts = {gs_name: '\n'.join([head] + gs) + '\n', rs_name: '\n'.join([head] + rs) + '\n',
             PS_NAME: head + '\n' + patch_point_stealer(unluac(contents[PS_NAME], os.path.abspath(a.modkit)))}
    if a.no_steal_patch:
        del texts[PS_NAME]
    elif a.debug or a.icon != 'target_4p':
        conf = f'Mod8p_Debug = {str(a.debug).lower()}\nMod8p_Icon = "{a.icon}"\n'
        if a.debug:   # experiment: 20 steps (8 s) before accepting the buzzer
            conf += 'Mod8p_MinSteps = 20\n'
        texts[PS_NAME] = texts[PS_NAME].replace(PS_CONF, conf, 1)
    for name, text in texts.items():
        lua_check(text, name)
        contents[name] = text.encode('latin1')
        if a.dump:
            os.makedirs(a.dump, exist_ok=True)
            open(os.path.join(a.dump, os.path.basename(name)[:-4] + '.lua'), 'w', encoding='latin1').write(text)
    blob = T.build_pak(entries, lambda n: contents[n], pad)
    os.makedirs(out_dir, exist_ok=True)
    tmp = os.path.join(out_dir, 'SCRIPTS.PAK.tmp')
    open(tmp, 'wb').write(blob)
    os.replace(tmp, os.path.join(out_dir, 'SCRIPTS.PAK'))
    json.dump({'name': NAME, 'version': VERSION, 'disc': a.disc, 'languages': stats['languages'], 'source_sha1': digest, 'tool_sha1': tool, 'plan': a.plan, 'no_steal_patch': a.no_steal_patch, 'plans': stats['plans'],
               'rows_added': stats['rows']}, open(stamp, 'w'), indent=1, ensure_ascii=False)
    print(f'{NAME}: {len(stats["plans"])} 8-player plans rewritten, AddRound lines added {stats["rows"]}, '
          f'languages {"/".join(stats["languages"])} -> {out_dir}')


if __name__ == '__main__':
    main()
