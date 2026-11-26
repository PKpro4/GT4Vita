/* The PS2 EE kernel on Linux (pthreads): one big lock, taken by whichever PS2 thread runs;
   released only where the PS2 kernel could switch (waits, sleeps, rotate). Vblank at 60 Hz. */
#define _GNU_SOURCE
#include <pthread.h>
#include <sched.h>
#include <unistd.h>
#include <stdio.h>
#include <stdint.h>

extern void port_log(const char *fmt, ...);

static pthread_mutex_t big = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cv = PTHREAD_COND_INITIALIZER;   /* broadcast on every state change */
static int big_ready;

void ps2_kernel_init(void) { if (!big_ready) { big_ready = 1; pthread_mutex_lock(&big); } }
static void release(void) { pthread_mutex_unlock(&big); }
static void acquire(void) { pthread_mutex_lock(&big); }

typedef struct { int count, max_count, init_count, wait_threads; unsigned attr, option; } SemaParam;
#define MAX_SEMA 256
static struct { int used, count; } sema[MAX_SEMA];

static int create_sema(SemaParam *p)
{
    int i;
    for (i = 1; i < MAX_SEMA; i++)
        if (!sema[i].used) { sema[i].used = 1; sema[i].count = p->init_count; return i; }
    return -1;
}
static int wait_sema(int id)
{
    if (id <= 0 || id >= MAX_SEMA || !sema[id].used) return -1;
    while (sema[id].count <= 0) pthread_cond_wait(&cv, &big);
    sema[id].count--;
    return id;
}
static int poll_sema(int id)
{
    if (id <= 0 || id >= MAX_SEMA || !sema[id].used) return -1;
    if (sema[id].count <= 0) return -0x1A1;
    sema[id].count--;
    return id;
}
static int signal_sema(int id)
{
    if (id <= 0 || id >= MAX_SEMA || !sema[id].used) return -1;
    sema[id].count++;
    pthread_cond_broadcast(&cv);
    return id;
}

typedef struct { int status; uint32_t func, stack; int stack_size; uint32_t gp; int init_prio, cur_prio;
                 unsigned attr, option; } ThreadParam;
#define MAX_THREAD 256
static struct { uint32_t func; int prio; int wakeups; } thr[MAX_THREAD];
static __thread int my_id;
static int nthreads = 1;

static int current_thread(void) { return my_id ? my_id : 1; }

static int create_thread(ThreadParam *p)
{
    if (nthreads + 1 >= MAX_THREAD) return -1;
    nthreads++;
    thr[nthreads].func = p->func;
    thr[nthreads].prio = p->init_prio;
    return nthreads;
}
static struct { int id; int arg; } start_args[MAX_THREAD];

static void *thread_main(void *v)
{
    int id = (int)(intptr_t)v;
    my_id = id;
    acquire();
    port_log("[kernel] thread %d starts at %08x\n", id, thr[id].func);
    ((void (*)(int))(uintptr_t)thr[id].func)(start_args[id].arg);
    port_log("[kernel] thread %d returned\n", id);
    release();
    return 0;
}
static int start_thread(int id, int arg)
{
    pthread_t t; pthread_attr_t at;
    if (id <= 1 || id > nthreads) return -1;
    start_args[id].id = id; start_args[id].arg = arg;
    pthread_attr_init(&at);
    pthread_attr_setstacksize(&at, 4 << 20);
    pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
    pthread_create(&t, &at, thread_main, (void *)(intptr_t)id);
    return 0;
}
static int sleep_thread(void)
{
    int id = current_thread();
    if (thr[id].wakeups > 0) { thr[id].wakeups--; return id; }
    thr[id].wakeups = -1;
    while (thr[id].wakeups < 0) pthread_cond_wait(&cv, &big);
    thr[id].wakeups--;  /* consume the wakeup that woke us */
    if (thr[id].wakeups < 0) thr[id].wakeups = 0;
    return id;
}
static int wakeup_thread(int id)
{
    if (id <= 0 || id > nthreads) return -1;
    if (thr[id].wakeups < 0) thr[id].wakeups = 1; else thr[id].wakeups++;
    pthread_cond_broadcast(&cv);
    return id;
}
static int rotate(void) { release(); sched_yield(); acquire(); return 0; }

#define MAX_HANDLER 32
static struct { int cause; uint32_t fn; uint32_t arg; } intc[MAX_HANDLER];
static uint32_t osd_config;
static int nintc;
static unsigned intc_enabled;
static int vblank_started;

static void raise_intc(int cause)
{
    int i;
    if (!(intc_enabled & (1u << cause))) return;
    for (i = 0; i < nintc; i++)
        if (intc[i].fn && intc[i].cause == cause)
            ((int (*)(int))(uintptr_t)intc[i].fn)(cause);
}
static void *vblank_main(void *v)
{
    (void)v;
    for (;;) {
        usleep(16000);
        acquire();
        raise_intc(2);
        raise_intc(3);
        release();
    }
    return 0;
}
static int add_intc_handler(int cause, uint32_t fn, int next, uint32_t arg)
{
    (void)next;
    if (nintc >= MAX_HANDLER) return -1;
    intc[nintc].cause = cause; intc[nintc].fn = fn; intc[nintc].arg = arg;
    if (!vblank_started) { pthread_t t; vblank_started = 1; pthread_create(&t, 0, vblank_main, 0); pthread_detach(t); }
    return ++nintc;
}

/* ---- dispatcher ---- */
int ps2_syscall(int n, int a0, int a1, int a2, int a3)
{
    static unsigned char seen[512];
    int k = n < 0 ? -n : n;
    switch (k) {
    case 0x10: return add_intc_handler(a0, (uint32_t)a1, a2, (uint32_t)a3);   /* AddIntcHandler */
    case 0x11: if (a1 > 0 && a1 <= nintc) intc[a1 - 1].fn = 0; return 0;     /* RemoveIntcHandler */
    case 0x14: intc_enabled |= 1u << a0; return 1;                            /* EnableIntc */
    case 0x15: intc_enabled &= ~(1u << a0); return 1;                         /* DisableIntc */
    case 0x20: return create_thread((ThreadParam *)(uintptr_t)a0);            /* CreateThread */
    case 0x21: return 0;                                                      /* DeleteThread */
    case 0x22: return start_thread(a0, a1);                                   /* StartThread */
    case 0x23: release(); pthread_exit(0); return 0;                            /* ExitThread */
    case 0x29: return rotate();                                               /* RotateThreadReadyQueue */
    case 0x2F: return current_thread();                                       /* GetThreadId */
    case 0x32: return sleep_thread();                                         /* SleepThread */
    case 0x33: case 0x34: return wakeup_thread(a0);                           /* (i)WakeupThread */
    case 0x3C: return a1 ? a1 : 0x01E00000;                                   /* SetupThread: stack top */
    case 0x3D: return a0;                                                     /* SetupHeap */
    case 0x3E: return 0x01D00000;                                             /* EndOfHeap */
    case 0x4A: osd_config = *(uint32_t *)(uintptr_t)a0; return 0;                 /* SetOsdConfigParam */
    case 0x4B: *(uint32_t *)(uintptr_t)a0 = osd_config; return 0;                 /* GetOsdConfigParam: 4:3, English */
    case 0x40: return create_sema((SemaParam *)(uintptr_t)a0);                /* CreateSema */
    case 0x41: if (a0 > 0 && a0 < MAX_SEMA && sema[a0].used) { sema[a0].used = 0; } return a0;
    case 0x42: case 0x43: return signal_sema(a0);                             /* (i)SignalSema */
    case 0x44: return wait_sema(a0);                                          /* WaitSema */
    case 0x45: case 0x46: return poll_sema(a0);                               /* (i)PollSema */
    case 0x64: case 0x68: return 0;                                           /* FlushCache, ... */
    }
    if (k < 512 && !seen[k]) { seen[k] = 1; port_log("[kernel] syscall %d (0x%x) not implemented, args %x %x %x %x\n", n, k, a0, a1, a2, a3); }
    return 0;
}
