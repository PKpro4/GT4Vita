# engine/: vendored ps2-web-recomp

Imported from <https://github.com/snuri00/ps2-web-recomp> at commit
`e026b9713240` (MIT, see `LICENSE`; the IPU decoder keeps its own notice in
`runtime/src/ipu/`). The import commit is the upstream tree unchanged except that
`docs/media/` (GT4 footage) was left out, so the README's demo links are dead.

Every later change is a GT4Vita commit on top of it; `git log -- engine/` lists them.
Game data, generated code and builds live in the gitignored `games/`, `generated/` and
`build/` directories (see `.gitignore`).
