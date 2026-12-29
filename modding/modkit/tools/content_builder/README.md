# content_builder

`build_content.py` builds a customised ISO from one YAML file (channels, themes, CSV questions with pictures / sound /
video, game plans, hidden modes) and audits it.

```bash
python3 build_content.py ../../examples/01_quickstart_new_theme/content.yaml [--dry-run]
```

Reference: [docs/content-builder.md](../../docs/content-builder.md). Examples: [examples/](../../examples).

It relies on `../analysis/resize_pack.py` (question packs), `../analysis/locstr_add.py` (UI strings),
`../analysis/clu_disasm.py` (Lua bytecode), `../rsv_tool.py`, `../video_to_rsv.py`, `../audio_to_vgp.py`,
`../voice.py` (media) and `../analysis/buzz_iso_audit.py`. Encoded media are cached in `.cache/`.
