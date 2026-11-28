/* test-only replacement of the decomp include/types.h: no 128-bit (mode(TI)) typedefs, so it builds for ARM and -m32 */
#ifndef TYPES_H
#define TYPES_H
typedef signed char s8; typedef unsigned char u8; typedef short s16; typedef unsigned short u16;
typedef int s32; typedef unsigned int u32; typedef long long s64; typedef unsigned long long u64;
typedef float f32; typedef double f64;
#endif
