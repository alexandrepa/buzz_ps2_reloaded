# third_party/

Optional external tools, not tracked by git. Put them here or point to them with environment variables.

| Tool | Needed for | Where | Env variable |
|---|---|---|---|
| [Piper](https://github.com/rhasspy/piper) + a voice (`fr_FR-siwis-medium.onnx` + `.onnx.json`; the edition file names the default voice, `tts_voice`) | question voices (`tts`, editions with `voices`) | `third_party/piper/piper`, `third_party/piper_voices/` | `PIPER`, `PIPER_VOICES` |
| [unluac](https://sourceforge.net/projects/unluac/) (`unluac.jar`, needs Java) | `hidden_modes` (rewrites two game scripts) and reading the game's Lua | `third_party/unluac.jar` | `UNLUAC_JAR` |
| [Ghidra 12.1.x](https://ghidra-sre.org/) + [ghidra-emotionengine-reloaded](https://github.com/chaoticgd/ghidra-emotionengine-reloaded) | reverse engineering the ELF (`ghidra/`) | anywhere | `GHIDRA_INSTALL_DIR` |
