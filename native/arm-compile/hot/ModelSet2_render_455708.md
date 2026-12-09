# ModelSet2::_render (0x455708, 4176 bytes): analysis, NOT rewritten

Read in Ghidra (output not committed). Findings in my own words:

- It is a **bytecode interpreter** for a model's display program, not number crunching. Entry: instance
  record at `*(this+0x38) + index*0x28`, program pointer at record+0x18, op loop `switch(byte)` with ~70
  opcodes (0x00 end, 0x01/0x30-0x3F/0x47 nop, 0x02/0x03 call sub-program by 1/2-byte index, 0x04/0x05
  load a value from a table at this+0x3C, 0x06/0x07 branch on a callback result (virtual call through
  the object at param+0x14), 0x08/0x09 relative jumps, 0x0A bounding-box test then skip, 0x0B-0x16 and
  higher: one call each into the 0x4A xxxx / 0x4AB040 draw-state functions with operands read from the stream).
- Real arithmetic is only the **frustum cull** (start of the function and opcode 0x0A): for each of N
  (x,y,z) points of 12 bytes: VU0 matrix multiply (vmula/vmadd), `vclip`, collect the clip flags,
  AND them over all points (0 = not fully outside), OR them (any flag = needs clipping). Outcome 0 = cull
  (return 0), 1 = partly outside (push state 0x11 via 0x4AB040, pop with 0x4A1638 at the end), 2 = inside.
  A debug flag (DAT_00623890) changes how flag bit 0x10 is treated.
- Consequence for the hybrid: the dispatch loop itself is cheap. Race sampler: area 0x455000 is only
  1.1-1.8% of EE samples. The cost sits in the callees (0x4A7xxx/0x4AB040 etc.), so converting
  _render alone would gain about nothing; convert/measure the callees first. A faithful rewrite also needs the
  COP2 semantics (vclip flag layout) transcribed exactly: not guessed, left for when a measurement asks for it.
- No decomp source exists (src/engine/unit_00450248 has only the wrapper ModelSet2__render).
