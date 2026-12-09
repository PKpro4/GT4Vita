# PROGRESS (read first; says where to continue)

Updated 2026-12-09. Assignment: docs/NEXT_TASK.md. Owner's later instructions (override NEXT_TASK):
no Vita3K, no VPK handed to the owner, work autonomously without asking.

## Which test levels exist on this machine
1. PC/Linux build: the build exists (engine/build/i386-gt4/ps2run) but NO disc image is on the PC
   (deleted earlier; the disc was read from the Vita card). Cannot run a race here. Missing: ISO.
2. Vita3K: not used (owner said no).
3. Real Vita: seen on USB (054c:05d3, Sony "PS Vita" mass storage type), but the memory card is not
   mounted, there is no vitacompanion/FTP, and installing needs a VPK, which the owner does not want.
   Not used.

Consequence: nothing can be MEASURED right now, and NEXT_TASK rule 1 says an unmeasured change does
not count. So no renderer/game-code changes were made today. Not guessed on purpose.

## What unblocks work (needs the owner, one thing is enough)
- put a disc image on the PC again (even temporarily, outside the repo) -> level 1 works fully, or
- allow level 3 (VPK/eboot copy to the connected Vita), or
- mount the card so existing logs/dumps (race.ram, race.spr, log.txt) can be read for Track B ranking.

## Next steps once unblocked (in order)
Track A step 1 (counters per MSCAL operand: chunks, vertices, clip chunks, culled triangles; model vs 2D
draws; distinct GS states per frame) in the `[vu] VU1 programs` line (engine/runtime/src/system.cpp
report_vu_time). Track B step 1 (rank hot EE functions over a race with the existing sampler).
