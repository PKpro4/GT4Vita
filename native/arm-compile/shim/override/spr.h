#ifndef SPR_H
#define SPR_H
/* ARM stand-in for include/spr.h: the PS2 scratchpad (0x70002000) is a 16 KB static buffer here.
 * Casts like (T*)0x70002000 written directly in sources are NOT redirected (they will fault). */
extern unsigned char gt4_spr_mem[16384] __attribute__((aligned(16)));
static inline void *spr_base(void) { return gt4_spr_mem; }
#endif
