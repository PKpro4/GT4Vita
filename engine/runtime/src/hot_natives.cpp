// Hot-function natives (Track B): converted/rewritten game functions, hooked at their entry.
// Built only with -DPS2_HOT_NATIVES=ON (32-bit ARM or -m32 x86; the guest pointer shim assumes 4-byte
// pointers), and a hook runs only if its address is in natives.txt (tools/retranslate_natives.sh adds
// them; until then the code here is dead) AND its switch is set at run time:
//   PS2_HOT_CHECKHIT=1   0x003E5FD8 GT4Course::RunwayData::checkHit
//   PS2_HOT_SYMNAME=1    0x00327178 MSymbolMap::getSymbolName (overlaps the 0x3271D0 loop native; this one wins)
// Both default OFF. Verify with PS2_NATIVE_SHADOW=n (masked compare) before turning them on for good.
// natives.cpp calls hot_native_call() from its default branch through a weak symbol.
#include <cstring>
#define GT4_HOSTED_LIBC 1
#include "ps2/cpu.hpp"
#include "ps2/generated.hpp"
#include "ps2/memory.hpp"

#include <cstdint>
#include <cstdio>
#include <cstdlib>

#include "../../../native/arm-compile/hot/checkHit_3E5FD8.cpp"
#include "../../../native/arm-compile/hot/getSymbolName_327178.cpp"

extern "C" char *gt4_guest_base = nullptr;                 // set on first use: guest address a lives at g_ram + a

namespace {
thread_local ps2::Cpu *g_cur = nullptr;

bool enabled(const char *name) {
    const char *v = std::getenv(name);
    return v && v[0] == '1';
}

// Calls a recompiled guest function from native code (callee thunks of the converted files).
std::uint32_t call_guest(std::uint32_t target, std::uint32_t a0, std::uint32_t a1 = 0, std::uint32_t a2 = 0, std::uint32_t a3 = 0) {
    ps2::Cpu &c = *g_cur;
    const std::uint64_t ra = c.r[31].d[0], sp = c.r[29].d[0];
    c.r[4].d[0] = a0, c.r[5].d[0] = a1, c.r[6].d[0] = a2, c.r[7].d[0] = a3;
    ps2::call(c, target, 1);
    const std::uint32_t v0 = c.r[2].w[0];
    c.r[31].d[0] = ra, c.r[29].d[0] = sp;
    return v0;
}
}  // namespace

extern "C" void func_00576788(GP<Map> m) { call_guest(0x00576788u, m.a); }
extern "C" void func_005767C0(GP<Map> m) { call_guest(0x005767C0u, m.a); }
extern "C" void func_00327338(GP<Map> m, GP<Out> o) { call_guest(0x00327338u, m.a, o.a); }
extern "C" void func_00326798(GP<void> p, int size, int align, GP<const char> tag) { call_guest(0x00326798u, p.a, static_cast<std::uint32_t>(size), static_cast<std::uint32_t>(align), tag.a); }
extern "C" GP<HeapName> func_005C11A8() { return GP<HeapName>::from(call_guest(0x005C11A8u, 0)); }
extern "C" void func_0030C2C8(GP<Out> o) { call_guest(0x0030C2C8u, o.a); }

namespace ps2 {

bool hot_native_call(Cpu &c, std::uint32_t pc) {
    static const bool checkhit = enabled("PS2_HOT_CHECKHIT"), symname = enabled("PS2_HOT_SYMNAME");
    if (pc != 0x003E5FD8u && pc != 0x00327178u) return false;
    if (!(pc == 0x003E5FD8u ? checkhit : symname)) return false;
    if (!gt4_guest_base) gt4_guest_base = reinterpret_cast<char *>(g_ram);
    g_cur = &c;
    const std::uint32_t a0 = c.r[4].w[0], a1 = c.r[5].w[0], a2 = c.r[6].w[0], a3 = c.r[7].w[0];
    if (pc == 0x003E5FD8u) {
        // 5th argument (section) is on the guest stack at sp+16
        const std::uint32_t sp = c.r[29].w[0];
        if (a0 >= kRamSize || a1 >= kRamSize - 0x30 || a2 >= kRamSize - 12 || a3 >= kRamSize - 12 || sp + 20 >= kRamSize) return false;
        const int section = *reinterpret_cast<std::int32_t *>(g_ram + sp + 16);
        const int hit = hot_checkHit_3E5FD8(GP<Runway>::from(a0), GP<Hit>::from(a1), GP<Vec3>::from(a2), GP<Vec3>::from(a3), section);
        c.r[2].sd[0] = hit;
        c.budget -= 80;  // rough: the guest spends ~60 instructions per triangle tested (measure with the shadow budget line)
        return true;
    }
    if (a0 >= kRamSize) return false;
    c.r[2].sd[0] = static_cast<std::int32_t>(hot_getSymbolName_327178(GP<Map>::from(a0), static_cast<int>(a1)).a);
    c.budget -= 200;
    return true;
}

}  // namespace ps2
