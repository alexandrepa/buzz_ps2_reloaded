# experiments/

Low-level experiment scripts, kept as examples of testing one hypothesis with a few lines on top of the toolkit
(`build_content.Paks` to read/replace PAK files in an ISO, `rsv_tool`, `clu_disasm`…).

| Script | Hypothesis (result in [docs/experiments.md](../../docs/experiments.md)) |
|---|---|
| `e7_pics.py BASE.iso OUT.iso` | `pics001.rsv` can hold more than its 405 frames: appends numbered test cards and points the Culture pictures at them (E7 ✅) |
