/* GT4 Linux32 test runtime: host the decompiled game in a 32-bit Linux process (derived from
   port/runtime/main.c). PS2 RAM 0x00100000-0x02000000 is mmap'd at its own address. */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <stdint.h>
#include <string.h>
#include <signal.h>
#include <ucontext.h>
#include <sys/mman.h>
#include <unistd.h>

extern const struct { unsigned addr; void *fn; } port_thunks[];
extern const unsigned port_thunk_count;
extern const struct { void **host; unsigned ps2; const char *name; const unsigned short *map; unsigned nmap; } port_vtabs[];
extern const unsigned port_vtab_count;
#define PS2_RAM_BASE 0x00100000u
#define PS2_RAM_SIZE 0x01F00000u
static FILE *logf;
static void plog(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt); vfprintf(stderr, fmt, ap); va_end(ap);
    if (logf) { va_start(ap, fmt); vfprintf(logf, fmt, ap); va_end(ap); fflush(logf); }
}

void port_log(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt); vfprintf(stderr, fmt, ap); va_end(ap);
    if (logf) { va_start(ap, fmt); vfprintf(logf, fmt, ap); va_end(ap); fflush(logf); }
}

extern void ps2_kernel_init(void);
extern const unsigned port_missing[];
extern const unsigned port_missing_count;
extern char port_missing_entry[] __asm__("port_missing");


void port_missing_hit(unsigned addr)
{
    static unsigned seen[4096]; static unsigned n; unsigned i;
    for (i = 0; i < n; i++) if (seen[i] == addr) return;
    if (n < 4096) seen[n++] = addr;
    port_log("[missing] %08x called through a pointer (no host code yet)\n", addr);
}
void port_stub_hit(unsigned addr, const char *name)
{
    static unsigned seen[4096]; static unsigned n; unsigned i;
    for (i = 0; i < n; i++) if (seen[i] == addr) return;
    if (n < 4096) seen[n++] = addr;
    plog("[stub] %08x %s\n", addr, name);
}

static unsigned ps2_function_of(uintptr_t pc)
{
    unsigned i, best = 0;
    uintptr_t bestfn = 0;
    for (i = 0; i < port_thunk_count; i++) {
        uintptr_t f = (uintptr_t)port_thunks[i].fn;
        if (f <= pc && f > bestfn) { bestfn = f; best = port_thunks[i].addr; }
    }
    if (pc >= PS2_RAM_BASE && pc < PS2_RAM_BASE + PS2_RAM_SIZE) return (unsigned)pc | 0;
    return best;
}
static int has_host_code(unsigned addr)
{
    unsigned i;
    for (i = 0; i < port_thunk_count; i++) if (port_thunks[i].addr == addr) return 1;
    return 0;
}
static void on_crash(int sig, siginfo_t *si, void *uc_)
{
    ucontext_t *uc = uc_;
    unsigned eip = uc->uc_mcontext.gregs[REG_EIP], *esp = (unsigned *)uc->uc_mcontext.gregs[REG_ESP];
    unsigned *ebp = (unsigned *)uc->uc_mcontext.gregs[REG_EBP];
    int i;
    plog("\n[crash] signal %d at eip %08x (in PS2 function %08x), fault address %p\n", sig, eip, ps2_function_of(eip), si->si_addr);
    plog("  return address on stack %08x (in PS2 function %08x)\n", esp[0], ps2_function_of(esp[0]));
    for (i = 0; i < 12 && ebp && (uintptr_t)ebp > 0x1000; i++) {
        unsigned *nx;
        plog("  frame %2d: %08x (in PS2 function %08x)\n", i, ebp[1], ps2_function_of(ebp[1]));
        nx = (unsigned *)ebp[0];
        if (nx <= ebp) break;
        ebp = nx;
    }
    _exit(3);
}
static int load_elf(const char *path)
{
    FILE *f = fopen(path, "rb");
    unsigned char eh[52];
    unsigned i, phoff, phnum, phentsize, loaded = 0;
    if (!f) { plog("cannot open %s\n", path); return 0; }
    if (fread(eh, 1, 52, f) != 52 || memcmp(eh, "\x7f" "ELF", 4)) { plog("%s is not an ELF\n", path); return 0; }
    phoff = *(uint32_t *)(eh + 28); phentsize = *(uint16_t *)(eh + 42); phnum = *(uint16_t *)(eh + 44);
    for (i = 0; i < phnum; i++) {
        uint32_t ph[8];
        fseek(f, phoff + i * phentsize, SEEK_SET);
        if (fread(ph, 4, 8, f) != 8) break;
        if (ph[0] != 1) continue;  /* PT_LOAD */
        {
            uint32_t off = ph[1], vaddr = ph[2], filesz = ph[4], memsz = ph[5];
            if (vaddr < PS2_RAM_BASE || vaddr + memsz > (PS2_RAM_BASE + PS2_RAM_SIZE)) {
                plog("segment %08x+%x outside the reserved RAM\n", vaddr, memsz);
                continue;
            }
            fseek(f, off, SEEK_SET);
            if (fread((void *)(uintptr_t)vaddr, 1, filesz, f) != filesz) plog("short read\n");
            memset((void *)(uintptr_t)(vaddr + filesz), 0, memsz - filesz);
            plog("loaded %08x-%08x (%u bytes from file)\n", vaddr, vaddr + memsz, filesz);
            loaded++;
        }
    }
    fclose(f);
    return loaded > 0;
}

static void *map_at(uintptr_t addr, size_t size, const char *what)
{
    void *p = mmap((void *)addr, size, PROT_READ | PROT_WRITE | PROT_EXEC,
                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    plog("%-28s %08lx: %s\n", what, (unsigned long)addr, p == (void *)addr ? "mapped" : "NOT available");
    return p == (void *)addr ? p : 0;
}
static int setup_ok;

/* Runs before every other constructor (the game's sources have global C++ objects whose
   constructors the C runtime runs at start-up): the data image and thunks must be in place first. */
__attribute__((constructor(101))) static void port_setup(void)
{
    const char *elf = getenv("GT4_ELF") ? getenv("GT4_ELF") : "orig/SCUS-97328/CORE.GT4.elf";
    unsigned i;
    logf = fopen("gt4_port.log", "w");
    setvbuf(stderr, 0, _IOLBF, 0);
    {
        struct sigaction sa; static char altstack[65536]; stack_t ss = { altstack, 0, sizeof altstack };
        sigaltstack(&ss, 0);
        memset(&sa, 0, sizeof sa);
        sa.sa_sigaction = on_crash; sa.sa_flags = SA_SIGINFO | SA_ONSTACK; sigemptyset(&sa.sa_mask);
        sigaction(SIGSEGV, &sa, 0); sigaction(SIGILL, &sa, 0); sigaction(SIGBUS, &sa, 0); sigaction(SIGFPE, &sa, 0);
    }
    plog("GT4 Linux32 runtime: %u PS2 functions with host code\n", port_thunk_count);
    if (!map_at(PS2_RAM_BASE, PS2_RAM_SIZE, "PS2 RAM")) { plog("cannot reserve PS2 RAM (vm.mmap_min_addr?)\n"); _exit(2); }
    if (!load_elf(elf)) _exit(2);
    /* functions without host code first (a logging `call`), then the real jumps, which win */
    for (i = 0; i < port_missing_count; i++) {
        unsigned char *p = (unsigned char *)(uintptr_t)port_missing[i];
        p[0] = 0xE8;  /* call rel32 */
        *(int32_t *)(p + 1) = (int32_t)((char *)port_missing_entry - (char *)(p + 5));
    }
    plog("wrote %u logging thunks for functions without host code\n", port_missing_count);
    for (i = 0; i < port_thunk_count; i++) {
        unsigned char *p = (unsigned char *)(uintptr_t)port_thunks[i].addr;
        p[0] = 0xE9;  /* jmp rel32 */
        *(int32_t *)(p + 1) = (int32_t)((char *)port_thunks[i].fn - (char *)(p + 5));
    }
    plog("wrote %u jmp thunks\n", port_thunk_count);
    /* host vtables: Itanium layout {offset_to_top, typeinfo, fn...} built from the PS2 tables: an 8-byte
       entry {s16 delta, s16 index, u32 fn} per slot, the first entry holding the typeinfo and the
       functions starting at table + 8; vtmap.json says which PS2 slot each Itanium slot takes
       (ee-gcc 2.96 has one slot per virtual destructor, Itanium two) */
    {
        unsigned v, k, nz = 0, total = 0, short_tab = 0;
        for (v = 0; v < port_vtab_count; v++) {
            unsigned char *t = (unsigned char *)(uintptr_t)port_vtabs[v].ps2;
            void **h = port_vtabs[v].host;
            h[0] = 0; h[1] = 0;
            for (k = 0; k < port_vtabs[v].nmap; k++) {
                unsigned slot = port_vtabs[v].map[k];
                unsigned fn = *(unsigned *)(t + 8 + 8 * slot + 4);
                if (fn < 0x00100000u || fn >= 0x00617A80u || (fn & 3u)) { short_tab++; break; }
                if (*(short *)(t + 8 + 8 * slot) != 0) nz++;
                h[2 + k] = (void *)(uintptr_t)fn;
                total++;
            }
        }
        plog("built %u host vtables (%u slots, %u with a non-zero this-adjust, %u cut short)\n", port_vtab_count, total, nz, short_tab);
    }
    map_at(0x70000000, 0x4000, "scratchpad");
    map_at(0x10000000, 0x10000, "EE hardware registers");
    map_at(0x11000000, 0x10000, "VU0/VU1 memory");
    map_at(0x12000000, 0x2000, "GS privileged registers");
    plog("setup done; game constructors run next\n");
    setup_ok = 1;
}

int main(int argc, char **argv)
{
    plog("main reached (setup %s)\n", setup_ok ? "ok" : "MISSING");
    ps2_kernel_init();

    plog("running static constructors\n");
    if (has_host_code(0x005ADF20)) ((void (*)(void))0x005ADF20)(); else plog("skip 005ADF20 (no host code)\n");
    if (has_host_code(0x0048EF90)) ((void (*)(void))0x0048EF90)(); else plog("skip 0048EF90 (no host code)\n");
    if (!has_host_code(0x00107F08)) { plog("main has no host code\n"); return 2; }
    plog("calling main (func_00107F08)\n");
    {
        int r = ((int (*)(int, char **))0x00107F08)(argc, argv);
        plog("main returned %d\n", r);
    }
    return 0;
}
