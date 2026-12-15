/* What the static part of a C++ runtime gives each program (docs/WINDOWS.md, "C++ exceptions and RTTI"), our own: the global operator new and delete
 * over the mini C runtime's heap, the list head the runtime keeps type_info names in, and the symbol of type_info's vftable that the compiler puts into
 * every type descriptor (??_7type_info@@6B@: nothing calls through it). */
#include "cxx.h"

void *operator new(size_t n) { return malloc(n); }
void *operator new[](size_t n) { return malloc(n); }
void operator delete(void *p) noexcept { free(p); }
void operator delete(void *p, size_t) noexcept { free(p); }
void operator delete[](void *p) noexcept { free(p); }
void operator delete[](void *p, size_t) noexcept { free(p); }

__type_info_node __type_info_root_node;

static void *type_info_destructor(void *self, unsigned) { return self; }
extern "C" const void *const type_info_vftable[1] __asm__("??_7type_info@@6B@");
extern "C" const void *const type_info_vftable[1] = { (const void *)&type_info_destructor };

/* For tools/fh4conv.py, which rewrites clang's version 3 tables into __CxxFrameHandler4's compressed form (clang emits only version 3): a reference that
 * makes lld-link put an import thunk for __CxxFrameHandler4 (vcruntime140_1.dll) into the program, and room in a section of its own for the new tables. */
extern "C" void __CxxFrameHandler4();
extern "C" void *const fh4_handler_ref = (void *)&__CxxFrameHandler4;
#pragma section(".fh4", read)
extern "C" __declspec(allocate(".fh4")) const unsigned char fh4_space[32768] = { 'F', 'H', '4' };
