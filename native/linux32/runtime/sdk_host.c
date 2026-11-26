/* Host versions of GT4 functions in the SDK/library area that have no decompiled C yet. Written from the
   MIPS (Ghidra 12.2 + ghidra-emotionengine-reloaded output, checked against llvm-objdump). There is no IOP in
   the native build, so the SIF (EE<->IOP) set-up calls only record that they ran. */
#include <stdint.h>
#include <string.h>
#include <sched.h>
typedef uint32_t u32; typedef uint16_t u16; typedef uint8_t u8; typedef uint64_t u64;
#define W32(a) (*(volatile u32 *)(uintptr_t)(a))
#define W16(a) (*(volatile u16 *)(uintptr_t)(a))
#define W8(a)  (*(volatile u8 *)(uintptr_t)(a))
extern int ps2_syscall(int n, int a0, int a1, int a2, int a3);
extern void port_log(const char *fmt, ...);
/* game functions with host code */
extern int func_00578CF0(int align, int size);           /* aligned allocation (retries) */
extern int *func_00579CB8(int *out, int *in, int align);  /* align a {base,size} range */
extern int func_005785F0(int prio);                       /* clamp a priority */
extern void func_00574FC8(int obj, int kind);             /* thread object init */
extern int func_00578618(int handle);                     /* handle -> kernel thread id */
extern void func_00574EE8(int obj, int x);
extern void func_005786A8(int obj);
extern void func_00575DA0(int mem);

/* 0x005B72A8 / 0x005B72F8: disable / enable interrupts; return "were enabled" (no interrupts on the host) */
int func_005B72A8(void) { return 0; }
int func_005B72F8(void) { return 0; }

/* 0x00577F80: wait a little (sleep in a handler, else yield) */
void func_00577F80(void) { sched_yield(); }

/* 0x005B0BB0: register a SIF command handler: no IOP, nothing will call it */
void func_005B0BB0(int cmd, int fn, int arg) { (void)cmd; (void)fn; (void)arg; }

/* 0x005B1028: sceSifInitCmd */
void func_005B1028(int x) { (void)x; W32(0x006582B4) = 1; }

/* 0x005B28F0: sceSifInitRpc */
int func_005B28F0(void) { W32(0x0065833C) = 1; W32(0x00658340) = 0; return 0; }

/* 0x0057FBEC: copy two 64-byte default tables */
int func_0057FBEC(void *a, void *b) { memcpy(a, (void *)0x00655DF0, 64); memcpy(b, (void *)0x00655E30, 64); return 0; }

/* 0x0055E948: reset two 0x1D0-byte channel blocks to their defaults */
void func_0055E948(int p)
{
    int k, j;
    memset((void *)(uintptr_t)p, 0, 0x3B8);
    for (k = 0; k < 2; k++) {
        int base = p + k * 0x1D0;
        for (j = 0; j < 24; j++) {
            int e = base + 8 + j * 0x10;
            W32(e + 8) = 0x5000; W16(e + 0xC) = 0xF; W16(e + 0xE) = 0x2000;
        }
        W32(base + 0x1A0) = 0xFFFFFF; W32(base + 0x1A8) = 0xFFFFFF;
        W16(base + 0x188) = 0x3FFF; W16(base + 0x18A) = 0x3FFF; W16(base + 0x18C) = 0x7FFF; W16(base + 0x18E) = 0x7FFF;
        W8(base + 0x1C1) = 1; W8(base + 0x1C3) = 4;
        if (k == 0) { W32(base + 0x1CC) = 0x1DFFFF; W32(base + 0x1B0) = 0xFC0; }
        else { W16(base + 0x192) = 0x7FFF; W32(base + 0x1CC) = 0x1FFFFF; W32(base + 0x1B0) = 0xFCC; W16(base + 0x190) = 0x7FFF; }
    }
}

/* 0x005786F0: entry of every thread made by 0x00578968: run fn(arg), then tidy up and exit */
void func_005786F0(int obj)
{
    int fr = 0;
    ((void (*)(int))(uintptr_t)W32(obj + 0x38))((int)W32(obj + 0x3C));
    (void)func_00578618((int)W32(obj + 0x30));
    if (W32(obj + 0x40) == 0) func_00574EE8(obj, 1);
    else {
        if (W32(obj + 0x44)) { W32(obj + 0x44) = 0; fr = (int)W32(obj + 0x48); }
        func_005786A8(obj);
    }
    if (fr) func_00575DA0(fr);
    ps2_syscall(0x23, 0, 0, 0, 0);  /* ExitDeleteThread: the host kernel's ExitThread */
}

/* 0x00578968: make a thread object: stack (allocated if opt->stack is 0), kernel thread entering 0x005786F0,
   object at the top of the stack. entry = {fn, arg}; returns the object. */
int func_00578968(u32 *entry, int *opt, int prio)
{
    int stack = opt[0], alloc = stack == 0, size = opt[1] ? opt[1] : 0x2000, in[2], out[2], top, obj, id;
    u32 tp[12], g;
    if (alloc) stack = func_00578CF0(0x10, size);
    in[0] = stack; in[1] = size;
    func_00579CB8(out, in, 0x10);
    top = (u32)out[1] > 0x50 ? out[1] - 0x50 : 0;
    memset(tp, 0, sizeof tp);
    tp[1] = 0x005786F0; tp[2] = (u32)out[0]; tp[3] = (u32)top; tp[4] = 0; tp[5] = (u32)func_005785F0(prio);
    obj = out[0] + top;
    port_log("[sdk] thread object: stack %08x size %x -> base %08x size %x, object %08x\n", stack, size, out[0], out[1], obj);
    if (obj) func_00574FC8(obj, 0);
    while ((id = ps2_syscall(0x20, (int)(uintptr_t)tp, 0, 0, 0)) == -1) func_00577F80();
    g = (W32(0x00874950 + id * 4) + 1) & 0xFFFF; W32(0x00874950 + id * 4) = g;
    W32(obj + 0x30) = (u32)id | g << 8;
    W32(obj + 0x38) = entry[0]; W32(obj + 0x3C) = entry[1];
    W32(obj + 0x44) = (u32)alloc;
    W32(obj + 0x48) = (u32)stack; W32(obj + 0x4C) = (u32)size;
    return obj;
}

/* 0x005AEDE0: start a thread (the SDK wrapper also clears the new context; the host kernel starts it fresh) */
int func_005AEDE0(int id, int arg) { return ps2_syscall(0x22, id, arg, 0, 0); }
