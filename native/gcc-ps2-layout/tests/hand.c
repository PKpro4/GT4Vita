/* "Game" side, as the decomp writes it: PS2 vtables as data, VEntry dispatch by hand. */
typedef struct { short delta; short index; void *fn; } VEntry;
typedef struct Obj { int a; const VEntry *vt; int b; } Obj;   /* B: a at 0, vptr at 4, b at 8 */
extern void func_B_dtor(void *, int);
extern int func_B_get(void *);
extern int func_B_add(void *, int);
extern int func_C_get(void *);
const VEntry D_vt_B[4] = { {0, 0, 0}, {0, 0, (void *)func_B_dtor}, {0, 0, (void *)func_B_get}, {0, 0, (void *)func_B_add} };
/* C: same slots, but get is reached with this + 8 (a delta, as for a non-first base). */
const VEntry D_vt_C[4] = { {0, 0, 0}, {0, 0, (void *)func_B_dtor}, {8, 0, (void *)func_C_get}, {0, 0, (void *)func_B_add} };

int hand_call_get(Obj *o) { const VEntry *e = (const VEntry *)((const char *)o->vt + 8 * 2); return ((int (*)(void *))e->fn)((char *)o + e->delta); }
int hand_call_add(Obj *o, int k) { const VEntry *e = (const VEntry *)((const char *)o->vt + 8 * 3); return ((int (*)(void *, int))e->fn)((char *)o + e->delta, k); }
void hand_delete(Obj *o) { const VEntry *e = (const VEntry *)((const char *)o->vt + 8 * 1); ((void (*)(void *, int))e->fn)((char *)o + e->delta, 3); }
static Obj g_hand_obj;
Obj *hand_make(int a, int b) { g_hand_obj.a = a; g_hand_obj.b = b; g_hand_obj.vt = D_vt_B; return &g_hand_obj; }
Obj *hand_make_c(int a, int b) { g_hand_obj.a = a; g_hand_obj.b = b; g_hand_obj.vt = D_vt_C; return &g_hand_obj; }
