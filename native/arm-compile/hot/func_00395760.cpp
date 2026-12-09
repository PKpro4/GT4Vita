#include "gt4_guest.h"
/* compiler: ee-gcc2.96-no-strict-aliasing */
struct Vec { float x,y,z; };
struct Point { Vec pos; char pad[0x24]; signed char flag; };
struct Owner { int a; GP<void> course; };
struct Search { char pad[0x2c]; short a,b; };
extern "C" void func_003956F8(GP<void> , GP<void> ) throw();
extern "C" GP<void> CourseData__getRunway(GP<void> );
extern "C" int GT4Course__RunwayData__search(GP<void> , GP<void> , GP<const Vec> );
extern "C" void func_00395760(GP<Owner> o, GP<Point> p) {
    Search s;
    Vec v;
    s.a = -1;
    s.b = -1;
    v.x = p->pos.x;
    v.z = p->pos.z;
    v.y = p->pos.y + 5.0f;
    if (GT4Course__RunwayData__search(CourseData__getRunway(o->course), gt4_addr(s), gt4_addr(v))) {
        p->flag = 0;
        func_003956F8(p, gt4_addr(s));
        return;
    }
    p->flag = 1;
}
