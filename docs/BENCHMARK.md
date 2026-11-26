# Vita measurement runs (test 45)

`PS2_GL_FLAT=1` in options.txt makes every draw use a flat vertex-colour shader (no textures,
blending or CLUT work). The picture is wrong on purpose. Compare the frame rate in log.txt of the
same scripted run with and without it:

- much faster flat  -> shading/bandwidth is the cost;
- about the same     -> scene switches and syncs are the cost (the game is waiting, not drawing).

Both runs use the same `--press` lines in options.txt (see docs/PORT_NOTES.md for the sequences).

## Scripted PC run to a race (same path as a Vita run can use)

    P=(); for f in $(seq 1800 400 9000); do P+=(--press ${f}:cross:20); done
    PS2_ONE_THREAD=1 PS2_GS=hw PS2_RTC=1762500000 ps2run core.elf --disc disc.iso --memcard card.ps2 --run 9500 \
        --frames-dir out --frame-every 500 "${P[@]}"

(in zsh the press list must be an array.) Frames 1800 to 9000 reach, in order: title, menu, car
selection, the Ka, the loading screen and a Nürburgring race. In options.txt the same schedule is one
`--press 1800:cross:20` line per press. The disc image for the PC is the card's gt4.iso.0-2 concatenated.
