/* What a C++ program built for x86_64-pc-windows-msvc needs from the C++ runtime, declared by us (docs/WINDOWS.md, "C++ exceptions and RTTI"): no
 * Microsoft header was used. The layouts follow from the MSVC C++ ABI as the compiler emits it: a type_info object is the RTTI type descriptor (a
 * pointer the compiler fills with type_info's vftable, a spare pointer, then the decorated name), std::exception is a vftable pointer followed by the
 * message and a flag saying whether the exception owns it. The functions are vcruntime140.dll's and ucrtbase.dll's exports of those names, imported
 * through tests/win/vcruntime140.def and tests/win/ucrtbase.def; under winrun they are the built-in ones (user/bin/winrun/cxx.c, rtti.c).
 *
 * The test programs use no standard library: the mini C runtime (tests/win/crt) prints, cxxsup.cpp gives operator new and delete. */
#ifndef TEST_CXX_H
#define TEST_CXX_H
extern "C" {
#include "crt.h"
}
#undef NULL
#define NULL nullptr

#define IMPORT extern "C" __declspec(dllimport)
typedef unsigned int DWORD;
typedef int BOOL;
typedef void *HANDLE;
IMPORT void ExitProcess(DWORD code);
IMPORT DWORD SetErrorMode(DWORD mode);
IMPORT HANDLE CreateThread(void *attr, size_t stack, DWORD (*fn)(void *), void *arg, DWORD flags, DWORD *tid);
IMPORT DWORD WaitForSingleObject(HANDLE h, DWORD ms);
IMPORT BOOL CloseHandle(HANDLE h);
IMPORT BOOL GetExitCodeThread(HANDLE h, DWORD *code);

/* the type descriptor's data part: the undecorated name (filled in by the runtime on the first name() call) and the decorated one */
struct __std_type_info_data {
    const char *_UndecoratedName;
    const char _DecoratedName[1];
};
struct __type_info_node {                       /* where the runtime keeps the names it made, freed at exit by __std_type_info_destroy_list */
    void *head, *spare;
};
extern __type_info_node __type_info_root_node;
IMPORT const char *__std_type_info_name(__std_type_info_data *data, __type_info_node *root);
IMPORT int __std_type_info_compare(const __std_type_info_data *a, const __std_type_info_data *b);
IMPORT size_t __std_type_info_hash(const __std_type_info_data *data);

/* type_info is in the global namespace in the MSVC ABI (std::type_info names it). Its first pointer is the vftable the compiler puts into every type
 * descriptor; nothing here calls through it, so the class is declared without virtual functions and the pointer is a plain member. */
class type_info {
public:
    type_info(const type_info &) = delete;
    type_info &operator=(const type_info &) = delete;
    const char *name() const { return __std_type_info_name(&data_, &__type_info_root_node); }
    const char *raw_name() const { return data_._DecoratedName; }
    bool operator==(const type_info &o) const { return __std_type_info_compare(&data_, &o.data_) == 0; }
    bool operator!=(const type_info &o) const { return __std_type_info_compare(&data_, &o.data_) != 0; }
    bool before(const type_info &o) const { return __std_type_info_compare(&data_, &o.data_) < 0; }
    size_t hash_code() const { return __std_type_info_hash(&data_); }
private:
    const void *vftable_;
    mutable __std_type_info_data data_;
};

struct __std_exception_data {
    const char *what;
    bool owned;                                 /* the runtime made a copy of the message and frees it with the object */
};
IMPORT void __std_exception_copy(const __std_exception_data *from, __std_exception_data *to);
IMPORT void __std_exception_destroy(__std_exception_data *data);

namespace std {
using ::type_info;
/* the layout the runtime's own exceptions (bad_cast, bad_typeid) have: a vftable (the deleting destructor, then what) and the data above */
class exception {
public:
    exception() : data_{ nullptr, false } {}
    explicit exception(const char *message) : data_{ nullptr, false } {
        __std_exception_data d = { message, true };
        __std_exception_copy(&d, &data_);
    }
    exception(const exception &other) : data_{ nullptr, false } { __std_exception_copy(&other.data_, &data_); }
    exception &operator=(const exception &other) {
        if (this != &other) {
            __std_exception_destroy(&data_);
            __std_exception_copy(&other.data_, &data_);
        }
        return *this;
    }
    virtual ~exception() { __std_exception_destroy(&data_); }
    virtual const char *what() const { return data_.what ? data_.what : "Unknown exception"; }
private:
    __std_exception_data data_;
};
class bad_cast : public exception {
public:
    bad_cast() : exception("bad cast") {}
};
class bad_typeid : public exception {
public:
    bad_typeid() : exception("bad typeid") {}
};
typedef void (*terminate_handler)();
}
/* ucrtbase.dll: the terminate handler (per thread, as Microsoft documents set_terminate) */
IMPORT std::terminate_handler set_terminate(std::terminate_handler handler);
IMPORT std::terminate_handler _get_terminate();
IMPORT __declspec(noreturn) void terminate();

#endif
