/* The built-in C++ runtime's shared declarations (docs/WINDOWS.md, "C++ exceptions and RTTI"): the x64 MSVC ABI's throw information, catchable types
 * and type descriptors (RVAs from the image base the exception names), our own declarations from the public descriptions of that data. */
#ifndef WINRUN_CXX_H
#define WINRUN_CXX_H
#include <stdint.h>
#include "seh.h"

#define CXX_EXCEPTION  0xE06D7363u              /* 'msc' | 0xE0000000 */
#define CXX_MAGIC      0x19930520ull            /* the first parameter of a C++ exception (and the oldest FuncInfo magic) */
#define CXX_MAGIC_PURE 0x01994000ull            /* the same for managed code */

typedef struct { uint32_t attributes; int32_t destructor, forward_compat, catchable; } ThrowInfo;
typedef struct { int32_t n; int32_t types[]; } CatchableArray;
typedef struct { uint32_t properties; int32_t type, mdisp, pdisp, vdisp, size, copy; } CatchableType;
typedef struct { const void *vftable; void *spare; char name[]; } TypeDescriptor;

int cxx_is_exception(const ExcRecord *r);
void cxx_terminate(void) __attribute__((noreturn));
/* a throw of the runtime itself (rtti.c's bad_cast and bad_typeid), its tables at tbase, from the context of the program's call */
__attribute__((noreturn)) void cxx_throw_builtin(void *obj, const ThrowInfo *ti, uint64_t tbase, WinContext *ctx);

#endif
