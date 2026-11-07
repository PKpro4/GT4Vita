# GT4Vita

Work in progress: Gran Turismo 4 (PS2, NTSC-U SCUS-97328) as native PS Vita homebrew.
It runs on Linux (from the original disc image); the Vita build compiles and links but has
not run yet. Status, decisions and known issues are in [docs/PORT_NOTES.md](docs/PORT_NOTES.md).

**No game data is included or will be.** You need your own disc image; the port reads it at runtime.
Never commit the ISO, extracted files, translated/generated game code or dumps.

## Credits

This port builds on the work of others (exact revisions in PORT_NOTES.md):

| Project | Author | License | Role here |
|---|---|---|---|
| [ps2-web-recomp](https://github.com/snuri00/ps2-web-recomp) | snuri00 | MIT | base: EE recompiler and PS2 runtime, vendored and modified in `engine/` |
| [gt4-staticrecomp](https://github.com/moesuito/gt4-staticrecomp) (GT4Recomp) | João Alano (moesuito) and contributors, from Kaezzey's original | MIT | GT4-specific reference (VU1 microcode, fixes, studies) |
| [gt4-decomp](https://github.com/gustavocanepa/gt4-decomp) | Gustavo Canepa and contributors | MIT | names, layouts and engine knowledge; source for native code |
| [gt4-decomp fork](https://github.com/WaimateWihongi/gt4-decomp) | WaimateWihongi | MIT | native-host experiment (reference) |
| [GT3 Revisited](https://github.com/matt-pulsipher/GT3-revisited) | Matt Pulsipher | MIT | structural reference for a multi-platform GT engine |
| [Gran Turismo Modding Hub](https://nenkai.github.io/gt-modding-hub/) | Nenkai and the GT modding community | - | file formats, VU1 microcode encryption |

Gran Turismo and PlayStation are trademarks of Sony Interactive Entertainment. This is an unofficial
fan project, not affiliated with or endorsed by Sony Interactive Entertainment or Polyphony Digital.
