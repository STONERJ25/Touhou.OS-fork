/* RTTI as clang compiles it for x86_64-pc-windows-msvc, our own test (docs/WINDOWS.md, "C++ exceptions and RTTI"): type_info's name, raw_name,
 * comparison, before and hash_code (__std_type_info_*), typeid of a polymorphic object (__RTtypeid, reading the complete object locator before the
 * vftable) and of a null pointer (std::bad_typeid), dynamic_cast (__RTDynamicCast) down, up, across, to void* (__RTCastToVoid), through a virtual base,
 * to an ambiguous or a private base, and of a reference (std::bad_cast). tools/make-wincxx.py --record keeps what Windows 11 prints in
 * tests/win/cxxsrc/expected.json; winrun must print the same. */
#include "cxx.h"

struct A { virtual ~A() {} int a = 1; };
struct B : A { int b = 2; };
struct C : B { int c = 3; };
struct X { virtual ~X() {} int x = 4; };
struct M : B, X { int m = 5; };                 /* two bases: casts between them move the pointer */
struct V { virtual ~V() {} int v = 6; };
struct L : virtual V { int l = 7; };
struct R : virtual V { int r = 8; };
struct D : L, R { int d = 9; };                 /* a diamond over a virtual base */
struct E1 : A {};
struct E2 : A {};
struct Amb : E1, E2, X {};                      /* two A subobjects: A is ambiguous in Amb */
struct P { virtual ~P() {} };
struct Q : private P {
    P *as_p() { return this; }
};
class Klass { public: virtual ~Klass() {} };
union Onion { int i; float f; };
enum Color { Red, Green };
enum class Scoped : unsigned char { One };
namespace ns {
struct Inner { virtual ~Inner() {} };
namespace deeper { class Deepest {}; }
template <class T> struct Box { T t; };
template <class T, int N> struct Arr { T t[N]; };
}
template <class T> struct Pair { T first, second; };
struct Plain { int x; };
template <class A, class B, class C> struct Tri {};
template <int N> struct Num {};
namespace outer { namespace inner { template <class T> struct Deep {}; } }

#define NAME(...) printf("  %-28s %s\n", #__VA_ARGS__, typeid(__VA_ARGS__).name())

static void names() {
    printf("1 names:\n");
    NAME(int);
    NAME(unsigned int);
    NAME(char);
    NAME(signed char);
    NAME(unsigned char);
    NAME(short);
    NAME(unsigned short);
    NAME(long);
    NAME(unsigned long);
    NAME(long long);
    NAME(unsigned long long);
    NAME(float);
    NAME(double);
    NAME(long double);
    NAME(bool);
    NAME(wchar_t);
    NAME(char16_t);
    NAME(char32_t);
    NAME(void);
    NAME(decltype(nullptr));
    NAME(A);
    NAME(Klass);
    NAME(Onion);
    NAME(Color);
    NAME(Scoped);
    NAME(ns::Inner);
    NAME(ns::deeper::Deepest);
    NAME(ns::Box<int>);
    NAME(Pair<ns::Inner>);
    NAME(ns::Box<ns::Box<char>>);
    NAME(ns::Arr<double, 3>);
    NAME(A *);
    NAME(const char *);
    NAME(char *const);
    NAME(const volatile int *);
    NAME(int **);
    NAME(A &);
    NAME(const A);
    NAME(int[3]);
    NAME(Pair<int *>);
    NAME(Tri<int, double, char>);
    NAME(Tri<Plain, Plain *, const Plain *>);       /* the second and third name Plain by a back-reference (?$Tri@UPlain@@PEAU1@PEBU1@@) */
    NAME(Tri<Plain, Plain, Plain>);
    NAME(Tri<int *, int *, int *>);
    NAME(outer::inner::Deep<outer::inner::Deep<int>>);
    NAME(ns::Box<ns::Inner *>);
    NAME(Pair<Pair<int>>);
    NAME(Pair<ns::Box<long long>>);
    NAME(Num<-5>);
    NAME(Num<0>);
    NAME(Num<16>);
    NAME(ns::Arr<char, 100000>);
    NAME(unsigned char *);
    NAME(Plain **);
    NAME(int[2][3]);
    printf("2 raw names:\n");
    printf("  %s %s %s %s\n", typeid(int).raw_name(), typeid(A).raw_name(), typeid(ns::Box<int>).raw_name(), typeid(const char *).raw_name());
}

static void compare() {
    printf("3 comparison:\n");
    C c;
    A *pa = &c;
    printf("  typeid(*pa) is %s\n", typeid(*pa).name());
    printf("  == C %d, == B %d, != A %d\n", typeid(*pa) == typeid(C), typeid(*pa) == typeid(B), typeid(*pa) != typeid(A));
    printf("  A before B %d, B before A %d, C before C %d\n", typeid(A).before(typeid(B)), typeid(B).before(typeid(A)), typeid(C).before(typeid(C)));
    printf("  hash int %016llx, A %016llx, equal for equal types %d\n", (unsigned long long)typeid(int).hash_code(), (unsigned long long)typeid(A).hash_code(),
           typeid(*pa).hash_code() == typeid(C).hash_code());
    M m;
    X *px = &m;
    printf("  typeid through the second base: %s\n", typeid(*px).name());
    D d;
    V *pv = &d;
    printf("  typeid through a virtual base: %s\n", typeid(*pv).name());
    printf("  the same name twice is the same pointer %d\n", typeid(A).name() == typeid(A).name());
    A *null = nullptr;
    try {
        printf("  %s\n", typeid(*null).name());
    } catch (std::bad_typeid &e) {
        printf("  typeid(*null) threw bad_typeid: %s\n", e.what());
    }
}

#define OFF(p, base) ((p) ? (int)((char *)(p) - (char *)(base)) : -1)

static void casts() {
    printf("4 dynamic_cast:\n");
    C c;
    B b;
    A *pa = &c;
    printf("  A* to C, down: %d\n", OFF(dynamic_cast<C *>(pa), &c));
    pa = &b;
    printf("  A* to B (a B) to C: %d\n", OFF(dynamic_cast<C *>(pa), &b));
    printf("  A* to B: %d\n", OFF(dynamic_cast<B *>(pa), &b));
    M m;
    B *pb = &m;
    X *px = dynamic_cast<X *>(pb);
    printf("  B* to X in an M, across: %d (static %d)\n", OFF(px, &m), OFF(static_cast<X *>(&m), &m));
    printf("  X* to M, down from the second base: %d\n", OFF(dynamic_cast<M *>(px), &m));
    printf("  X* to B, across back: %d\n", OFF(dynamic_cast<B *>(px), &m));
    printf("  X* to A: %d\n", OFF(dynamic_cast<A *>(px), &m));
    printf("  X* to void*: %d\n", OFF(dynamic_cast<void *>(px), &m));
    printf("  X* (an M) to C: %d\n", OFF(dynamic_cast<C *>(px), &m));
    D d;
    V *pv = &d;
    printf("  V* (virtual base) to D: %d\n", OFF(dynamic_cast<D *>(pv), &d));
    printf("  V* to R: %d (static %d)\n", OFF(dynamic_cast<R *>(pv), &d), OFF(static_cast<R *>(&d), &d));
    L *pl = &d;
    printf("  L* to R, across the diamond: %d\n", OFF(dynamic_cast<R *>(pl), &d));
    printf("  L* to void*: %d\n", OFF(dynamic_cast<void *>(pl), &d));
    Amb amb;
    X *ax = &amb;
    printf("  X* to A where A is ambiguous: %d\n", OFF(dynamic_cast<A *>(ax), &amb));
    printf("  X* to E2: %d (static %d)\n", OFF(dynamic_cast<E2 *>(ax), &amb), OFF(static_cast<E2 *>(&amb), &amb));
    A *viaE1 = static_cast<E1 *>(&amb);
    printf("  A* (via E1) to Amb: %d\n", OFF(dynamic_cast<Amb *>(viaE1), &amb));
    printf("  A* (via E1) to E2, across: %d\n", OFF(dynamic_cast<E2 *>(viaE1), &amb));
    printf("  A* (via E1) to X: %d\n", OFF(dynamic_cast<X *>(viaE1), &amb));
    Q q;
    printf("  P* (a private base) to Q: %d\n", OFF(dynamic_cast<Q *>(q.as_p()), &q));
    A *none = nullptr;
    printf("  a null A* to C: %d\n", OFF(dynamic_cast<C *>(none), &c));
    printf("  a null A* to void*: %d\n", OFF(dynamic_cast<void *>(none), &c));
    A &ra = b;
    try {
        C &rc = dynamic_cast<C &>(ra);
        printf("  not reached %d\n", rc.c);
    } catch (std::bad_cast &e) {
        printf("  A& (a B) to C& threw bad_cast: %s\n", e.what());
    }
    try {
        C &rc = dynamic_cast<C &>(ra);
        printf("  not reached %d\n", rc.c);
    } catch (std::exception &e) {
        printf("  caught as std::exception: %s, a %s\n", e.what(), typeid(e).name());
    }
    A &rc2 = c;
    printf("  A& (a C) to B&: %d\n", OFF(&dynamic_cast<B &>(rc2), &c));
}

int main() {
    names();
    compare();
    casts();
    printf("done\n");
    return 0;
}
