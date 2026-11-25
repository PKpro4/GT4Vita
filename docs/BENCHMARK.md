# Vita measurement runs (test 45)

`PS2_GL_FLAT=1` in options.txt makes every draw use a flat vertex-colour shader (no textures,
blending or CLUT work). The picture is wrong on purpose. Compare the frame rate in log.txt of the
same scripted run with and without it:

- much faster flat  -> shading/bandwidth is the cost;
- about the same     -> scene switches and syncs are the cost (the game is waiting, not drawing).

Both runs use the same `--press` lines in options.txt (see docs/PORT_NOTES.md for the sequences).
