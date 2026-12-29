# RenderWare symbols and structures (`tools/rwsig`)

Tools that name the RenderWare functions and variables of the game executable and check the RenderWare structure
offsets. Their output is committed: **you do not need them, nor any SDK, to build or play**. Running them again
requires your own licensed RenderWare SDK, which this project does not provide or link to; they only output names,
addresses and offsets.

| Tool | Role | Committed output |
|---|---|---|
| `rwsig.py` | names the RenderWare functions and variables of the executable | `port/rw_symbols.csv`, `port/rw_data.csv` |
| `coverage.py` | share of the RenderWare functions of a `PS2X_PROFILE` profile that have a name | none |
| `rwlayout.py` | structure offsets (DWARF of the sky2 headers compiled for the EE) | `docs/RW_LAYOUT.md` |
| `rwwalk.py` | checks these offsets against a RDRAM dump of the game | none |

```bash
LIB=/path/to/sdk/lib/sky2; INC=/path/to/sdk/include/sky2       # your own licensed SDK
python3 tools/rwsig/rwsig.py disc/SCES_553.86 $LIB \
  --functions port/functions.csv --data port/rw_data.csv > port/rw_symbols.csv      # ≈ 5 s
python3 tools/rwsig/coverage.py .h/gameprof.txt
python3 tools/rwsig/rwlayout.py $INC --out docs/RW_LAYOUT.md --json .h/rw_layout.json
python3 tools/rwsig/rwwalk.py .h/v1ram/q1a.rdram .h/rw_layout.json                  # dump: ctl.py SOCKET "ramdump F"
```

The CSV column names (`adresse,nom,taille,bibliotheque,objet,preuve`) are read by other tools and are kept as they are.
`rwlayout.py` and `rwsig.py` need `pyelftools`.

## `rwsig.py`: method

The game is linked with RenderWare 3.7; the reference SDK is 3.5 (and 3.1). Four sources of names, in order:

1. **signature**: function code identical (relocated fields masked) and present exactly once, >= 6 words. Several names
   for the same code (identical accessors) are left to step 2; a function alone in its object and shorter than 16 words
   is discarded (coincidences in the game's code).
2. **object** (link order): the functions of one `.o` are contiguous. The object base (median of the placed functions)
   rejects isolated placements and places short or ambiguous functions at their offset.
3. **call** (reference graph): in a verified function, each relocation designates a symbol; the value read back from the
   executable (`jal`/`j`, `lui`+`addiu` pair, `$gp`) gives its address even if its code changed in 3.7. A changed function
   is used in turn if it resembles the SDK enough (difflib alignment >= 0.6). Data sections are found by their content
   (pointers masked, >= 85 % equal words); their pointers (`R_MIPS_32`, PDS pipeline callback tables) name the callbacks,
   after the code's fixed point and if the size matches.
4. **order**: between two placed functions of one object, as many game functions (`FUN_` of `functions.csv`) as remaining
   SDK functions → matched by rank, size and neighbouring similarity.

`proof` column of `rw_symbols.csv` (`preuve`): `signature` and `objet` are verified byte by byte (SDK size); `appel` and
`ordre` take the size of the game's function. `rw_data.csv`: variables (address, SDK size); an address claimed by two names
is kept only if a single one comes from code. Statics with the same name in several objects keep the first one found
(`objet` column).

MIPS ABI conventions followed: GPREL16 addend = field + the object's `gp0` for local symbols only; a 3.1 and a 3.5 `.o`
can have the same name (key: archive path); the executable has a single loaded segment holding code and data (code
bounds: `.text` section).

Result: 1,183 functions (619 signature, 213 object, 308 call, 43 order) and 426 variables in 5 s. For a GameThread profile,
110 of the 117 RenderWare-code functions are named (94 %, 98.3 % of the samples). What remains is mostly PDS callbacks with
no readable reference (`0x397460`, `0x397ef8`).

## `rwlayout.py` and `rwwalk.py`

`rwlayout.py` preprocesses the headers with `-D__R5900__` and stub system headers, rewrites `long` as `long long` (64 bits
on the EE), compiles with `-m32 -malign-double -g` and reads the members from the DWARF: no field is copied by hand.
Opaque structures (`RpSkin`, the sky raster extension) are flagged. `--check` verifies a few basic sizes.

`rwwalk.py` finds live `RpAtomic`, `RwCamera` and `RpLight` objects in RDRAM by their object type and follows their
links: frame (`root`, orthogonal matrix), geometry (`parentGeom` of the morph target, bounding sphere equal to the
atomic's), meshes (sum of indices, materials in the list), textures (name, raster), clump (atomic list). A wrong offset
breaks these equalities; the result is recorded in `docs/RW_LAYOUT.md`.
