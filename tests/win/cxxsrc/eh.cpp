/* C++ exceptions as clang compiles them for x86_64-pc-windows-msvc (__CxxFrameHandler3, _CxxThrowException), our own test (docs/WINDOWS.md, "C++
 * exceptions and RTTI"). Every object says when it is made and destroyed, so the output shows the order Windows 11 runs things in: the catch object
 * against the destructors of the frames in between, the exception object after the catch, the temporaries and the by-value arguments, partly built
 * objects and arrays. tools/make-wincxx.py --record runs it on Windows 11 and keeps its output in tests/win/cxxsrc/expected.json; winrun must print the
 * same. With an argument it runs one of the cases that end the process: terminate from a destructor during unwinding, from a noexcept function, called
 * directly, a terminate handler that returns, an exception nobody catches, a rethrow with no exception. */
#include "cxx.h"

struct Tracer {
    const char *name;
    int id;
    Tracer(const char *n, int i) : name(n), id(i) { printf("  +%s%d\n", name, id); }
    Tracer(const Tracer &o) : name(o.name), id(o.id + 100) { printf("  +%s%d (copy of %d)\n", name, id, o.id); }
    ~Tracer() { printf("  -%s%d\n", name, id); }
};

struct Base {
    int b;
    Base(int v) : b(v) { printf("  +Base %d\n", b); }
    Base(const Base &o) : b(o.b) { printf("  +Base %d (copy)\n", b); }
    virtual ~Base() { printf("  -Base %d\n", b); }
    virtual const char *kind() const { return "Base"; }
};
struct Derived : Base {
    int d;
    Derived(int v) : Base(v), d(v * 10) { printf("  +Derived %d\n", d); }
    Derived(const Derived &o) : Base(o), d(o.d) { printf("  +Derived %d (copy)\n", d); }
    ~Derived() { printf("  -Derived %d\n", d); }
    const char *kind() const override { return "Derived"; }
};

struct Left { int l = 1; virtual ~Left() {} };
struct Right { int r = 2; virtual ~Right() {} };
struct Both : Left, Right { int both = 3; };

struct VBase { int v = 7; virtual ~VBase() {} };
struct VLeft : virtual VBase { int vl = 8; };
struct VRight : virtual VBase { int vr = 9; };
struct Diamond : VLeft, VRight { int dd = 10; };

struct MyError : std::exception {
    int code;
    MyError(const char *m, int c) : std::exception(m), code(c) { printf("  +MyError %d\n", code); }
    MyError(const MyError &o) : std::exception(o), code(o.code) { printf("  +MyError %d (copy)\n", code); }
    ~MyError() { printf("  -MyError %d\n", code); }
};

static void __declspec(noinline) thrower(int v) {
    Tracer t("local", v);
    throw Tracer("thrown", v);
}
static void __declspec(noinline) middle(int v) {
    Tracer m("middle", v);
    thrower(v);
    printf("  not reached\n");
}

static void t_int() {
    printf("1 an int:\n");
    try {
        throw 42;
    } catch (int v) {
        printf("  caught int %d\n", v);
    }
}

static void t_by_value() {
    printf("2 a class by value, through two frames:\n");
    try {
        middle(2);
    } catch (Tracer t) {
        printf("  caught %s%d\n", t.name, t.id);
    }
    printf("  after\n");
}

static void t_by_reference() {
    printf("3 by reference:\n");
    try {
        middle(3);
    } catch (Tracer &t) {
        printf("  caught %s%d\n", t.name, t.id);
        t.id = 33;
    }
    printf("  after\n");
}

static void t_base_reference() {
    printf("4 a derived class caught as its base, by reference:\n");
    try {
        throw Derived(4);
    } catch (int) {
        printf("  wrong: int\n");
    } catch (Base &b) {
        printf("  caught Base& to a %s, b %d\n", b.kind(), b.b);
    }
}

static void t_base_value() {
    printf("5 a derived class caught as its base, by value:\n");
    try {
        throw Derived(5);
    } catch (Base b) {
        printf("  caught Base by value: a %s, b %d\n", b.kind(), b.b);
    }
}

static void t_pointer() {
    printf("6 pointers:\n");
    try {
        throw new Derived(6);
    } catch (Base *p) {
        printf("  caught Base* to a %s\n", p->kind());
        delete p;
    }
    static Both both;
    try {
        throw &both;
    } catch (Right *r) {
        printf("  caught Right* from Both*: adjusted %d, r %d\n", (int)((char *)r - (char *)&both), r->r);
    }
    try {
        throw both;
    } catch (Right &r) {
        printf("  caught Right& from a Both: r %d\n", r.r);
    }
    try {
        throw &both;
    } catch (void *p) {
        printf("  caught void* from Both*: the same %d\n", p == (void *)&both);
    }
    try {
        throw "a string";
    } catch (char *) {
        printf("  wrong: char*\n");
    } catch (const char *s) {
        printf("  caught const char* [%s]\n", s);
    }
    Diamond dia;
    dia.v = 77;
    try {
        throw dia;
    } catch (VBase &vb) {
        printf("  caught VBase& from a Diamond (a virtual base): v %d\n", vb.v);
    }
}

static void t_ellipsis() {
    printf("7 catch (...):\n");
    try {
        middle(7);
    } catch (...) {
        printf("  caught something\n");
    }
    try {
        throw 7.5;
    } catch (int) {
        printf("  wrong: int\n");
    } catch (...) {
        printf("  caught a double with (...)\n");
    }
}

static void t_order() {
    printf("8 the first matching handler wins:\n");
    try {
        throw Derived(8);
    } catch (Derived &d) {
        printf("  caught Derived& %d\n", d.d);
    } catch (Base &) {
        printf("  wrong: Base&\n");
    }
}

static void t_nested() {
    printf("9 nested try blocks:\n");
    try {
        Tracer outer("outer", 9);
        try {
            Tracer inner("inner", 9);
            throw 9;
        } catch (const char *) {
            printf("  wrong: const char*\n");
        }
        printf("  not reached\n");
    } catch (int v) {
        printf("  outer caught %d\n", v);
    }
}

static void t_rethrow() {
    printf("10 rethrow:\n");
    try {
        try {
            middle(10);
        } catch (Tracer &t) {
            printf("  inner caught %s%d, rethrowing\n", t.name, t.id);
            t.id = 1010;
            throw;
        }
    } catch (Tracer &t) {
        printf("  outer caught %s%d\n", t.name, t.id);
    }
    printf("  after\n");
}

static void t_new_from_catch() {
    printf("11 a new exception from a catch block:\n");
    try {
        Tracer keep("kept", 11);
        try {
            throw Tracer("first", 11);
        } catch (Tracer &t) {
            printf("  caught %s%d, throwing another\n", t.name, t.id);
            throw Tracer("second", 11);
        }
    } catch (Tracer &t) {
        printf("  outer caught %s%d\n", t.name, t.id);
    }
}

static void t_try_in_catch() {
    printf("12 a try block inside a catch block:\n");
    try {
        throw Tracer("A", 12);
    } catch (Tracer &a) {
        try {
            Tracer x("x", 12);
            throw Tracer("B", 12);
        } catch (Tracer &b) {
            printf("  inner caught %s%d while %s%d is handled\n", b.name, b.id, a.name, a.id);
        }
        printf("  still handling %s%d\n", a.name, a.id);
    }
}

static void t_rethrow_inside() {
    printf("13 a rethrow caught inside the same catch block:\n");
    try {
        throw Tracer("R", 13);
    } catch (Tracer &a) {
        try {
            throw;
        } catch (Tracer &again) {
            printf("  caught the rethrow: the same object %d\n", &a == &again);
        }
        printf("  still handling %s%d\n", a.name, a.id);
    }
}

static int g_dtors;
struct Counter {
    ~Counter() { g_dtors++; }
};
static int __declspec(noinline) recurse(int n) {
    Counter c;
    if (n == 0) throw n;
    return recurse(n - 1) + 1;
}

static void t_deep() {
    printf("14 through 1000 frames:\n");
    g_dtors = 0;
    try {
        recurse(1000);
    } catch (int v) {
        printf("  caught %d, %d destructors ran\n", v, g_dtors);
    }
}

static void __declspec(noinline) by_value_arg(Tracer t, int fail) {
    printf("  in the callee with %s%d\n", t.name, t.id);
    if (fail) throw fail;
}
static void __declspec(noinline) by_ref_arg(const Tracer &t, int fail) {
    printf("  in the callee with %s%d\n", t.name, t.id);
    if (fail) throw fail;
}
static int __declspec(noinline) fails(int v) {
    if (v) throw v;
    return 0;
}

static void t_temporaries() {
    printf("15 temporaries and arguments:\n");
    try {
        by_value_arg(Tracer("byval", 15), 1);
    } catch (int) {
        printf("  caught\n");
    }
    try {
        by_ref_arg(Tracer("byref", 15), 2);
    } catch (int) {
        printf("  caught\n");
    }
    try {
        int n = Tracer("temp", 15).id + fails(3);
        printf("  not reached %d\n", n);
    } catch (int) {
        printf("  caught\n");
    }
}

static void t_std_exception() {
    printf("16 a class derived from std::exception:\n");
    try {
        throw MyError("the shrine is out of tea", 16);
    } catch (std::exception &e) {
        printf("  caught std::exception& [%s]\n", e.what());
    }
    try {
        throw MyError("again", 16);
    } catch (std::exception e) {
        printf("  caught std::exception by value [%s]\n", e.what());
    }
}

struct Boom {
    Boom() { printf("  Boom constructor throws\n"); throw 17; }
};
struct Holder {
    Tracer first;
    Boom boom;
    Tracer never;
    Holder() : first("member", 17), boom(), never("never", 17) {}
};
struct Boom2 {
    int x;
    Boom2() { throw 18; }
    static void *operator new(size_t n) { printf("  operator new\n"); return malloc(n); }
    static void operator delete(void *p) { printf("  operator delete\n"); free(p); }
};
struct Maybe {
    int i;
    Maybe(int v) : i(v) { if (v == 2) throw v; printf("  +Maybe%d\n", i); }
    ~Maybe() { printf("  -Maybe%d\n", i); }
};

static void t_construction() {
    printf("17 a constructor that throws:\n");
    try {
        Holder h;
        printf("  not reached\n");
    } catch (int v) {
        printf("  caught %d\n", v);
    }
    printf("18 new of a class whose constructor throws:\n");
    try {
        Boom2 *b = new Boom2;
        printf("  not reached %d\n", b->x);
    } catch (int v) {
        printf("  caught %d\n", v);
    }
    printf("19 an array whose third element throws:\n");
    try {
        Maybe arr[3] = { 0, 1, 2 };
        printf("  not reached %d\n", arr[0].i);
    } catch (int v) {
        printf("  caught %d\n", v);
    }
}

static DWORD thread_main(void *arg) {
    int n = (int)(size_t)arg, caught = 0;
    for (int i = 0; i < n; i++) {
        try {
            if (i % 2) throw Tracer("t", i);
            throw i;
        } catch (int) {
            caught++;
        } catch (Tracer &) {
            caught += 2;
        }
    }
    return caught;
}

static void t_thread() {
    printf("20 exceptions in another thread:\n");
    HANDLE h = CreateThread(nullptr, 0, thread_main, (void *)3, 0, nullptr);
    WaitForSingleObject(h, 0xFFFFFFFF);
    DWORD code = 0;
    GetExitCodeThread(h, &code);
    CloseHandle(h);
    printf("  the thread caught %u\n", code);
}

static void t_many() {
    printf("21 10000 throws:\n");
    int sum = 0;
    for (int i = 0; i < 10000; i++) {
        try {
            Counter c;
            throw i;
        } catch (int v) {
            sum += v & 1;
        }
    }
    printf("  odd ones %d\n", sum);
}

struct QuietThrower {
    ~QuietThrower() noexcept(false) {
        try {
            throw 22;
        } catch (int v) {
            printf("  a destructor caught its own %d during unwinding\n", v);
        }
    }
};
static void t_dtor_catches() {
    printf("22 an exception that stays inside a destructor during unwinding:\n");
    try {
        QuietThrower q;
        throw Tracer("outer", 22);
    } catch (Tracer &t) {
        printf("  caught %s%d\n", t.name, t.id);
    }
}

/* ------------------------------------------------------------------ the cases that end the process */

static void on_terminate() {
    printf("terminate handler called\n");
    exit(7);
}
static void returns_from_terminate() {
    printf("terminate handler returns\n");
    fflush(stdout);
}
struct LoudThrower {
    ~LoudThrower() noexcept(false) { printf("  destructor throws during unwinding\n"); throw 2; }
};
static void __declspec(noinline) promise() noexcept {
    printf("  a noexcept function calls one that throws\n");
    fails(3);
}

int main(int argc, char **argv) {
    SetErrorMode(0x0002 /* SEM_NOGPFAULTERRORBOX */);
    if (argc > 1) {
        printf("before: handler set %d\n", _get_terminate() == nullptr ? 0 : 1);
        std::terminate_handler old = set_terminate(on_terminate);
        printf("set_terminate gave %d, now %d\n", old == nullptr ? 0 : 1, _get_terminate() == on_terminate);
        if (!strcmp(argv[1], "dtor")) {
            try {
                LoudThrower l;
                throw Tracer("first", 1);
            } catch (...) {
                printf("  not reached\n");
            }
        } else if (!strcmp(argv[1], "noexcept")) {
            try {
                promise();
            } catch (...) {
                printf("  not reached\n");
            }
        } else if (!strcmp(argv[1], "direct")) {
            terminate();
        } else if (!strcmp(argv[1], "returns")) {
            set_terminate(returns_from_terminate);
            terminate();
        } else if (!strcmp(argv[1], "unhandled")) {
            Tracer t("unwound?", 1);
            throw 5;
        } else if (!strcmp(argv[1], "rethrow")) {
            throw;
        }
        printf("not reached\n");
        return 1;
    }
    t_int();
    t_by_value();
    t_by_reference();
    t_base_reference();
    t_base_value();
    t_pointer();
    t_ellipsis();
    t_order();
    t_nested();
    t_rethrow();
    t_new_from_catch();
    t_try_in_catch();
    t_rethrow_inside();
    t_deep();
    t_temporaries();
    t_std_exception();
    t_construction();
    t_thread();
    t_many();
    t_dtor_catches();
    printf("done\n");
    return 0;
}
