# Windows programs: winrun

The owner's list has "Windows programs" on it; `docs/COMPAT.md` left the question open. This page is the answer's first step. The rule is COMPAT.md's: original code, from
**Microsoft's published specifications and documentation** (the "PE Format" specification, the x64 calling convention, "x64 exception handling", the Win32 API reference pages
on Microsoft Learn) and from our own experiments with the LLVM tools and with the same test programs on the development PC's Windows 11. No Wine, no ReactOS, no other implementation's code, no file from a Windows installation (no DLL, no SDK
header: the programs' and the layer's declarations are our own). Every file names the specification it follows in its header comment.

## The design: a loader in user space

`winrun PROGRAM.EXE [arguments]` is an ordinary native program (`user/bin/winrun/`). It

1. **reads and checks** the file (`pe.c`): the DOS header and `e_lfanew`, the `PE\0\0` signature, the COFF header (machine 0x8664, an executable image, not a DLL), the PE32+
   optional header (magic 0x20B, alignments, `SizeOfImage`, `SizeOfHeaders`, the console subsystem, the data directories), every section header. It trusts nothing: every
   offset and size is checked against the file's length, `SizeOfImage` and the other headers (sections ascending, page-aligned, not overlapping each other or the headers,
   raw data inside the file and not over the headers, `SizeOfImage` exactly the end of the last section, the entry point inside an executable section, every data directory
   inside the sections). A file that is not exactly valid is refused with a one-line reason and **exit status 126**.
2. **maps** it (`load.c`): an anonymous mapping of `SizeOfImage` bytes at `ImageBase` (`mmap` with `MAP_FIXED`) when that address is safe (see "What the kernel allowed"),
   otherwise wherever the kernel puts it, then the headers and the sections are copied in; the part of a section beyond its raw data (`VirtualSize` greater than
   `SizeOfRawData`) stays zero. A moved image gets its **base relocations** (`IMAGE_REL_BASED_DIR64`, `ABSOLUTE` skipped; any other type is refused); the table is checked
   completely before the first fix-up is written. An image with no relocations that cannot sit at its base is refused.
3. **resolves the imports** (`imports.c`): the import directory, the lookup tables (names and ordinals, reserved bits checked, every string terminated inside the image),
   and the import address table, which gets the address of the built-in function, or (W4) of the export of **the program's own DLL** of that name, which is loaded then
   (`modules.c`, below). **A DLL that is neither built in nor next to the program is an error at load time** (126). **A function that is not there is an error only when it
   is called**: it gets a stub of its own, which prints `winrun: unimplemented KERNEL32.dll!Name` on standard error and ends the process with **status 127**. Programs import
   more than any one run uses; this keeps them going as far as the layer reaches.
4. **sets the protections** the sections ask for (`mprotect`: read, write, execute from the section characteristics; the headers read-only), after the import address
   table is written.
5. **builds the command line** the way a Windows program expects to parse it (arguments separated by a space; one with a space, a tab or a quote is quoted, backslashes
   doubled in front of a quote) and **calls the entry point** with the Windows x64 convention: the entry is an `ms_abi` function pointer, so the compiler converts the
   registers, the 32-byte shadow space and the stack alignment. `ExitProcess(code)` ends the native process with that code; a return from the entry ends it with the returned
   value. The shell's `$?` shows it.

The **Win32 layer** (`win32.c`, and since W4 `seh.c` and `modules.c`) is compiled into winrun: every function is `__attribute__((ms_abi))` and calls the native libc. The
built-in DLL table has two entries, `KERNEL32.dll` and (W4) `ntdll.dll` with the exception-handling calls (compared without case); a C runtime comes later.

## State (W0, W1, W2 and W3's threads)

Implemented, from the documented behaviour (return values and the last-error codes the documentation names on failure):

* **W0:** `ExitProcess`, `GetStdHandle` (-10, -11, -12 as handles 4, 8 and 12 of winrun's handle table), `WriteFile`, `WriteConsoleA` (a terminal only), `ReadFile`
  (end of file is TRUE with 0 bytes), `GetLastError`, `SetLastError`.
* **W1:** `GetCommandLineA`, `GetCommandLineW` (UTF-8 decoded to UTF-16), `GetModuleHandleA/W(NULL)` (the image base; a name is `ERROR_MOD_NOT_FOUND`), `GetProcessHeap`,
  `HeapAlloc` (with `HEAP_ZERO_MEMORY`), `HeapFree`, `HeapReAlloc` (with `HEAP_REALLOC_IN_PLACE_ONLY` and `HEAP_ZERO_MEMORY`), `HeapSize`, `VirtualAlloc` (reserve and commit
  together, the page protections mapped to `PROT_*`; a commit inside a region already handed out), `VirtualFree` (`MEM_RELEASE` with size 0, `MEM_DECOMMIT` zeroes),
  `GetEnvironmentVariableA` (the documented return values: length without the NUL, or the size needed, or 0 and `ERROR_ENVVAR_NOT_FOUND`), `lstrlenA`, `GetTickCount`,
  `GetTickCount64`, `QueryPerformanceCounter`/`QueryPerformanceFrequency` (10 MHz), `GetCurrentProcessId`, `Sleep`, `GetFileType`, `GetConsoleMode`/`SetConsoleMode`
  (a terminal answers; the mode is not acted on).
* **Files:** `CreateFileA` (the five creation dispositions, `ERROR_ALREADY_EXISTS` for `CREATE_ALWAYS`/`OPEN_ALWAYS` on an existing file), `CloseHandle`, `GetFileSize`,
  and `ReadFile`/`WriteFile` on those handles, over a 64-entry handle table on the native `open`/`read`/`write` (the `files` test program).
* **W2:** `TlsAlloc`, `TlsFree`, `TlsGetValue` (clears the last error on success, as documented), `TlsSetValue` (the 64 slots are the TEB's `TlsSlots`),
  `GetCurrentThreadId`, `GetCurrentProcess`/`GetCurrentThread` (the pseudo-handles -1 and -2), `IsDebuggerPresent`, `InitializeCriticalSection(AndSpinCount)`,
  `EnterCriticalSection`, `TryEnterCriticalSection`, `LeaveCriticalSection`, `DeleteCriticalSection` (one thread: counting in `LockCount`, `RecursionCount`,
  `OwningThread`), `GetModuleFileNameA` (the path as given to winrun), `GetSystemTimeAsFileTime`, `SetConsoleCtrlHandler` (accepted, not acted on),
  `GetConsoleCP`/`GetConsoleOutputCP` (65001), `SetConsoleOutputCP` (65001 only), `FlushFileBuffers`; `SetFilePointer`, `SetFilePointerEx` (`ERROR_NEGATIVE_SEEK` before the start), `GetFileAttributesA` (directory, or archive as Windows reports a new file; read-only without a write bit), `DeleteFileA`, `CreateDirectoryA` (`ERROR_ALREADY_EXISTS`), `RemoveDirectoryA`, `GetCurrentDirectoryA`, `MultiByteToWideChar`/`WideCharToMultiByte` (CP_UTF8, and CP_ACP as UTF-8; surrogate pairs; `ERROR_INSUFFICIENT_BUFFER`).

* **W3 (2026-11-29), threads and synchronization:** `CreateThread` (stack size, `CREATE_SUSPENDED`, the thread id), `ExitThread`, `ResumeThread`,
  `GetExitCodeThread` (`STILL_ACTIVE` 259 while it runs), `GetThreadId`, `TerminateThread` (refused: `ERROR_NOT_SUPPORTED`), `SwitchToThread`, `DuplicateHandle`
  (within the process; `GetCurrentThread()` becomes a real handle; `DUPLICATE_CLOSE_SOURCE`), `CreateEventA/W`, `SetEvent`, `ResetEvent`, `CreateMutexA/W`, `ReleaseMutex`
  (recursive; not the owner: `ERROR_NOT_OWNER`), `CreateSemaphoreA/W` (bad counts: `ERROR_INVALID_PARAMETER`), `ReleaseSemaphore` (over the maximum:
  `ERROR_TOO_MANY_POSTS`), `WaitForSingleObject(Ex)`, `WaitForMultipleObjects(Ex)` (any and all, timeouts, `INFINITE`, `WAIT_TIMEOUT`, `WAIT_FAILED` with
  `ERROR_INVALID_HANDLE` / `ERROR_INVALID_PARAMETER`), blocking recursive critical sections (`InitializeCriticalSection(Ex/AndSpinCount)`, `Enter`, `TryEnter`,
  `Leave`, `Delete`), SRW locks (`InitializeSRWLock`, `Acquire`/`Release`/`TryAcquire` `Exclusive`/`Shared`), condition variables (`InitializeConditionVariable`,
  `WakeConditionVariable`, `WakeAllConditionVariable`, `SleepConditionVariableCS`/`SRW`, the timeout is `ERROR_TIMEOUT`), `InitOnceInitialize`, `InitOnceExecuteOnce`,
  out-of-line `InterlockedIncrement/Decrement/Exchange/ExchangeAdd/CompareExchange`. `CloseHandle` works on every kind of handle.
* **W3, files and the process:** `HeapCreate`/`HeapDestroy` (private heaps: `HeapAlloc`, `HeapFree`, `HeapReAlloc`, `HeapSize` take them; destroy frees every block),
  `CreateFileW`, `GetFileAttributesW`, `DeleteFileW`, `CreateDirectoryW`, `RemoveDirectoryW`, `GetCurrentDirectoryW`, `GetFullPathNameA/W`, `GetTempPathA/W`,
  `FindFirstFileA/W`, `FindNextFileA/W` (`ERROR_NO_MORE_FILES` at the end), `FindClose`, `GetStartupInfoA/W`, `GetEnvironmentStringsW`/`FreeEnvironmentStringsW`,
  `WriteConsoleW` (a terminal only, UTF-16 to UTF-8), `GetSystemInfo`/`GetNativeSystemInfo`, `GlobalMemoryStatusEx`, `GetSystemTime`, `GetLocalTime`.

* **W4 (2026-11-29), static TLS, structured exception handling, the program's DLLs** (sections below): the `.tls` directory and its callbacks; `RaiseException`,
  `SetUnhandledExceptionFilter`, `AddVectoredExceptionHandler`, `RemoveVectoredExceptionHandler`, `SetErrorMode`, `GetErrorMode`, `RtlCaptureContext`,
  `RtlLookupFunctionEntry`, `RtlVirtualUnwind`, `RtlUnwindEx`, `RtlUnwind`, `RtlRestoreContext`, `RtlPcToFileHeader` in kernel32, and in the built-in `ntdll.dll` `__C_specific_handler`, the
  same `Rtl*` calls, `RtlRaiseException`, `RtlAddVectoredExceptionHandler`, `RtlRemoveVectoredExceptionHandler`; `LoadLibraryA/W`, `LoadLibraryExA/W` (flags 0,
  `LOAD_WITH_ALTERED_SEARCH_PATH` and the `LOAD_LIBRARY_SEARCH_*` flags, which all mean winrun's one search; any other flag is `ERROR_INVALID_PARAMETER`), `FreeLibrary`,
  `GetProcAddress` (by name, by ordinal, forwarders; `ERROR_PROC_NOT_FOUND` 127, `ERROR_INVALID_ORDINAL` 182), `GetModuleHandleA/W` by name (`.dll` added to a name without
  an extension; `ERROR_MOD_NOT_FOUND` 126; kernel32 and ntdll have handles too, which `GetProcAddress` takes), `GetModuleFileNameA/W` of every module,
  `DisableThreadLibraryCalls`.

Not there: `CommandLineToArgvW`, named objects (a name given to `CreateEvent`/`CreateMutex`/`CreateSemaphore` is ignored: every object is new), `OpenEvent` and the
other `Open*` calls, abandoned mutexes (`WAIT_ABANDONED`), `PulseEvent`, `SuspendThread`, thread priorities, alertable waits and APCs, overlapped I/O, `GetFileTime`,
`AddVectoredContinueHandler`, `UnhandledExceptionFilter`, `GetModuleHandleEx`, `LoadLibraryEx` as a data file or without resolving references, anything else.

## W4: static TLS (`modules.c`)

`pe_tls` (`pe.c`) reads and checks `IMAGE_TLS_DIRECTORY64` after the relocations (its addresses are VAs): the template, the index variable, the callback array (null
terminated, at most 256, each one inside an executable section), the zero fill (template and fill at most 256 MiB). Every module with a TLS directory gets the lowest free
**index** (written where `AddressOfIndex` points: the program gets 0, as on Windows), every thread an **array of 64 blocks** in its TEB's `ThreadLocalStoragePointer`
(`gs:[0x58]`), each block a copy of the template followed by zeros, aligned as the directory's characteristics say (at least 16). The main thread's array is made in
`winrun_process_start`, before any Windows code runs; `CreateThread` makes the new thread's under the handle-table lock, so that a DLL loaded at the same moment cannot miss
it; a DLL with TLS loaded while threads run gives every thread its block (and takes it back at `FreeLibrary`). An ending thread's blocks are freed.

**The callbacks** get `(module, reason, NULL)` like DllMain, and in the order Windows 11 uses (the `tls` and `dlltest` programs print it): `DLL_PROCESS_ATTACH` before the
entry point (after the DLLs' attach), `DLL_THREAD_ATTACH` in a new thread on its own Windows stack before its start routine (after the DLLs'), `DLL_THREAD_DETACH` when it
returns or calls `ExitThread` (after the DLLs', which go in reverse order), `DLL_PROCESS_DETACH` at `ExitProcess` or a return from the entry. The program's own callbacks
need a `_tls_used` symbol, which a C runtime provides: `tests/win/crt/tlssup.c` is ours (the directory, `_tls_index`, the `.tls`/`.tls$ZZZ` bounds, the `.CRT$XLA`/`.CRT$XLZ`
callback array), linked only into the programs that use TLS.

## W4: structured exception handling (`seh.c`, `unwind.c`)

**Where an exception comes from.** A hardware exception reaches winrun as a native signal (`SIGSEGV`, `SIGBUS`, `SIGILL`, `SIGFPE`, `SIGTRAP`) whose handler was installed
with **`SA_NATIVE_FAULTS`** (the kernel part, below). The handler (`winrun_seh_signal`, assembly) saves the FPU state with `fxsave`, and `seh_on_signal` builds the
`CONTEXT` from the kernel's saved TrapFrame (every register, RIP, the flags, the FXSAVE image) and the `EXCEPTION_RECORD` from the trap number, the error code and the
fault address: vector 14 is `STATUS_ACCESS_VIOLATION` (0xC0000005) with `ExceptionInformation` = (0 read, 1 write, 8 execute; the address), vectors 10-13 an access violation
with the address -1 or, for `hlt`, `cli`, `sti`, `in`, `out` and the system instructions, `STATUS_PRIVILEGED_INSTRUCTION`; vector 0 `STATUS_INTEGER_DIVIDE_BY_ZERO`, 6
`STATUS_ILLEGAL_INSTRUCTION`, 3 `STATUS_BREAKPOINT` (with RIP moved back onto the `int3`, in the record and in the context, as Windows 11 reports it), 1 single step, 17
misalignment, 16 and 19 floating point. It unblocks those signals first: a filter may fault in its turn, and an unwind leaves the handler without `sigreturn`.
`RaiseException` (flags: `EXCEPTION_NONCONTINUABLE`, and `0x80`, which Windows 11 adds to a software exception) and `RtlRaiseException` capture their caller's context the
way `RtlCaptureContext` does (RIP the return address, RSP after the return).

**The dispatch** (Microsoft's "x64 exception handling"): the vectored handlers first; then, from the exception's context outwards, every frame: `RtlLookupFunctionEntry`
finds its `RUNTIME_FUNCTION` in the image's `.pdata` (binary search; no entry is a leaf function: the return address is at RSP), `RtlVirtualUnwind` (`uw_unwind`) gives the
caller's context, the establisher frame and, when RIP is past the prologue and the unwind info has `UNW_FLAG_EHANDLER`, the language-specific handler, which is called with
the record, the establisher frame, the original context and a `DISPATCHER_CONTEXT`. "Continue execution" writes the (perhaps changed) context back: into the TrapFrame
and the FXSAVE image for a hardware exception (sigreturn loads it), with `winrun_restore_context` for a raised one. Nobody: the `SetUnhandledExceptionFilter` filter, which
may continue execution (-1); otherwise winrun prints `winrun: unhandled exception 0xC0000005 (access violation) at ...` on standard error and the process ends with the
exception code as its status (without `DLL_PROCESS_DETACH`, as on Windows). **A native parent sees only its low 8 bits** (0xC0000005 is `$?` 5, 0xE0000042 is 66). The walk
ends where RIP leaves the program's images (winrun's own frames have no unwind data), where RSP or the establisher frame leaves the thread's stack (the TEB's bounds), or
at damaged unwind data. A continued noncontinuable exception raises `STATUS_NONCONTINUABLE_EXCEPTION`.

**`__C_specific_handler`** (built into ntdll.dll; clang's `x86_64-pc-windows-msvc` code names it as the handler of every function with a `__try`): its data is the scope
table (a count, then BeginAddress, EndAddress, HandlerAddress, JumpTarget per scope, innermost first). Dispatching, every `__except` scope that holds the frame's RIP runs
its filter (HandlerAddress 1 is the constant `EXCEPTION_EXECUTE_HANDLER`), called with `EXCEPTION_POINTERS` and the establisher frame: -1 continues execution, 0 searches
on, 1 calls `RtlUnwindEx` to the frame with the `__except` block as the target and the exception code as the return value. Unwinding, every `__finally` scope (JumpTarget 0)
that holds RIP has its termination handler called (abnormal termination 1, the establisher frame), up to the target scope in the target frame.

**`RtlUnwindEx`** starts from the exception's context when it is called inside a dispatch (the dispatches in progress are a per-thread list in winrun's part of the TEB;
calling it inside a dispatch is equivalent to unwinding through the dispatcher's own frames, which Windows has unwind data for and winrun does not), otherwise from its
caller's context; it calls every frame's `UNW_FLAG_UHANDLER` handler with `EXCEPTION_UNWINDING` (and `EXCEPTION_TARGET_UNWIND` in the target frame), then loads the target
frame's context with RIP = the target and RAX = the return value (`winrun_restore_context`: `fxrstor`, the registers, then RIP, RAX, RDI and the flags from just below the
target RSP; Windows x64 has no red zone).

**The unwinder** (`unwind.c`, pure C, host-tested) handles **every unwind operation of versions 1 and 2**: `UWOP_PUSH_NONVOL`, `UWOP_ALLOC_LARGE` (both forms),
`UWOP_ALLOC_SMALL`, `UWOP_SET_FPREG`, `UWOP_SAVE_NONVOL`, `UWOP_SAVE_NONVOL_FAR`, `UWOP_SAVE_XMM128`, `UWOP_SAVE_XMM128_FAR`, `UWOP_PUSH_MACHFRAME` (with and without an
error code), and version 2's `UWOP_EPILOG` entries (skipped: they describe epilogues); version 1's obsolete codes 6 and 7 are refused. A prologue is undone only as far as
RIP got into it (the codes whose offset lies beyond it are left out), chained entries (`UNW_FLAG_CHAININFO`) are followed, and a function with a frame register unwinds from
`FrameRegister - 16 * FrameOffset` once the register is set (so a dynamic allocation in the body does not matter; that value is also the establisher frame, which clang's
filters and `__finally` funclets use to find their parent's frame). **The epilogue rule**: when the code at RIP is (the rest of) an epilogue in the specification's form
(`add rsp, constant` or `lea rsp, [frame register + constant]`, then 8-byte pops, then `ret`, `rep ret`, `jmp [rip+x]` or a direct jump out of the function), RIP is in an
epilogue: the rest of it is simulated instead of undoing the prologue, and no handler is offered the exception there. (A return address never lands inside a `__try`'s
epilogue: clang puts a `nop` after a call that ends a scope, for this rule.)

**The kernel part** (`kernel/sys/signal.c`, the one kernel change of W4): `SA_NATIVE_FAULTS` (0x4) is a native `sa_flags` bit. Without it a native program's fault takes the
default action, as before (no native program changes behaviour); with it the handler runs for the program's own faults too, as a Linux program's does, and gets
`rsi` = the saved TrapFrame of its signal frame (which `sigreturn` restores, and which the handler may change: the context an exception handler continues with) and `rdx`
= the fault address (CR2 of a page fault, the RIP of another fault, 0 for a signal that was sent). The trap number and the error code are the TrapFrame's own fields.

**A test program needs unwind tables**: `-ffreestanding` turns clang's off, and then only the functions with a `__try` get `.pdata`; every other frame looks like a leaf
to an unwinder, and Windows' own crashed on the `seh` program that way. `tools/make-winprogs.py` builds the C-runtime programs with `-fasynchronous-unwind-tables`.

## W4: the program's DLLs (`modules.c`)

Every image is a module (`WinModule`: name, path, base and size, the entry, the `.pdata` and export directories, TLS): the program first, then its DLLs. **A DLL that is
not built in** is looked for by its name **next to the program, then in the current directory** (a name with `/` or `\` is a path), the exact file name first, then one
that differs only in case (Windows compares names without case); `.dll` is added to a name without an extension. `pe_parse_dll` checks it like a program (the DLL bit set,
any subsystem, an entry of 0 allowed), it is mapped at its `ImageBase` when nothing is there (`load.c` now also checks the other images: `MAP_FIXED` would replace them) or
elsewhere and **relocated**, registered, its own imports are resolved (loading its DLLs: a DLL comes after the DLLs it imports, which is the initialization order), and
its sections get their protections. `pe_export` looks an export up by name (binary search over the sorted name table) or by ordinal (minus the ordinal base), and a
forwarder (`DLL.Name`, `DLL.#ordinal`) is followed, into the built-in DLLs too.

The DLLs the program imports are loaded before it starts and stay; `LoadLibrary` loads one (and what it imports) while it runs and counts it; `FreeLibrary` unloads it at
zero (`DLL_PROCESS_DETACH`, its TLS blocks go, its pages are unmapped; the DLLs it pulled in stay). **DllMain** is called with `DLL_PROCESS_ATTACH` (lpReserved not NULL
for a DLL the program was loaded with, NULL for `LoadLibrary`; a DLL's TLS callbacks just before its DllMain), `DLL_THREAD_ATTACH` and `DLL_THREAD_DETACH` for every thread
(unless `DisableThreadLibraryCalls`), `DLL_PROCESS_DETACH` at `FreeLibrary` (lpReserved NULL) or at the end of the process (not NULL). The order is Windows 11's, as
`dlltest` prints it: attach in initialization order and then the program's TLS callbacks, detach in the reverse order and then the program's. A DllMain that refuses
`DLL_PROCESS_ATTACH` gets `DLL_PROCESS_DETACH` and is unloaded, and `LoadLibrary` returns NULL with `ERROR_DLL_INIT_FAILED` (1114); at start the process ends with
`0xC0000142` (`$?` 0x42). The built-in DLLs have handles of their own (`GetModuleHandle("kernel32.dll")`, `LoadLibrary("ntdll")`), which `GetProcAddress` takes.

**The loader lock** (recursive, like Windows'): every load, unload and round of attach or detach calls holds it, so DllMain and the TLS callbacks never run for two
threads at once (and, as on Windows, a DllMain that waits for a thread it started waits for ever). The module list is read without it (an exception's frame walk,
`GetProcAddress`, `GetModuleHandle`): a module is appended complete, and an unloaded one stays in the list, marked dead, so a reader never follows a freed link.

## W3: threads, the handle table and the waits

**A TEB per thread.** `CreateThread` allocates a TEB (two pages plus one page of winrun's own bookkeeping behind it: the thread's object and the link in the list of
all TEBs) and a stack (`mmap`, the size asked for rounded up to 64 KiB, 1 MiB by default), fills StackBase/StackLimit, Self, the process id, the TLS pointer and the PEB
link, and starts a native thread (`pthread_create`, detached, with a small native stack of its own). The new thread writes its `gettid()` into ClientId, **sets its own
`gs` base to its TEB with `gap_set_gsbase`** (it inherited its creator's) before any Windows code runs, waits there while it is suspended, and then calls the start
routine on the Windows stack (`winrun_call_on_stack_arg`, the argument in `rcx`). The return value, or `ExitThread`'s code, becomes the exit code; the thread object is
signaled, the TEB leaves the list. **Everything per thread is found through `gs:[0x30]`** (the TEB's Self): the last error at `gs:[0x68]`, the 64 TLS slots
(`TlsAlloc` clears a new slot in every live thread), the thread id. Without `SYS_gsbase` `CreateThread` is refused (`ERROR_NOT_SUPPORTED`). The TEB and the stack of an
ended thread are not freed yet (the thread is still on that stack when it ends; a few pages per thread: a known leak).

**One handle table** (256 entries, handles 4, 8, 12, ...) of reference-counted objects: files, threads, events, mutexes, semaphores, and directory searches. A running
thread holds a reference to its own object, a wait holds one on each object it waits for, so closing a handle never frees an object still in use. **One lock and one
condition variable** (native pthread ones, on the futex) guard every waitable object: a change (`SetEvent`, `ReleaseMutex`, `ReleaseSemaphore`, a thread ending)
broadcasts, and each waiter rechecks its own objects. Simple and correct; with many threads waiting on different objects it wakes more of them than needed.
`WaitForMultipleObjects(all)` takes every object at the same moment, under that lock. SRW locks, condition variables and `INIT_ONCE` keep their state in their own
pointer-sized word (zero-initialized, as the documentation's `*_INIT` values are) under the same lock; the SRW lock is not fair (readers can keep a writer waiting).

**Critical sections** are real: the 40-byte `CRITICAL_SECTION` keeps a native recursive `pthread_mutex_t` (16 bytes, futex based) in its last 16 bytes (where Windows
has LockSemaphore and SpinCount); `RecursionCount` and `OwningThread` are kept up to date by the owner, `LockCount` is -1 when free (-2 while held: our choice).

**`ExitProcess`** from any thread ends the whole process (`_exit` is the native process exit, `exit_group`).


## W2: the GS base, the TEB and the PEB

**The kernel part** (2026-11-24, the only kernel change of the Windows work): `SYS_gsbase` (number 127, `shared/syscall.h`), in libc `gap_set_gsbase(base)` and
`gap_get_gsbase()`. It sets the calling thread's `gs:` base: `Task.gs_base`, written to `IA32_GS_BASE` with `wrmsr` (not `WRGSBASE`: `CR4.FSGSBASE` stays off, so it
works on the Kaby Lake Dell and under TCG alike) and loaded at every task switch next to the FS base (`kernel/sched/task.c`). The kernel itself never uses `gs` (no
`swapgs`, no per-CPU area behind it; `gdt.c` loads a zero-based selector at boot), so the user value can simply stay loaded while the kernel runs. The rules: **fork
inherits** the base, **a new thread inherits** its creator's (both through `ThreadInit`), **execve clears** it, a **signal handler** runs with the thread's base and leaves it
alone (signals do not touch it at all). A base at or above `0x800000000000` is `-EINVAL`. A Linux-personality clone does not inherit it (Linux programs use
`arch_prctl`, which still has no `ARCH_SET_GS`). Test: `user/test/gstest.c` (`windows_gs_base_per_thread`): two threads with different bases read `gs:[0]` 3000 times
each across yields and sleeps, a signal handler, a new thread, a forked child, an exec'd copy.

**The TEB and the PEB** live in winrun's own data (one thread: one TEB of two pages, one PEB page, the process parameters), and `gs` points at the TEB before the entry
call. The offsets are the x64 layout of the structures Microsoft documents in `winternl.h` (TEB: `NT_TIB` first, `ProcessEnvironmentBlock` after twelve pointers,
`TlsSlots`; PEB: `BeingDebugged`, `ProcessParameters`; `RTL_USER_PROCESS_PARAMETERS`: `ImagePathName`, `CommandLine`) and the ones a C runtime is known to read; the
`teb` test program checks every one of them **on this PC's real Windows 11 first** (all 15 checks pass there) and then under winrun:

| offset | field | winrun puts there |
|---|---|---|
| TEB `0x08` / `0x10` | StackBase / StackLimit | the top and the bottom of the program's own 1 MiB stack (winrun runs the entry on it) |
| TEB `0x30` | Self | the TEB's address (what `gs:[0x30]` reads) |
| TEB `0x40` / `0x48` | ClientId: process id / thread id | `getpid()` / `gettid()` |
| TEB `0x58` | ThreadLocalStoragePointer | W4: the thread's array of static TLS blocks, one per module with a `.tls` directory (64 entries) |
| TEB `0x60` | ProcessEnvironmentBlock | the PEB |
| TEB `0x68` | LastErrorValue | **the** last error: `GetLastError`/`SetLastError` use it, so an inlined `gs:[0x68]` read agrees |
| TEB `0x1480` | TlsSlots[64] | `TlsGetValue`/`TlsSetValue` |
| PEB `0x02` | BeingDebugged | 0 |
| PEB `0x10` | ImageBaseAddress | the image base |
| PEB `0x20` | ProcessParameters | `ImagePathName` at `+0x60`, `CommandLine` at `+0x70` (`UNICODE_STRING`: lengths in bytes, buffer at `+8`; the same buffer `GetCommandLineW` returns) |

Everything else is zero. Without `SYS_gsbase` (an older kernel) winrun still runs programs that do not use `gs`, and `-v` says the base was not set.

## The mini C runtime (`tests/win/crt`)

Our own, from the C standard and the Win32 documentation: `mainCRTStartup` (argv from `GetCommandLineA` with Microsoft's documented rules: `argv[0]` up to a space or
in quotes, then backslashes are literal except in front of a quote, `2n` backslashes and a quote are `n` and a delimiter, `2n+1` are `n` and a literal quote, `""` inside
quotes is a quote), `exit` and 32 `atexit` handlers (in reverse order), `abort` (status 3), `malloc`/`free`/`calloc`/`realloc` over `HeapAlloc`, `qsort`, `atoi`, the
string functions (`memcpy memmove memset memcmp strlen strcmp strncmp strchr strcpy strcat`), `vsnprintf`/`snprintf`/`printf`/`fprintf`/`puts`/`putchar`/`fputs`/`fflush`
(`%d %i %u %x %X %o %c %s %p %%`, `l ll z h hh`, width and `*`, precision, `- 0 + space #`; stdout buffered and flushed at a newline and at exit, stderr not),
`__chkstk` (the compiler calls it with the frame size in `rax` before a frame of 4 KiB or more; it touches every page from the top down and changes only `r10`, `r11`)
and `_fltused`. Programs: `fizzbuzz` (also printf's formats), `sort` (20000 numbers), `strings` (and the argv quoting, `atexit`), `deep` (5000-deep recursion and a
64 KiB frame through `__chkstk`, inside the TEB's stack bounds), `checksum FILE` (FNV-1a over `ReadFile`), `teb` (the table above), `fsops DIR` (directories, attributes, file positions, the UTF-8 conversions), and for W3 `threads` (4 threads x 100000 increments under a
critical section and under an SRW lock, a 1000-volley ping-pong over two events, a producer and a consumer over two semaphores, per-thread TLS, wait any/all with
timeouts, exit codes, a suspended thread that creates a thread, `DuplicateHandle`, a mutex's recursion and owner check, a condition variable and its timeout,
`InitOnceExecuteOnce`; `threads exit`: `ExitProcess(7)` from a thread while another sleeps) and `sysfiles DIR` (`CreateFileW`, `FindFirstFileA/W` over a directory it
makes, the wide delete and directory calls, a private heap, `GetFullPathNameA`, `GetTempPathA`, `GetStartupInfoA`, `GetEnvironmentStringsW`, `GetSystemInfo`,
`GlobalMemoryStatusEx`, the time). Their expected output was taken from
running the same `.exe` files on Windows 11 on this PC (a 20000-deep recursion overflowed Windows' 1 MiB stack there, so `deep` uses 5000, and winrun's stack is also 1 MiB).

**W4's programs** (tests `windows_tls_static`, `windows_seh_dispatch`, `windows_dll_loading`; every expected text is what the same files print on this PC's Windows 11,
and they are equal under winrun): `tls` (three
`__declspec(thread)` variables, a copy per thread from the template, `gs:[0x58][_tls_index]`, a TLS callback with its four reasons, only for the threads the program made:
Windows' own loader threads get the callbacks too); `seh` (an access violation reading 0 and writing a read-only page, a division by zero, `ud2`, `int3` continued past
by moving RIP, a filter that searches on, `__finally` blocks of two frames on the way, `RaiseException` with parameters, noncontinuable and continued, a filter that repairs
RCX and continues, vectored handlers that see first and that continue, an exception in a thread, xmm6 given back from a callee's save slot, a stack walk with
`RtlCaptureContext`/`RtlLookupFunctionEntry`/`RtlVirtualUnwind`; with an argument the unhandled cases: the unhandled-exception filter executing or continuing, no filter, an
unhandled `RaiseException`); `dlltest` with `helper.dll`, `dynamic.dll` and `fail.dll` (`tests/win/dllsrc`, freestanding, `DllMain` is the entry, all three linked at
0x180000000 so that winrun must move the ones loaded after `helper.dll`): load-time imports of functions and data, an export by ordinal only, TLS in DLLs, `LoadLibrary`
counted, `GetProcAddress` by name, ordinal and through an exported pointer, `FreeLibrary` twice, `LoadLibraryW`/`LoadLibraryExA`, a missing DLL and function (126, 127,
182), a refusing DllMain (1114), `GetModuleHandle` of DLLs and of kernel32, and the order of every DllMain and TLS callback call. The kernel logs every fault of a user
program on the console (`[Eiki] BOUNDARY VIOLATION ...`), also the ones a program handles: the test sets those lines aside.

## Building and running the examples

```
python tools/make-winprogs.py          # tests/win/src/*.c, tests/win/crtsrc/*.c, tests/win/dllsrc/*.c -> build/winprogs/*.exe, *.dll (never committed)
python tools/hosttest.py discover -s tests/host -p "test_winrun.py" -v
python tools/qemu-slot.py -- python tests/run_all.py windows
```

The host test (W4) also compares the TLS directory (after a move), every `RUNTIME_FUNCTION` and `UNWIND_INFO` (with every unwind code and its operand) and every export
by name and by ordinal with `llvm-readobj --coff-tls-directory`, `--unwind` and `--coff-exports`, fuzzes the programs with TLS, unwind data and exports, and runs
`uw_unwind` on a function written down from the specification's tables (`petool --unwind-selftest`: from its body after a dynamic allocation, from two points of its
prologue, through a chained entry, from seven points of three epilogues (`add rsp`, `lea rsp`, a tail jump) and a jump inside the function that is not one, damaged
unwind info refused).

The test programs are freestanding C (`tests/win/src/win.h` declares the calls; no C runtime): `clang --target=x86_64-pc-windows-msvc -ffreestanding -nostdinc
-fno-builtin -fno-stack-protector -mno-stack-arg-probe -O1 -c`, then `lld-link /nodefaultlib /entry:start /subsystem:console /base:... /fixed:no` against import libraries
that `llvm-dlltool -m i386:x86-64` makes from `tests/win/kernel32.def` and `user32.def`. In the guest: copy an `.exe` in (the test downloads them with `fetch` from the host)
and run `winrun hello.exe`; `winrun -v` prints where each section went, whether the image was moved, and how every import was resolved.

| program | shows |
|---|---|
| `hello` | `WriteFile` to standard output, `ExitProcess(0)` |
| `exitcode` | `ExitProcess(42)` is `$?` 42 |
| `args` | the command line as Windows builds it, the wide copy, `GetModuleHandleA(NULL)`, an environment variable, error 203, a return from the entry (3) |
| `heap` | 4096 heap operations with patterns, `HeapSize`, `HeapReAlloc`, a 1 MiB `VirtualAlloc`, the clocks |
| `unused_import` / `called_import` | an import winrun lacks: harmless until called, then the message and 127 |
| `reloc` / `reloc_low` | absolute addresses in data; the second is linked at 0x400000, where winrun itself lives, so it is moved and relocated |
| `otherdll` | an import from `USER32.dll`: refused at load time, 126 |
| `files` | `CreateFileA` and its dispositions and last errors, `WriteFile`, `GetFileSize`, `ReadFile` to the end, `CloseHandle` twice, a missing file |

The host test builds the parser with the address and undefined-behaviour sanitizers, compares its view of every test program with `llvm-readobj` (headers, sections,
imports, relocations), runs 9000 damaged copies (truncated, bits flipped, fields overwritten; fixed seeds) without a crash, and refuses fourteen hand-made damaged files
each with its own reason.

## What the kernel allowed

* **Fixed placement at 0x140000000 works** with the native `mmap(MAP_FIXED)`; the kernel's user range goes to `0x800000000000`. But `MAP_FIXED` *replaces* whatever is
  mapped there (`do_mmap` unmaps first), so winrun asks for a fixed address only where nothing of its own can be: above its own program and the 1 GiB its `brk` heap may
  grow into (plus 64 MiB), and below the kernel's mmap area (`USER_MMAP_BASE`, `0x100000000000`). Any other base is relocated. A `MAP_FIXED_NOREPLACE` (fail instead of
  replace) in the kernel would make this exact instead of conservative.
* **`mprotect`** on the image works; the sections get their own protections. (If it ever failed, winrun says so with `-v` and the section stays read-write.)

## Out of scope (for now)

Graphics (`user32`, `gdi32`), COM, the registry, 32-bit images (compatibility mode; shared with the Linux L5 plan), services.

What W4 left out: a **stack overflow** (`STATUS_STACK_OVERFLOW`: the kernel cannot write a signal frame below an exhausted stack and ends the process; it needs an
alternate signal stack for native programs), **collided unwinds** (an exception that leaves a `__finally` while an unwind runs it), **an exception that leaves a
filter** (Windows 11 walks on through its dispatcher's frames into the frames of the first exception and offers it to the same filter again: a probe program on this
PC whose filter raises recursed until the stack overflowed; winrun's walk ends at its own dispatcher's frames, so such an exception is unhandled at once: both end
the process), `STATUS_UNWIND_CONSOLIDATE` and `STATUS_LONGJUMP` in `RtlUnwindEx` (what C++ catch blocks and the C runtime's `longjmp` ask of it), exceptions in
winrun's own code (a bad pointer handed to a Win32 call faults in native code without unwind data, and the process ends as unhandled), C++ exceptions
(`__CxxFrameHandler3`/`4` and `_CxxThrowException` belong to a C runtime), `RtlAddFunctionTable` (code made at run time), a DLL unloading the DLLs it pulled in,
`GetModuleHandleEx`, delay-loaded imports.

## Next steps

* named objects and `Open*`, abandoned mutexes, freeing an ended thread's TEB and stack (from the thread that waits for it, or a reaper), a wait that wakes only the
  threads concerned.
* **Then:** a first real program built by someone else (a static MSVC C runtime brings its own `__C_specific_handler`, `__CxxFrameHandler`, TLS support and `atexit`:
  W4 gives it what it calls underneath), the stack-overflow exception (an alternate signal stack for native programs), the kernel's fault log quiet for a program that
  handles its faults.

## Starting a Windows program by its name (W3's first step, done)

`execve` of a file whose first two bytes are `MZ` (and that is at least 64 bytes long) is handled like a script that begins with `#!/bin/winrun`
(`kernel/sys/exec.c`, the interpreter rule): the kernel runs `/bin/winrun PATH args...`, so `chmod +x hello.exe; ./hello.exe` works from the shell, `$?` is the program's
status, and `argv[0]` of the Windows program is the path as typed. The file needs the execute bit like any program. The `#!` depth limit counts it too.
