#ifndef EE_KERNEL_H
#define EE_KERNEL_H
/* ARM stand-in for include/ee_kernel.h: interrupt exit is a barrier, $gp is a plain variable. */
#define ExitHandler() gt4_sync()
extern unsigned gt4_gp_reg;
static __inline__ void *GetGp(void) { return (void *)gt4_gp_reg; }
static __inline__ void *SetGp(void *gp) { void *old = (void *)gt4_gp_reg; gt4_gp_reg = (unsigned)gp; return old; }
#endif
