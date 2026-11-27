/* Host side: real virtuals, compiled with GCC_PS2_VPTR=1 GCC_PS2_VTABLE=1. */
typedef unsigned int size_t_;
static char heap[4096]; static unsigned used;
void *operator new(unsigned int n) { void *p = heap + used; used += (n + 7) & ~7u; return p; }
int g_deleted, g_dtor_flags, g_dtor_calls;
void operator delete(void *) noexcept { ++g_deleted; }
void operator delete(void *, unsigned int) noexcept { ++g_deleted; }
extern "C" void __cxa_pure_virtual() { for (;;) ; }

struct A { int a; virtual ~A(); virtual int get(); virtual int add(int k); };
struct B : A { int b; ~B(); int get() __asm__("func_B_get"); int add(int k) __asm__("func_B_add"); };
A::~A() {}
int A::get() { return -1; }
int A::add(int) { return -1; }
B::~B() { ++g_dtor_calls; }
int B::get() { return a * 100 + b; }
int B::add(int k) { return a + b + k; }
/* What the tool will generate for each destructor of a PS2 class: the PS2 entry point. */
extern "C" void func_B_dtor(B *p, int flags) { g_dtor_flags = flags; p->B::~B(); if (flags & 1) ::operator delete(p); }
extern "C" int func_C_get(char *p) { return *(int *)(p - 8) * 1000; }  /* reached with this + 8 */

struct Obj;
extern "C" int hand_call_get(Obj *); extern "C" int hand_call_add(Obj *, int); extern "C" void hand_delete(Obj *);
extern "C" Obj *hand_make(int, int); extern "C" Obj *hand_make_c(int, int);

extern "C" int test_main() {
  int fail = 0;
  B *h = new B; h->a = 3; h->b = 4;                         /* host constructor stores _ZTV1B + 8 = D_vt_B */
  if ((char *)&h->b - (char *)h != 8) fail |= 1;            /* layout: a, vptr, b */
  if (hand_call_get((Obj *)h) != 304) fail |= 2;            /* hand-written dispatch on a host object */
  if (hand_call_add((Obj *)h, 10) != 17) fail |= 4;
  A *p = (A *)hand_make(5, 6);                               /* object built the hand-written way */
  if (p->get() != 506) fail |= 8;                            /* host virtual call through the PS2 table */
  if (p->add(1) != 12) fail |= 16;
  A *c = (A *)hand_make_c(7, 0);
  if (c->get() != 7000) fail |= 32;                          /* delta applied */
  g_deleted = 0; g_dtor_calls = 0;
  delete h;                                                  /* host delete -> PS2 slot, flags 3 */
  if (g_dtor_flags != 3 || g_deleted != 1 || g_dtor_calls != 1) fail |= 64;
  hand_delete((Obj *)p);
  if (g_dtor_calls != 2 || g_deleted != 2) fail |= 128;
  return fail;
}
