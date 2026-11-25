/* gt4_ps2_shim.h -- portable C stand-ins for the PS2 (EE) inline asm used by the decomp.
 * Force-included (-include) when building for ARM.  See REPORT.md for exactness notes.
 * Works as C (gnu89) and C++ (gnu++98). */
#ifndef GT4_PS2_SHIM_H
#define GT4_PS2_SHIM_H

#define __builtin_stdarg_start(ap, last) __builtin_va_start(ap, last)

#ifdef __cplusplus
extern "C" {
#endif

/* ---- FPU ------------------------------------------------------------ */
/* EE FPU has no NaN/Inf and flushes denormals; min/max compare as sign-magnitude ints.
 * For finite normal inputs these are identical to the C versions below. */
static __inline__ float gt4_min_s(float a, float b) { return b < a ? b : a; }
static __inline__ float gt4_max_s(float a, float b) { return b > a ? b : a; }
static __inline__ float gt4_abs_s(float a) { union { float f; unsigned u; } x; x.f = a; x.u &= 0x7fffffffu; return x.f; }
/* EE sqrt.s: sqrt(|x|), (neg input only sets a flag). */
static __inline__ float gt4_sqrt_s(float a) { return __builtin_sqrtf(gt4_abs_s(a)); }
/* EE rsqrt.s fd,fs,ft = fs / sqrt(|ft|); div-by-zero saturates to +-FLT_MAX on EE, +-inf here. */
static __inline__ float gt4_rsqrt_s(float a, float b) { return a / __builtin_sqrtf(gt4_abs_s(b)); }
/* EE cvt.w.s always truncates toward zero; result bits are an int, returned as float bit pattern. */
static __inline__ float gt4_cvt_w_s(float a) { union { float f; int i; } x; x.i = (int)a; return x.f; }
static __inline__ float gt4_cvt_s_w(float bits) { union { float f; int i; } x; x.f = bits; return (float)x.i; }
static __inline__ float gt4_mtc1(int i) { union { float f; int i; } x; x.i = i; return x.f; }
static __inline__ int   gt4_mfc1(float f) { union { float f; int i; } x; x.f = f; return x.i; }

/* ---- MMI ------------------------------------------------------------ */
/* plzcw, low word only: count of leading bits equal to the sign bit, minus 1. */
static __inline__ int gt4_plzcw(int x) {
    unsigned w = (unsigned)x;
    if (x < 0) w = ~w;
    return (w == 0 ? 32 : __builtin_clz(w)) - 1;
}

/* ---- system / barriers ---------------------------------------------- */
static __inline__ void gt4_sync(void) { __sync_synchronize(); }
static __inline__ void gt4_nop(void) { }
static __inline__ void gt4_trap(void) { __builtin_trap(); }
static __inline__ unsigned gt4_mfc0_status(void) { return 0; }   /* COP0 Status: not modelled */
extern unsigned gt4_gp_reg;                                      /* $gp stand-in */
static __inline__ unsigned gt4_read_gp(void) { return gt4_gp_reg; }

#ifdef __cplusplus
}
#endif
#endif
