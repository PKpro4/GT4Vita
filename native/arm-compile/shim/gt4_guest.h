/* gt4_guest.h -- typed guest pointer for "biased pointer" native code (C++11, 32-bit ARM or -m32 x86).
 *
 * Scheme: a guest (PS2) address `a` lives at host address  gt4_guest_base + a  (g_ram + a).
 * GP<T> is exactly 4 bytes (the guest address), trivially copyable, so struct layouts and the
 * ARM calling convention (r0..r3, return in r0) are identical to a plain 32-bit pointer / u32.
 * Dereference adds the base; everything else (arithmetic, compare, casts) works on the guest
 * address, so guest-visible values (stored pointers, (u32)p, p < q, p - q) equal the PS2 values.
 *
 * Base modes (pick with -D before including; default EXTERN):
 *   (default)                 extern char *gt4_guest_base;          reloaded after calls/char stores
 *   -DGT4_GUEST_BASE_CONST    extern char *const gt4_guest_base;    GCC may keep it in a register for the
 *                             whole function. Define it once as a NON-const object in the runtime:
 *                               char *gt4_guest_base_storage __asm__("gt4_guest_base");  (set at startup)
 *   -DGT4_GUEST_BASE_FIXED=0x40000000   compile-time constant (g_ram mmap'ed at a fixed address).
 * Host-only escape hatches: p.host() (T*), gt4_addr(lvalue) (GP of any host object: host - base).
 */
#ifndef GT4_GUEST_H
#define GT4_GUEST_H
typedef unsigned int gt4_u32;
#if defined(GT4_GUEST_BASE_FIXED)
#  define GT4_BASE ((char *)(unsigned long)(GT4_GUEST_BASE_FIXED))
#elif defined(GT4_GUEST_BASE_CONST)
extern "C" char *const gt4_guest_base;
#  define GT4_BASE (gt4_guest_base)
#else
extern "C" char *gt4_guest_base;
#  define GT4_BASE (gt4_guest_base)
#endif

struct gt4_nulltag;                                   /* literal 0 converts to this, nothing else does */
template <class T> struct gt4_sz { enum { v = sizeof(T) }; };
template <> struct gt4_sz<void> { enum { v = 1 }; };
template <> struct gt4_sz<const void> { enum { v = 1 }; };
template <> struct gt4_sz<volatile void> { enum { v = 1 }; };
template <class T> struct gt4_is_int { enum { v = 0 }; };
#define GT4_INT(T) template <> struct gt4_is_int<T> { enum { v = 1 }; };
GT4_INT(char) GT4_INT(signed char) GT4_INT(unsigned char) GT4_INT(short) GT4_INT(unsigned short)
GT4_INT(int) GT4_INT(unsigned) GT4_INT(long) GT4_INT(unsigned long) GT4_INT(long long) GT4_INT(unsigned long long)
GT4_INT(bool)
template <bool B, class T = void> struct gt4_enable_if {};
template <class T> struct gt4_enable_if<true, T> { typedef T type; };
template <class T> struct gt4_ref { typedef T &type; };
template <> struct gt4_ref<void> {};
template <> struct gt4_ref<const void> {};
template <> struct gt4_ref<volatile void> {};
template <class T> struct gt4_rm_const { typedef T type; };
template <class T> struct gt4_rm_const<const T> { typedef T type; };

template <class U> char gt4_ptr_conv_test(U *);
template <class U> long gt4_ptr_conv_test(...);
template <class T> struct GP {
    gt4_u32 a;                                          /* the guest address: the ONLY member */
    GP() {}                                             /* uninitialised, like a raw pointer */
    GP(gt4_nulltag *z) : a((gt4_u32)(unsigned long)z) {}  /* implicit from literal 0 / NULL */
    /* explicit from any integer (the biased value of an int cast to a pointer) */
    template <class I> explicit GP(I v, typename gt4_enable_if<gt4_is_int<I>::v>::type * = 0) : a((gt4_u32)v) {}
    /* explicit from any other guest pointer ((T*)p casts); implicit only to void / const T below */
    template <class U> explicit GP(GP<U> p) : a(p.a) {}
    static GP from(gt4_u32 addr) { GP r; r.a = addr; return r; }
    gt4_u32 addr() const { return a; }
    T *host() const { return (T *)(GT4_BASE + a); }      /* host pointer (null stays null+base: test a first) */
    template <class X = T> typename gt4_ref<X>::type operator*() const { return *(X *)host(); }
    T *operator->() const { return host(); }
    template <class I, class X = T> typename gt4_ref<X>::type operator[](I i) const { return ((X *)host())[i]; }
    explicit operator bool() const { return a != 0; }
    bool operator!() const { return a == 0; }
    GP operator+(int n) const { return from(a + n * (int)gt4_sz<T>::v); }
    GP operator+(unsigned n) const { return from(a + n * (unsigned)gt4_sz<T>::v); }
    GP operator-(int n) const { return from(a - n * (int)gt4_sz<T>::v); }
    GP operator-(unsigned n) const { return from(a - n * (unsigned)gt4_sz<T>::v); }
    int operator-(GP o) const { return (int)(a - o.a) / (int)gt4_sz<T>::v; }
    GP &operator+=(int n) { a += n * (int)gt4_sz<T>::v; return *this; }
    GP &operator-=(int n) { a -= n * (int)gt4_sz<T>::v; return *this; }
    GP &operator++() { a += gt4_sz<T>::v; return *this; }
    GP &operator--() { a -= gt4_sz<T>::v; return *this; }
    GP operator++(int) { GP r = *this; a += gt4_sz<T>::v; return r; }
    GP operator--(int) { GP r = *this; a -= gt4_sz<T>::v; return r; }
    bool operator==(GP o) const { return a == o.a; }
    bool operator!=(GP o) const { return a != o.a; }
    bool operator<(GP o) const { return a < o.a; }
    bool operator>(GP o) const { return a > o.a; }
    bool operator<=(GP o) const { return a <= o.a; }
    bool operator>=(GP o) const { return a >= o.a; }
    /* implicit conversions that C++ pointers also have: T* -> const T*, T* -> void* */
    template <class U> operator GP<U>() const {
        static_assert(sizeof(gt4_ptr_conv_test<U>((T *)0)) == 1, "GP<T> -> GP<U>: no implicit pointer conversion (use a cast)");
        return GP<U>::from(a);       /* NOTE: derived->base with a non-zero offset is NOT adjusted */
    }
};
template <class T> inline GP<T> operator+(int n, GP<T> p) { return p + n; }
/* address of any HOST object (guest memory, native stack, native globals): host - base, modulo 2^32.
 * On 32-bit hosts this round-trips: GT4_BASE + gt4_addr(x).a == &x.  Replaces unary & on lvalues. */
template <class T> inline GP<T> gt4_addr(T &r) { return GP<T>::from((gt4_u32)((char *)&reinterpret_cast<const volatile char &>(r) - GT4_BASE)); }
/* guest data objects at absolute addresses (the ld-script D_xxxx symbols): GT4_GDATA(T, 0x6187A8) */
#define GT4_GDATA(T, addr) (*GP<T>::from(addr))

/* libc on guest pointers (no un-biasing needed by the caller) */
#ifndef GT4_HOSTED_LIBC   /* define when the file is compiled into a hosted program that already includes <string.h> */
extern "C" void *memcpy(void *, const void *, unsigned long);
extern "C" void *memmove(void *, const void *, unsigned long);
extern "C" void *memset(void *, int, unsigned long);
extern "C" unsigned long strlen(const char *);
extern "C" int memcmp(const void *, const void *, unsigned long);
extern "C" int strcmp(const char *, const char *);
#endif
inline GP<void> gt4_memcpy(GP<void> d, GP<const void> s, unsigned n) { memcpy(d.host(), s.host(), n); return d; }
inline GP<void> gt4_memmove(GP<void> d, GP<const void> s, unsigned n) { memmove(d.host(), s.host(), n); return d; }
inline GP<void> gt4_memset(GP<void> d, int c, unsigned n) { memset(d.host(), c, n); return d; }
inline int gt4_memcmp(GP<const void> a, GP<const void> b, unsigned n) { return memcmp(a.host(), b.host(), n); }
inline unsigned gt4_strlen(GP<const char> s) { return (unsigned)strlen(s.host()); }
inline int gt4_strcmp(GP<const char> a, GP<const char> b) { return strcmp(a.host(), b.host()); }
/* the EE 'ei' (enable interrupts) in inline asm: nothing to do in a native */
static inline void gt4_ei() {}
#endif
