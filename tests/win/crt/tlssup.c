/* Static thread-local storage for the Windows test programs (docs/WINDOWS.md, W4): the TLS directory of the image, written from the PE/COFF
 * specification's "The .tls Section" (IMAGE_TLS_DIRECTORY64: the raw data's start and end VA, the address of the index, the address of the callbacks,
 * the size of the zero fill, the characteristics). lld-link points data directory 9 at the symbol _tls_used; clang's __declspec(thread) puts the
 * variables into .tls$ and reaches them through _tls_index, gs:[0x58] and the variable's offset from the start of the .tls section. The linker sorts
 * .tls before .tls$ and .tls$ZZZ, so the template runs from _tls_start to _tls_end. The callbacks are a null-terminated array of pointers between
 * .CRT$XLA and .CRT$XLZ (a program adds its own in .CRT$XLB ... .CRT$XLY). Linked only into the programs that use TLS. No CRT source was looked at. */
typedef unsigned long long ULONGLONG;
typedef void (*TlsCallback)(void *, unsigned, void *);

#pragma section(".tls", long, read, write)
#pragma section(".tls$ZZZ", long, read, write)
#pragma section(".CRT$XLA", long, read)
#pragma section(".CRT$XLZ", long, read)

__declspec(allocate(".tls")) char _tls_start = 0;
__declspec(allocate(".tls$ZZZ")) char _tls_end = 0;
__declspec(allocate(".CRT$XLA")) __attribute__((used)) const TlsCallback __xl_a = 0;
__declspec(allocate(".CRT$XLZ")) __attribute__((used)) const TlsCallback __xl_z = 0;
unsigned _tls_index = 0;

struct TlsDirectory {
    ULONGLONG start, end, index, callbacks;
    unsigned zero_fill, characteristics;
};
__attribute__((used)) const struct TlsDirectory _tls_used = {
    (ULONGLONG)&_tls_start, (ULONGLONG)&_tls_end, (ULONGLONG)&_tls_index, (ULONGLONG)(&__xl_a + 1), 0, 0,
};
