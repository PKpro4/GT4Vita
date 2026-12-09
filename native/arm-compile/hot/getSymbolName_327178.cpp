/* MSymbolMap::getSymbolName(int id) (guest 0x00327178), clean C++ for the biased-pointer hybrid.
 * Own rewrite of the behaviour of the MIT gt4-decomp source
 * (src/adhoc/unit_00324810/MSymbolMap__getSymbolName.cpp): a LINEAR search by value through the
 * red-black tree of a map<Str,int> (SGI STL layout), written directly on the node layout instead of
 * pulling the STL templates into the biased-pointer world.
 *
 * Node (offsets verified against the Ghidra reading of the real code, not committed):
 *   +4 parent, +8 left, +0xC right, +0x10 key (Str = one pointer to chars, Rep header 16 bytes before)
 *   +0x14 mapped int. Map header node = *(self+0x34); header->left (+8) is the first (leftmost) node.
 * Same quirk as the original: when the id is missing the dump function is called and the code then
 * still reads the key of the end() node (the header) -- kept on purpose, do not "fix".
 *
 * Calls back into recompiled guest code (resolved by the hybrid): 0x576788 / 0x5767C0 (lock/unlock),
 * 0x30C2C8 (Out ctor), 0x327338 (dump), 0x5C11A8 (heap name), 0x326798 (free).
 * Compile: arm-vita-eabi-g++ -std=gnu++11 -O2 -fno-exceptions -fno-rtti -Inative/arm-compile/shim -c
 */
#include "gt4_guest.h"

struct Node { int color; GP<Node> parent, left, right; GP<char> key; int value; };
struct Map { char pad[0x34]; GP<Node> header; };
struct Rep { int len, cap, ref, sel; };
struct HeapName { GP<const char> name; };
struct Out { int m0, m4; GP<char> str; };

extern "C" void func_00576788(GP<Map>);
extern "C" void func_005767C0(GP<Map>);
extern "C" void func_00327338(GP<Map>, GP<Out>);
extern "C" void func_00326798(GP<void>, int size, int align, GP<const char>);
extern "C" GP<HeapName> func_005C11A8();
extern "C" void func_0030C2C8(GP<Out>) ;                 /* Out::Out() */
extern "C" char D_0069E910[];                             /* "" (guest data), see biasptr.py D_ handling */
#define EMPTY_STR GP<const char>::from(gt4_addr(D_0069E910).addr())

/* in-order successor, exactly as in the STL _Rb_tree_increment */
static inline GP<Node> next(GP<Node> x) {
    if (x->right.a) {
        x = x->right;
        while (x->left.a) x = x->left;
    } else {
        GP<Node> y = x->parent;
        while (x == y->right) { x = y; y = y->parent; }
        if (x->right != y) x = y;
    }
    return x;
}

extern "C" GP<const char> hot_getSymbolName_327178(GP<Map> self, int id) {
    func_00576788(self);
    const GP<Node> end = self->header;
    GP<Node> it = end->left;
    if (it != end) {
        while (it->value != id) {
            it = next(it);
            if (it == end) break;
        }
    }
    if (it == end) {
        Out out;
        func_0030C2C8(gt4_addr(out));
        func_00327338(self, gt4_addr(out));
        Rep *r = (Rep *)(out.str.host()) - 1;         /* ~Str */
        if (--r->ref == 0)
            func_00326798(GP<void>::from(out.str.a - 16), r->cap + 0x10, 4, func_005C11A8()->name);
    }
    GP<const char> name;
    Rep *rep = (Rep *)(it->key.host()) - 1;
    if (rep->len == 0) name = EMPTY_STR;
    else {
        it->key.host()[rep->len] = 0;                  /* terminate */
        name = GP<const char>::from(it->key.a);
    }
    func_005767C0(self);
    return name;
}
