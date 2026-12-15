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
* **Phase 2 of [UNIFIED_ROOT.md](UNIFIED_ROOT.md) (2026-12-01), the Windows view** (next section): every file call takes Windows paths; `SetCurrentDirectoryA/W`,
  `GetWindowsDirectoryA/W`, `GetSystemDirectoryA/W`, `GetEnvironmentVariableW` (and both forms look names up without case), `MoveFileA/W` and `MoveFileExA/W`
  (`ERROR_ALREADY_EXISTS` unless `MOVEFILE_REPLACE_EXISTING`, never over a directory, another volume `ERROR_NOT_SAME_DEVICE`; a rename that changes only the case of a
  name goes through a temporary name in its directory, because the folded lookup would find the existing name for the target); `SHGetKnownFolderPath`,
  `SHGetFolderPathA/W` in a built-in `shell32.dll`, `CoTaskMemAlloc`/`CoTaskMemFree` in a built-in `ole32.dll`.

Not there: `CommandLineToArgvW`, named objects (a name given to `CreateEvent`/`CreateMutex`/`CreateSemaphore` is ignored: every object is new), `OpenEvent` and the
other `Open*` calls, abandoned mutexes (`WAIT_ABANDONED`), `PulseEvent`, `SuspendThread`, thread priorities, alertable waits and APCs, overlapped I/O, `GetFileTime`,
`AddVectoredContinueHandler`, `UnhandledExceptionFilter`, `GetModuleHandleEx`, `LoadLibraryEx` as a data file or without resolving references,
`MOVEFILE_COPY_ALLOWED` and `MOVEFILE_DELAY_UNTIL_REBOOT`, `GetFileAttributesEx`, `SetEnvironmentVariable`, anything else.

## Phase 2: the Windows view (`paths.c`, and a lookup in the kernel)

[UNIFIED_ROOT.md](UNIFIED_ROOT.md) puts every personality in one tree; this is how a Windows program sees it. **Drive C: is `/`**, with a table of
redirections at its top, and every other name is the native one with backslashes (`C:\tmp\win\x.exe` is `/tmp/win/x.exe`):

| Windows | native |
|---|---|
| `C:\Users` | `/HumanVillage` (so `C:\Users\reimu` is reimu's home, `~`) |
| `C:\Windows` | `/ScarletDevilMansion/windows` (`system32` in it, spelt as Windows 11 spells it; the kernel's layout makes both) |
| `C:\ProgramData` | `/ScarletDevilMansion/windows/ProgramData` (mode 1777: every user's programs keep state there) |
| `C:\Program Files`, `C:\Program Files (x86)` | `/opt/program-files`, `/opt/program-files-x86` (once they exist: `/opt` is a distribution's, and the kernel does not make it) |

* **Paths in.** Every file call (`CreateFile`, `GetFileAttributes`, `DeleteFile`, `CreateDirectory`, `RemoveDirectory`, `SetCurrentDirectory`, `FindFirstFile`,
  `LoadLibrary` of a path, a program named by a Windows path on winrun's command line) takes a Windows path: drive-absolute (`C:\x`; another drive is
  `ERROR_PATH_NOT_FOUND`), rooted (`\x`), drive-relative (`C:x`), relative, `/` or `\`, `\\?\` and `\\.\` prefixes; a native path is a rooted Windows path and
  names the same file (`/HumanVillage/reimu/x.txt` is `C:\HumanVillage\reimu\x.txt`). The redirections match without case. `ENOENT` is `ERROR_PATH_NOT_FOUND`
  when the directory part is missing and `ERROR_FILE_NOT_FOUND` when only the last name is, as Windows tells them apart.
* **`GetFullPathName`** follows Windows 11's rules, as `paths.exe` prints them there: the current directory and the drive applied, `.` and `..` folded (never past
  `C:\`), runs of separators folded, a component that ends in one period loses it, the last component loses its trailing periods and spaces unless the path ends
  with a separator, a drive letter keeps the case it was given, and a **bare reserved name is the device** (`nul` is `\\.\nul`, `COM1` is `\\.\COM1`, with no file
  part) while `NUL.txt` and `C:\dir\aux` are ordinary names on Windows 11.
* **The devices**: `NUL` opens `/dev/null`, `CON`, `CONIN$` and `CONOUT$` the terminal (`/dev/tty`, so that, as on Windows, the console is not standard output when
  that is redirected; a process without a terminal gets its standard handles), `PRN`, `AUX`, `COM1`-`9` and `LPT1`-`9` are `ERROR_FILE_NOT_FOUND` (what this PC's
  Windows 11 says for ports it does not have); `GetFileType` of `NUL` is a character device, `GetFileAttributes("nul")` is `FILE_ATTRIBUTE_ARCHIVE`.
* **Paths out.** `GetCurrentDirectory`, `GetFullPathName`, `GetModuleFileName` (made absolute when the module is loaded) and `GetTempPath` give Windows paths,
  with the redirections read backwards (the longest native prefix wins). The command line stays as the program was started (Windows does not rewrite it either).
* **Names Windows cannot write.** A name with a control character or one of `" * : < > ? \ |`, or with a trailing period or space (which a Linux or native program
  may well make) is shown with each such character moved to the private-use area, U+F000 plus the character (`a:b` is `a\uF03Ab`, UTF-8 `EF 80 BA` in the A
  calls, whose code page is UTF-8), the convention WSL and Cygwin use; a name with such characters is turned back on the way in, so the name `FindFirstFile`
  gave opens the file. Contents are never translated.
* **Hidden.** A name that begins with a dot gets `FILE_ATTRIBUTE_HIDDEN` (in `GetFileAttributes` and `FindFirstFile`); Windows itself does not do this, it is
  the one tree's rule for `~/.config` and its kind.
* **`C:\`** lists the root's own entries without `.` and `..` (a drive's root has none on Windows), then the redirections whose places exist.
* **The profile.** At start winrun sets, in its own environment, `USERPROFILE` (the Windows form of `$HOME`: `C:\Users\reimu`), `APPDATA`, `LOCALAPPDATA`,
  `TEMP` and `TMP` (`<profile>\AppData\Local\Temp`), `HOMEDRIVE`, `HOMEPATH`, `USERNAME`, `PROGRAMDATA`, `ALLUSERSPROFILE`, `PUBLIC`, `SystemDrive`,
  `SystemRoot`, `windir`, `ProgramFiles`, `ProgramFiles(x86)`, `ProgramW6432`, `CommonProgramFiles`, `OS`, `PATHEXT`, `COMPUTERNAME` (the host name in capitals),
  `PROCESSOR_ARCHITECTURE`, `NUMBER_OF_PROCESSORS`, and makes `AppData\Roaming` and `AppData\Local\Temp` in the home when it may write there. Variables are
  looked up without case (`temp` is `TEMP`), exact name first.
* **Known folders** (`SHGetKnownFolderPath`, `SHGetFolderPathA/W`, from the `KNOWNFOLDERID` and `CSIDL` values Microsoft Learn lists): Profile, RoamingAppData,
  LocalAppData, LocalAppDataLow, Desktop, Documents, Downloads, Pictures, Music, Videos (folders of the profile), ProgramData, Windows, System
  (`C:\Windows\system32`), ProgramFiles, ProgramFilesX86, UserProfiles, Public; `KF_FLAG_CREATE` and `CSIDL_FLAG_CREATE` make the folder. An unknown id is
  `0x80070002` and an unknown CSIDL `E_INVALIDARG`, as on Windows 11.
* **Case.** Windows programs expect `README.TXT` to open `readme.TXT`. winrun asks the kernel with **`SYS_namecase`** (88, `NAMECASE_FOLD`): every lookup of the
  process (`kernel/fs/vfs.c`, `dir_lookup`) tries the exact name first and, only when it is not there, the one name of the directory that equals it with the ASCII
  letters folded; **two such names and no exact one are `ENOTUNIQ`, an error and never a guess** (`ERROR_FILE_NOT_FOUND` to the program, what a case-sensitive
  directory gives a Win32 call on Windows); the parent lookup of unlink, rmdir, rename, link and mkdir gives the existing name that differs only in case, so
  `DeleteFile("README.txt")` removes `readme.TXT` and `CreateDirectory("Sub-Dir")` meets `sub-dir` (`ERROR_ALREADY_EXISTS`). The scan reads the directory, so it
  needs read permission there; native and Linux programs keep exact names (fork copies the setting, execve clears it). Only ASCII letters fold; FAT (the homes
  volume) compares without case by itself.

**Tests** (`python tools/qemu-slot.py --slots 3 -- python tests/run_all.py windows_view_`): `windows_view_paths` runs `paths.exe` from a directory called
`pathsrun`, its output in a file, as on Windows 11, and the text is the same: 25 `GetFullPathName` cases, the devices, the environment, 13 known folders and 8
CSIDLs, what `C:\` and `C:\Users` list, the current directory; and `moves.exe` (`MoveFile` and `MoveFileEx`: onto an existing file with and without replacing,
renames that change only the case of a file and of a directory, a source named in another case moved into a directory named in another case, a missing source and
a missing directory, the wide form), whose text is also Windows 11's. `windows_view_one_tree` is the plan's "done when" and what only TouhouOS has: `view.exe` writes
`C:\Users\NAME\x.txt` and the native `cat ~/x.txt` reads it; `CreateFile("README.TXT")` finds `readme.TXT` where it is the one candidate, fails (error 2) between
`readme.TXT` and `Readme.txt`, takes `README.TXT` where it is exact, and folds a directory name as well; attributes, delete and mkdir through another case; a native
`cat` of the same names stays exact; seven names native programs made (`a:b`, `q?`, `trail.`, `trail `, `x|y`, `.dot`, `plain.txt`) listed in the private-use form
(and `.dot` hidden) and opened by those names; `C:\Windows\system32` in any case, a file written to `C:\ProgramData` read by the native `cat`, a native path given to
`GetFullPathName`, the current directory in the profile, the program's own Windows path.

**Host tests** (`python tools/hosttest.py discover -s tests/host -p test_winrun.py -k WindowsView`): `tests/win/pathtool.c` drives `paths.c` under the address and
undefined-behaviour sanitizers: the 25 `GetFullPathName` cases against Windows 11's text without QEMU, both directions of the mapping, every byte value inside, at
the end of and alone in a name, 20000 random native paths that must come back from their Windows form, 20000 random inputs.

**Not done:** non-ASCII case folding (Windows folds all of Unicode), `GetFileAttributesEx`, short (8.3) names, other drives than C:, network paths, `PATH` and the
other native variables in Windows form, `C:\Program Files` before someone makes `/opt/program-files`, `CreateProcess`. **Two collisions the mapping cannot avoid:** a
native directory at the top whose name is a redirection's in any case (`/windows`, `/users`) cannot be reached from a Windows program (`C:\Windows` is the
redirection), and a native name that holds a real character of U+F000 to U+F07F (in the mapped set) comes back as the ASCII character it stands for, as with WSL.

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
may continue execution (-1); otherwise (windows-cxx: after an exit unwind of every frame, which runs the `__finally` blocks and C++ destructors, as Windows 11
does) winrun prints `winrun: unhandled exception 0xC0000005 (access violation) at ...` on standard error and the process ends with the exception code as its status (without `DLL_PROCESS_DETACH`, as on Windows). **A native parent sees only its low 8 bits** (0xC0000005 is `$?` 5, 0xE0000042 is 66). The walk
ends where RIP leaves the program's images (winrun's own frames have no unwind data), where RSP or the establisher frame leaves the thread's stack (the TEB's bounds), or
at damaged unwind data. A continued noncontinuable exception raises `STATUS_NONCONTINUABLE_EXCEPTION`.

**`__C_specific_handler`** (built into ntdll.dll; clang's `x86_64-pc-windows-msvc` code names it as the handler of every function with a `__try`): its data is the scope
table (a count, then BeginAddress, EndAddress, HandlerAddress, JumpTarget per scope, innermost first). Dispatching, every `__except` scope that holds the frame's RIP runs
its filter (HandlerAddress 1 is the constant `EXCEPTION_EXECUTE_HANDLER`), called with `EXCEPTION_POINTERS` and the establisher frame: -1 continues execution, 0 searches
on, 1 calls `RtlUnwindEx` to the frame with the `__except` block as the target and the exception code as the return value. Unwinding, every `__finally` scope (JumpTarget 0)
that holds RIP has its termination handler called (abnormal termination 1, the establisher frame), up to the target scope in the target frame.

**`RtlUnwindEx`** starts from its caller's context (the unwind that `__C_specific_handler` starts, from the exception's context of the dispatch that called it); it
calls every frame's `UNW_FLAG_UHANDLER` handler with `EXCEPTION_UNWINDING` (and `EXCEPTION_TARGET_UNWIND` in the target frame), then loads the target frame's context with
RIP = the target and RAX = the return value (`winrun_restore_context`: `fxrstor`, the registers, then RIP, RAX, RDI and the flags from just below the target RSP; Windows
x64 has no red zone). The record decides the end (windows-console, below): `STATUS_LONGJUMP` and `STATUS_UNWIND_CONSOLIDATE`.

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

## Programs built by someone else (windows-console, 2026-12-01)

The goal: real console programs already on the development PC, built by others with Microsoft's C runtime linked in, run under winrun and print what they print on
Windows 11. **Running, with the same output as on Windows 11:** LLVM's `lldb-argdumper`, `llvm-cxxfilt`, `llvm-strings`, `llvm-size`, `llvm-readobj`, `llvm-ar`,
`clang-format` and `llvm-objcopy` (which writes the same file, through a temporary file, a mapped view and a rename by handle) (MSVC's static C runtime, KERNEL32 +
ADVAPI32 + ntdll, 0.4 to 18 MB), the JPEG XR decoder `JxrDecApp` (KERNEL32 only; its usage text), and, on **the DLL C runtime**, Graphviz's `dot` and `neato` as
the MATLAB Runtime ships them (`mwdot`, `mwneato`: two layouts, floating point through ucrtbase) and HDF5's `h5repack`. Intel's `cpuinfo` from CST STUDIO SUITE runs as
well (it names QEMU's processor, so it has no oracle). `tests/case_windows.py` `windows_real_programs` runs each one natively here first (the oracle) and then in the
guest, with the same arguments and input files, and compares standard output and the exit status (and the MD5 of a written file).

**The DLL C runtime** comes from a redistributable copy on the PC (the MATLAB Runtime's `ucrtbase.dll`, `vcruntime140.dll` and the `api-ms-win-crt-*` forwarders),
copied next to the program: winrun loads them as the program's own DLLs and follows the forwarders. The forwarder DLLs all ask for 0x180000000 and have no relocation
directory; the PE/COFF specification lets an image without `IMAGE_FILE_RELOCS_STRIPPED` be loaded elsewhere then, and `pe.c` now does. ucrtbase imports kernel32
through the `api-ms-win-core-*` API sets, which resolve to winrun's kernel32. **The programs are the owner's files, like the Linux root: never committed**; the test
copies the ones it finds into `build/winprogs` and prints `SKIP` for the others.

**What a static C runtime asks of kernel32** (`crt.c`, new): fiber local storage (`FlsAlloc` with its callback at a thread's end and at `FlsFree`; `FlsSetValue` checks
only the index's range, as Windows 11 does); the code pages (`GetACP` and `GetOEMCP` are UTF-8, 65001, as winrun's A calls and its console are; `GetCPInfo`,
`IsValidCodePage`); the character types (`GetStringTypeW/A`: exact for ASCII and Latin-1), case mapping and sort keys (`LCMapStringW/Ex/A`), `CompareStringW/Ex/A`
(two levels: the characters without case first, then lower case before upper case; Windows' full linguistic order is not), the locale (one, en-US, LCID 0x409:
`GetLocaleInfoW/Ex/A` with Windows 11's values and `LOCALE_RETURN_NUMBER`, the default and name/LCID calls, `EnumSystemLocales`); `IsProcessorFeaturePresent` from
CPUID (`PF_FASTFAIL_AVAILABLE` is true: `int 0x29` ends the process with `STATUS_STACK_BUFFER_OVERRUN`, 0xC0000409, no handler asked, as for `__fastfail`); the SList
calls; `EncodePointer`/`DecodePointer` (a per-process cookie: the null pointer does not encode to null); `GetVersionEx` (6.2.9200, what an unmanifested program sees)
and ntdll's `RtlGetVersion` (10.0.26200; the LLVM tools call it through `GetProcAddress` without checking); `GetModuleHandleEx` (by name or address; the C runtime
asks for `mscoree.dll` at exit); `UnhandledExceptionFilter`, `TerminateProcess`; `FormatMessage` (a table of the common system messages); `SetEnvironmentVariable`,
`ExpandEnvironmentStrings` (names without case); `FILETIME` and `SYSTEMTIME`; `GetTempFileName`. In `win32.c`: `SetStdHandle`, `GetFileInformationByHandle`,
`GetFileAttributesEx`, `GetFinalPathNameByHandle`, `SetEndOfFile`, `GetFileSizeEx`, `SetFileTime`, `ReadConsoleW`, `GetConsoleScreenBufferInfo`, `VirtualProtect`,
`VirtualQuery`, file mappings (a view is a private copy read in at `MapViewOfFile`; a writable view goes back to the file at `FlushViewOfFile` and
`UnmapViewOfFile`), `SearchPath`, `SetFileInformationByHandle` (rename by handle, delete disposition, size, times), `SetFileAttributes`,
`FILE_FLAG_DELETE_ON_CLOSE`, and **`ReadFile`/`WriteFile` with an `OVERLAPPED` offset** on a synchronous handle (how the LLVM tools read their inputs).
advapi32 is built in for the LLVM tools: process tokens (`AdjustTokenPrivileges` grants nothing: `ERROR_NOT_ALL_ASSIGNED`), `CryptGenRandom` and `RtlGenRandom` (the
kernel's random numbers), and an empty registry (every key is `ERROR_FILE_NOT_FOUND`). DLL names of the API sets (`api-ms-win-core-*`) resolve to kernel32.

**`VirtualAlloc` keeps the 64 KiB allocation granularity** that `GetSystemInfo` reports: the LLVM tools carry their own allocator (rpmalloc), which finds the 64 KiB
span of a block by clearing the low 16 bits of its address; with page-aligned regions they crashed at once. winrun maps 60 KiB more and gives back what lies around
the aligned part.

**RtlUnwindEx, as C++ catch blocks and the C runtime's `longjmp` use it** (`seh.c`; every case below is what Windows 11 does in `tests/win/crtsrc/console.c`):
* `STATUS_LONGJUMP`: after the termination handlers ran, the nonvolatile registers, RSP, RIP, MXCSR, the x87 control word and xmm6-xmm15 come from the `_JUMP_BUFFER`
  in `ExceptionInformation[0]` (setjmp.h's layout), RAX is the return value.
* `STATUS_UNWIND_CONSOLIDATE`: after the termination handlers ran, the callback in `ExceptionInformation[0]` is called with the record, on the stack below the target
  frame, and execution goes on at the address it returns (a C++ runtime's catch block runs inside the callback). `RtlRestoreContext` honours both records too.
* **The operations in progress** (a dispatch, an unwind, a consolidation callback) form one chain per thread, each record in the frame of the native function doing
  the work. A walk that comes up from Windows frames into winrun's own code (which has no unwind data) has reached the operation those frames were called by, and
  goes on where it stands, as Windows' dispatcher goes on through its own frames: **an exception raised in a filter** is offered to that frame again (flagged
  `EXCEPTION_NESTED_CALL`, 0x10; the frames below it already declined the first one), and when it is handled there, its unwind runs the termination handlers of the
  frames between the first exception and that frame; **an exception raised in a termination handler during an unwind** (a collided unwind) is dispatched from the
  frame whose handler was offering the first exception, and its unwind goes on from the frame the first unwind had reached, with that frame's scope index (the
  `__finally` that raised is not run again; `EXCEPTION_COLLIDED_UNWIND`), abandoning the first unwind; **an exception in a consolidation callback** walks on at the
  target frame, as if the callback had been called from there.

**The stack overflow.** Every Windows thread stack (the main 1 MiB one and `CreateThread`'s) has, below the usable part, a 64 KiB guard and one more page, both without
access (`winrun_stack_alloc`), and every thread an alternate signal stack (64 KiB). The fault handlers are installed with `SA_NATIVE_ONSTACK` as well, so the kernel
puts the signal frame on the alternate stack: a thread that has run out of stack still gets its signal. Still on the alternate stack, `seh_signal_stack` decides where
the exception is dispatched: a fault in the guard is **`STATUS_STACK_OVERFLOW`** (0xC00000FD, two parameters as for an access violation): the guard becomes usable (as
Windows consumes its guard page; TEB StackLimit moves down) and the dispatch runs there; any other fault of a thread on its own stack is dispatched on that stack, below
the faulting RSP and its red zone, as before. The handler moves the signal frame and the FXSAVE image there (`sigreturn` finds the frame through RSP), so the alternate
stack is free again for a fault inside a filter, and the dispatch records, the handlers and the frames they unwind to stay on one stack. A second overflow, with no
guard left, ends the process with `STATUS_ACCESS_VIOLATION`, as on Windows 11 (`_resetstkoflw` is not offered).

**No kernel log line for a fault the program takes itself** (`kernel/sys/process.c`): a native program whose handler has `SA_NATIVE_FAULTS` and does not block the
signal faults quietly; the seh test's 15 hardware exceptions no longer print `[Eiki]` lines. Linux programs and native programs without the flag are logged as before.

**The kernel part (small):** `SYS_sigaltstack` (89: sp, size; size 0 removes it) sets the calling thread's alternate stack (the `Task` fields the Linux personality's
`sigaltstack` uses; exec clears them), and `SA_NATIVE_ONSTACK` (0x8, beside `SA_NATIVE_FAULTS` 0x4 in `shared/syscall.h`) puts a native handler's frame at its top
unless the thread already runs on it (`kernel/sys/signal.c`, three lines in the frame placement).

`winrun -v` also names every `GetProcAddress` that finds nothing built in, every `LoadLibrary` that fails, and, for an unhandled exception, RSP, the return address at
RSP (a call through a null pointer) and the registers.

## Starting other programs, and MinGW programs (windows-proc, 2026-12-08)

**CreateProcessW** (`proc.c`) is a native `fork` and `execve`. The program is found as Microsoft documents it: the application name as given, or else the first
token of the command line (quoted, or up to a blank; an unquoted name with blanks is tried at each blank, shortest first), with `.exe` added to a name that has no
extension and no path, looked for in the parent program's directory, the current one, `C:\Windows\System32`, `C:\Windows\System`, `C:\Windows` and `PATH`; then once
more without `.exe`, because native programs have no extension. **A Windows program** (the file starts with `MZ`) runs as `winrun --cmdline LINE --exit-fd N
PROGRAM`: its `GetCommandLine` is the parent's string exactly (quotes, backslashes and all), and its winrun writes the **32-bit exit code** to the pipe on descriptor N
when it ends (ExitProcess, an unhandled exception, a fast fail, TerminateProcess of itself: `winrun_exit`), so that `GetExitCodeProcess` gives 0x12345678 where a native
status would keep 0x78. **Anything else** (a native or a Linux program, a script) is exec'd directly with the command line split by the Windows rules and the paths
of its environment back in native form. The child gets `STARTF_USESTDHANDLES`' handles (or the parent's current standard handles, `SetStdHandle` included) as
descriptors 0, 1 and 2. **Inherited handles:** with `bInheritHandles`, every file or pipe handle marked inheritable (`SECURITY_ATTRIBUTES.bInheritHandle` of
`CreateFile` and `CreatePipe`, `DuplicateHandle`'s argument, `SetHandleInformation`'s `HANDLE_FLAG_INHERIT`, which `GetHandleInformation` reads back) keeps its
descriptor open across the exec, and a Windows child's winrun is told the pairs of handle value and descriptor in `WINRUN_HANDLES` (removed before the program
runs) and puts each at the same handle value, as Windows does, so that a value passed on the command line works in the child; with
`EXTENDED_STARTUPINFO_PRESENT`, a `PROC_THREAD_ATTRIBUTE_HANDLE_LIST` narrows that to the handles it names. Every other descriptor is
closed in the child. Waitable objects (events, mutexes, threads, processes) live in winrun's memory and are not passed on. `lpEnvironment` (ANSI, or UTF-16
with `CREATE_UNICODE_ENVIRONMENT`), `lpCurrentDirectory`, `CREATE_SUSPENDED` (the child waits on a pipe before its exec until `ResumeThread` of the thread
handle) are honoured. The process handle is an object that a native thread of winrun signals when `waitpid`
says the child is gone: `WaitForSingleObject`, `WaitForMultipleObjects`, `GetExitCodeProcess` (`STILL_ACTIVE` before), `TerminateProcess` (SIGKILL; the exit code is
the one given), `GetProcessId`, `OpenProcess` (another handle to a child's process object, as Git's `waitpid` opens its child by id; any other process
that exists stays running there: only children can be waited for). **Pipes:** `CreatePipe`, and `ReadFile` at the end of a pipe answers `FALSE` with `ERROR_BROKEN_PIPE` as on Windows (a file's end is
still `TRUE` with 0 bytes); a write to a pipe nobody reads is `ERROR_NO_DATA` (winrun ignores SIGPIPE; its native children get the default back); `PeekNamedPipe` says
whether data is there. **Job objects:** a job lists the processes assigned to it and `TerminateJobObject` ends them; limits are accepted and not enforced; the
other attributes of `STARTUPINFOEX` are accepted and not used. `tests/win/crtsrc/spawn.c` (`windows_create_process`) prints what Windows 11 prints for all of it.

**The environment in Windows form** (`paths.c`): at start winrun turns the native variables into what a Windows program expects: a list variable (a name ending in
`PATH`, not `HOMEPATH`) whose elements are absolute native paths becomes their Windows forms joined by `;` (`PATH=/ScarletDevilMansion/bin:/usr/bin` is
`C:\ScarletDevilMansion\bin;C:\usr\bin`), and a variable whose value is the absolute path of something that exists becomes its Windows form (`HOME`, `PWD`, `SHELL`).
A native child gets them back (`;`-lists and drive paths to native ones). A Windows child keeps what its parent gave it: phase 2's variables (`USERPROFILE`, `TEMP`...)
are set only by the first winrun.

**The built-in msvcrt.dll** (`msvcrt.c`): the C runtime that programs built with MinGW-w64 import (the system's msvcrt.dll exists only in C:\Windows, which is
never copied). About 400 functions and variables over the native libc: start and end (`__getmainargs` splits the command line by the Windows rules, `_initterm`, `atexit`/`_onexit`
run by `exit` before `ExitProcess`, `_amsg_exit`, `signal`/`raise`/`abort` with msvcrt's message and status 3, `_beginthreadex`; the `_spawn` family and `_cwait` over CreateProcess: the
arguments joined with single blanks as msvcrt does, without quoting them, `.com` and `.exe` tried, PATH searched by the `p` forms, `_P_WAIT`'s exit code or
`_P_NOWAIT`'s handle; `system` has no command interpreter to run and says so); **streams** behind msvcrt's
48-byte `FILE` (the program holds pointers into winrun's `_iob` table: `__iob_func`, `_iob`), buffered, with **text mode per descriptor**: LF goes out as CR LF and CR
LF comes in as LF, the default as `_fmode` 0 says, `_setmode` and `_O_BINARY`/`_O_TEXT` switch it; the **printf family** with Microsoft's length modifiers (`l` is 32
bits, `I64`, `I32`, `I`, `h` and `hh` alike), `%S`/`%C` for the other width, `%p` as 16 upper-case digits, floating point from **exact decimal digits** with msvcrt's
rules (17 significant digits, then zeros; three-digit exponents, `1.234500e+003`; rounding half away from zero, `%.0f` of 2.5 is 3; `1.#INF00`, `-1.#IND00`), `%n`
refused (the output stops and the call fails, as Windows 11's msvcrt.dll does), `_snprintf`'s -1 without a NUL when the text does not fit; **scanf**; the low-level
calls (`_open`'s flags, `_read`/`_write` in text mode, `_lseeki64`, `_get_osfhandle`, `_open_osfhandle`, which hands the handle to the descriptor
so that `_close` closes both, as Git's pipes to its children need, `_pipe`; a new file without `_S_IWRITE` is read-only but the descriptor that
creates it may write, as on Windows: Git makes its object files so, and the kernel here refuses an open for writing of a file it creates read-only, so
winrun makes it read-only after the open); names (`_stat64`'s layout, `_access`, `_mkdir`,
`rename` that does not replace); strings and the "C" locale's `_pctype`; numbers with a 32-bit `long` (`strtol` clamps with `ERANGE`); msvcrt's own `rand`; `qsort`
and `bsearch` with the program's `ms_abi` comparator (a merge sort of winrun's own); `errno` per thread with msvcrt's numbers and messages; time (`time_t` is 64
bits; `strftime` of its own with every conversion msvcrt has); math. `tests/win/src/mscrt.c` calls msvcrt.dll the way a MinGW program does, without any C runtime of
its own; on Windows 11 it uses the system's (the oracle) and under winrun the built-in one (`windows_msvcrt`).

**user32, ws2_32 and crypt32** (`console.c`) are small built-ins now, because console programs import a few of their calls and use them only for some commands: a
message box goes to standard error (IDOK), `WSAStartup` answers version 2.2, `WSAGetLastError` is the thread's last error, `gethostname`, the byte-order calls;
crypt32 has no certificate store (opening one fails as for a store that does not exist: OpenSSL's libcrypto imports it for its Windows store loader); every other
call of the three is a stub that names itself when it is called. (The load-time refusal test imports from GDI32.dll now: graphics stays out of scope.)

**advapi32's security identifiers** (`security.c`): Git for Windows checks before every command in a repository that the directory belongs to the user who runs
it (`safe.directory`): `GetNamedSecurityInfoW` gives the owner, the process token's `TokenUser` the user. A native owner becomes the SID
S-1-5-21-1-2-3-(1000 + uid) and the token's user the same for the effective uid, so the check passes when the native owner is the user, as it does on Windows;
`EqualSid`, `IsValidSid`, `GetLengthSid`, `CopySid`, `IsWellKnownSid` (Everyone, LocalSystem, Administrators, Users), `CheckTokenMembership` (no elevation),
and for Git's message `ConvertSidToStringSidA` and `LookupAccountSidA`. `CreateSymbolicLink` fails with `ERROR_PRIVILEGE_NOT_HELD`, as for a user without
Developer Mode (the development PC): `git init` tries one and then writes `core.symlinks = false`, as it does there. `CreateHardLink` is `link(2)`, as NTFS has hard links. `DeviceIoControl` answers
`FSCTL_GET_REPARSE_POINT` with `ERROR_NOT_A_REPARSE_POINT` (the file systems here have none; Git's lock files follow links with it) and any other code with
`ERROR_INVALID_FUNCTION`; `GetFileInformationByHandleEx` gives the basic, standard, attribute-tag and id classes from `fstat`;
`GetLogicalProcessorInformationEx` describes the one processor `GetSystemInfo` reports (Git counts processors with it). ntdll's
`NtQueryObject` gives a handle's basic information, its name (an anonymous pipe: the named-pipe device with nothing after it) and its type: Git asks the
names of the pipes among its standard handles to recognise an MSYS2 terminal. `CreateFile` reads the specific
rights of the access mask as well as the generic ones, and a handle with `FILE_APPEND_DATA` but not `FILE_WRITE_DATA` only appends (Git opens its reflogs so).

**Running, with the same output as on Windows 11** (`windows_real_programs`): Git for Windows' MinGW tools with the DLLs that come next to them: `xz` (`--version`, and
compressing and decompressing a file to the same MD5), `bzip2` and `brotli` (both ways), `xmlwf` (a document that is well-formed and one that is not), `envsubst`,
`gettext`, OpenSSL 3.5 (`version`, `dgst -sha256`, `prime`, `base64`, `list`, AES-256-CBC with PBKDF2 and a fixed salt, to the same bytes and back), `odt2txt` (an
OpenDocument file the test makes). **Git for Windows itself** (`windows_git`): `init`, `add`, `commit` with a fixed author and date (the same commit hash), `log`,
`cat-file`, `status`, `gc`, `fsck` and `bundle create` print what they print on Windows and the bundle has the same bytes; the commit starts `git maintenance
run --auto` as a child, `gc` starts the same eight children with the same command lines as on Windows (`pack-refs`, `reflog expire`, `repack`, whose two
`pack-objects` talk to it through pipes, `prune`, `worktree prune`, `rerere gc`), `bundle create` a `pack-objects` that sends the pack back through a pipe, and
**Scalar** (`scalar list`, another program of Git for Windows) starts `git config` to read its list.

## C++ exceptions and RTTI (windows-cxx, 2026-12-15)

The MSVC C++ ABI's exceptions and run-time type information, as the built-in **`vcruntime140.dll`** (`cxx.c`, `rtti.c`), **`vcruntime140_1.dll`**
(`__CxxFrameHandler4`) and a small **`ucrtbase.dll`** (`terminate`, `set_terminate`, `_get_terminate`, `abort`): written from the public descriptions of the x64
exception and RTTI data (the throw information with its catchable type array and catchable types, the function information of version 3 with its unwind map, try
block map, handler types and IP-to-state map, the compressed version 4 that MSVC emits since 2019, the complete object locator, class hierarchy descriptor and
base class array), the C++ standard's rules (`[except.handle]`, `[expr.dynamic.cast]`) and Microsoft Learn's pages on `set_terminate`, `terminate` and `abort`.
**A program that brings Microsoft's own copies next to it** (or in the current directory) **uses those**, as Windows' search order has it: the three are the first
built-in DLLs marked `local_first` (`win32.c`'s table; `winrun_dll_is_local` in `modules.c` decides once per name; `winrun -v` says which).

**A throw** (`_CxxThrowException(object, throw info)`, entered through `seh_capture_call` so that the exception's context is the thrower's) raises 0xE06D7363 with
the magic number, the object, the throw information and the image base its RVAs count from, and seh.c dispatches it. **`__CxxFrameHandler3`/`4`** read the
function's tables into one form (version 4: a header byte, compressed numbers, the unwind map's entries chained by how many bytes back the next one starts, a
place before the first entry being state -1), take the frame's state from the IP-to-state map, and look for a try block around it whose handler takes one of the
exception's catchable types (the same type descriptor or decorated name; only by reference where the type says so; the thrower's `const`/`volatile` kept; `catch
(...)` takes everything, and under `/EHa` tables, without the `/EHs` flag, a structured exception too). **The catch object is built first** (a reference to the
exception object, a copy of a scalar or of a pointer adjusted to the base it is caught as, through the virtual base table where the displacement says so, or a
class by its copy constructor): Windows 11 does it before the frames in between are unwound (`eh.cpp` case 2 sees the copy constructor before their destructors).
Then `RtlUnwindEx` runs to the frame with a `STATUS_UNWIND_CONSOLIDATE` record of our own: every frame on the way runs its unwind map from its state down
(destructor funclets; in version 4 also destructors called directly, with the object or a pointer to it), the target frame down to the try block's low state, and
seh.c calls `catch_block` with the record below everything: it calls the catch funclet with the frame of its function (`rdx`), takes the continuation address it
returns (version 4: or one of the handler's continuation addresses, chosen by the funclet's small return value), destroys the exception object, and the frame goes
on there. **An exception that leaves a catch block** destroys that block's exception object as the unwind passes it (a hook on the consolidation operation,
`seh_consolidation_hook`), between the frames below and the frame of its function, as on Windows (`eh.cpp` case 11), unless it is the same exception thrown again
(`throw;`, which takes the exception of the innermost catch block that still runs) or another catch block still handles it (case 13).

**Funclets.** Each catch block and cleanup is a function of its own that gets its parent's frame in `rdx`. A catch funclet's frame is offered the exceptions
raised inside it: in version 3 (one state space for a function and its funclets) only the try blocks inside its catch blocks may take them, and its parent's frame
comes from a slot at the handler's `dispFrame`; in version 4 the funclet has tables of its own (its catch blocks' states from 0) and a `dispFrame` in them. Then
seh.c walks from the consolidation callback to the frame of the function, whose state while one of its catch blocks runs is the state outside that try block:
winrun keeps it in a record of the catch block (`CatchRec`, per thread, in `catch_block`'s frame, dropped when an unwind or a longjmp moves the stack above it:
`cxx_cut`), not in the frame, so it works for both versions; the try block whose catch block runs is not offered the exception again, and the objects of its try
body are not destroyed twice.

**std::terminate**: an exception that leaves a destructor while an unwind runs it, a catch object's copy constructor or a destructor of an exception object (a
guarded call, `seh_guarded`: the dispatch shows the exception to the guard on its way out), or a `noexcept` function (clang: a cleanup that calls
`__std_terminate`; version 4's NoExcept flag), calls the thread's terminate handler (`set_terminate` is per thread, as documented; the default one, which
`_get_terminate` shows, aborts), and if it returns, `abort`: a fast fail, status 0xC0000409, what Windows 11's ucrtbase gives. **An exception nobody catches** now
unwinds every frame before the process ends with its code (`seh.c`'s `unhandled`): Windows 11 runs the destructors (and `__finally` blocks) of such a thread
before it ends (`eh.cpp` "unhandled" prints them), and so does winrun now, for any exception.

**RTTI** (`rtti.c`): `__RTtypeid` (the complete object locator before the vftable; a null pointer throws `std::bad_typeid`, a vftable without one
`std::__non_rtti_object`), `__RTDynamicCast` (the complete object through the locator's offset and constructor displacement, the source subobject found in the
base class array by type and offset, then a downcast to the target that contains it on a public path, or a cross-cast to an unambiguous public base of the
complete object; a failed reference cast throws `std::bad_cast`), `__RTCastToVoid`, `__std_type_info_name` (Microsoft's undecorated form of the decorated name:
built-in types, `class`/`struct`/`union`/`enum` with namespaces and template arguments, `__ptr64` pointers with their target's qualifiers, arrays,
`std::nullptr_t`; made once per type descriptor), `__std_type_info_compare` (the decorated names after their dot), `__std_type_info_hash` (FNV-1a over that name
with the high half folded into the low one: what Windows 11 gives), `__std_exception_copy`/`_destroy`. The runtime's own exceptions (`std::exception`, `bad_cast`,
`bad_typeid`, `__non_rtti_object`) have vftables, RTTI and throw information made at the first throw, with RVAs from a base below winrun's own code. Also
exported: `__uncaught_exceptions`, `__current_exception(_context)`, `__processing_throw`, `__AdjustPointer`, `_purecall` (aborts), the memory and string functions
vcruntime140.dll has, and `__C_specific_handler`. `winrun -v` names every C++ throw (its type) and rethrow.

**Tests** (`python tools/qemu-slot.py --slots 3 -- python tests/run_all.py windows_cxx`): `tests/win/cxxsrc` has two C++ programs of our own without a standard
library (`cxx.h` declares `type_info`, `std::exception` and the runtime's calls; `cxxsup.cpp` gives `operator new`/`delete`), built by `tools/make-wincxx.py` with
clang for `x86_64-pc-windows-msvc` on the mini C runtime (`build/wincxx`, never committed); `--record` runs them on this PC's Windows 11 (its own
`vcruntime140.dll`, `vcruntime140_1.dll` and `ucrtbase.dll`) and keeps standard output and status in `tests/win/cxxsrc/expected.json`. `eh.cpp`: 22 cases (catch
by value, by reference, as a base by reference and by value, pointers adjusted to a second base, as `void*`, a string literal as `const char*` and not `char*`, a
virtual base by reference, `catch (...)`, the first matching handler, nested try blocks, rethrow, a new exception from a catch block, a try block and a rethrow
inside a catch block, 1000 frames, by-value arguments (the callee destroys them in the MSVC ABI) and temporaries, `std::exception`'s `what`, a member constructor,
`new` and an array element that throw, a thread, 10000 throws, a destructor that catches its own exception during unwinding) and six that end the process
(terminate from a destructor during unwinding, from a `noexcept` function, called directly, a handler that returns, an exception nobody catches and a rethrow with
nothing to rethrow: 0xE06D7363); `rtti.cpp`: 55 type names (templates of several arguments, back-references, negative and large integer arguments, nested
templates, pointers to pointers, two-dimensional arrays), raw names, comparison, `before`, the hash, `typeid` through a second and a virtual base and of a null
pointer, 24 `dynamic_cast`s (down, across, to `void*`, through a diamond, to an ambiguous and from a private base, null, a failed reference cast caught as
`std::bad_cast` and as `std::exception`). **`windows_cxx_exceptions`** runs every case in the guest three times: as clang built it (version 3), with the same
tables in version 4 form, and in MSVC's version 4 shape (below), and compares with Windows' text. **`wincxx_tables`** (no guest: `python tests/run_all.py
wincxx_`) builds `tests/win/cxxcheck.c` with gcc in WSL around winrun's own `cxx.c` and checks that its version 4 reader gives, at every address of every function
of the converted copies, the state its version 3 reader gives for the originals. **Version 4 without MSVC**: clang emits only version 3, so `tools/fh4conv.py`
rewrites a linked program's tables into the compressed version 4 layout (using lld-link's map for the `__CxxFrameHandler4` thunk and room in a section `.fh4` that
`cxxsup.cpp` reserves); Windows 11's own `vcruntime140_1.dll` running the result (`make-wincxx.py --check`) is the check of the conversion and of our reading of
the layout, and it prints exactly what the version 3 program prints, every case. A third copy (`NAME4c.exe`, `fh4conv.py --continuations`) has the tables in the
shape MSVC's have (Graphviz's `mingle.exe` on this PC, read for its layout: catch funclets that end in `mov rax, 0`): each catch funclet returns the index of its
continuation (its `lea rax, [X]` patched to `mov eax, i`) and its handler entry holds the address as an offset from the start of the function whose tables hold
it; Windows 11 prints the same for it too, and so does winrun. Two things only Windows could tell: state -1 in the unwind map is a place before the first entry
(the tool writes the byte before the map's count; with 0 it destroyed the same object for ever), and a catch funclet's tables are its own (with the function's, it
destroyed the function's objects twice and lost exception objects).

**A real C++ program** (`windows_cxx_real_program`): the MATLAB Runtime's `usResourceCompiler3` (CppMicroServices, MSVC 2017: version 3 tables, Microsoft's
`msvcp140.dll` and the DLL C runtime beside it) reports its errors through exceptions caught in `main` (a JSON error is its own type, status 2; a missing file or
a bad zip `std::exception`, 1): seven command lines print the same standard output, standard error and status as on Windows 11, once with winrun's built-in
vcruntime140.dll (`winrun -v` shows it handling the throws) and once with Microsoft's next to the program. The survey of this PC's 64-bit console programs that
import `vcruntime140_1.dll` or `msvcp140.dll` (never C:\Windows; a walk of the two Program Files directories cut off after 150 s) found 82; Graphviz's `gvpack`
and `mingle` (version 4) ship their own vcruntime140 DLLs and do not throw in normal use, MATLAB's own tools need many MathWorks DLLs, SOLIDWORKS', National
Instruments' and VirtualBox's ones COM, services or drivers. **Speed** (measured once, 2026-12-15): a throw of an int caught in the same function, with an object
to destroy in the try block, costs about 15 µs under winrun in the QEMU guest (100000 in 1.6 s after start-up), about what Windows 11 needs natively on the same
PC (11.6 µs).

**Not done**: `std::current_exception`/`rethrow_exception` beyond the per-thread pointers and `__AdjustPointer` (msvcp140.dll's `exception_ptr` code is not tested
directly; the real program, which calls `__AdjustPointer`, passes), `_set_se_translator` (structured exceptions as C++ ones), exception specifications
(`throw(...)` lists; MSVC ignores them too), WinRT and managed (`/clr`) exceptions, the `__CxxFrameHandler` and `2` of older compilers, vcruntime140.dll's
`longjmp`/`setjmp` and `__unDName` exports, separated code in version 4 (read but untested), and version 4 continuation addresses as RVAs (offsets, as MSVC writes
them, are tested). Mixing Microsoft's vcruntime140.dll with winrun's vcruntime140_1.dll (a program that brings only the first) shares exception records, which is
the ABI, but not the runtimes' private per-thread state.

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
`gap_get_gsbase()`. It sets the calling thread's `gs:` base: `Task.gs_base`, written with `wrmsr` (not `WRGSBASE`: `CR4.FSGSBASE` stays off, so it works on the
Kaby Lake Dell and under TCG alike) and loaded at every task switch next to the FS base (`kernel/sched/task.c`). Since SMP phase B (2026-12-08, docs/SMP.md) the
kernel has its own use for `gs`: while it runs, `IA32_GS_BASE` points at the CPU's per-CPU record, and the program's base waits in `IA32_KERNEL_GS_BASE`; `swapgs`
on every way into the kernel from ring 3 and every way back exchanges the two, and NMI, #DF and #MC check which one is loaded (`kernel/include/percpu.h`,
`isr.asm`). For a program nothing changed: its `gs:` is its TEB whenever it runs. The rules: **fork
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

What W4 left out and windows-console did (above): the stack overflow, collided unwinds, an exception that leaves a filter, `STATUS_UNWIND_CONSOLIDATE` and
`STATUS_LONGJUMP`, `GetModuleHandleEx`, the quiet fault log. Still out: exceptions in winrun's own code (a bad pointer handed to a Win32 call faults in native code
without unwind data, and the process ends as unhandled), `RtlAddFunctionTable` (code made at run time), a DLL unloading the DLLs it pulled in,
delay-loaded imports, `_resetstkoflw` (a guard made again after an overflow). (C++ exceptions of a real C++ runtime: the section above, windows-cxx.)

**What blocks the next programs on this PC** (the survey of its 64-bit console programs, never C:\Windows; windows-proc did process creation and
msvcrt.dll): **named pipes** (`CreateNamedPipe`, `ConnectNamedPipe`: Git's fsmonitor and credential helpers), **overlapped I/O and completion ports** (also
what Go programs such as `gh` and `tailscale` need, with `SuspendThread`/`GetThreadContext` for their preemption), **Windows Sockets** beyond `WSAStartup`
(winsock over the native sockets: curl, `openssl s_client`, Git's network commands), **MSYS2 and Git's usr/bin tools** (`msys-2.0.dll`: fork emulation over
shared sections and many `Nt*` calls; `git clone` of a local path needs their `sh.exe` to start `git-upload-pack`), the GUI (also Tcl's `tclsh`, whose
event loop wants a hidden window), and for the bigger LLVM tools (clang's driver, lld) `version.dll`, `oleaut32.dll`, COM (`CoCreateInstance` for the
Visual Studio setup query), `InitOnce*` and `GetLogicalProcessorInformationEx`; CPython 3.11 (FreeCAD's `python.exe`, with the DLL C runtime) needs
`version.dll`, `BCryptGenRandom`, the `PathCch*` calls and ws2_32 imported by ordinal before it starts.

## Next steps

* named objects and `Open*`, abandoned mutexes, freeing an ended thread's TEB and stack (from the thread that waits for it, or a reaper), a wait that wakes only the
  threads concerned.
* Named pipes, Windows Sockets over the native sockets, msvcrt's own handle inheritance (`_spawn*` passes the C runtime's descriptor table in
  `STARTUPINFO.lpReserved2`); then clang's driver (which also needs version.dll and the Visual Studio query), CPython's `subprocess` (FreeCAD's 3.11) and
  Git's network commands.
* C++ (windows-cxx): a program built by MSVC 2019 or later that throws in normal use, as a test of `__CxxFrameHandler4` with MSVC's own tables (continuation
  addresses, separated code); `std::exception_ptr` through msvcp140.dll; then the graphical programs' first needs (user32's windows and messages, gdi32).

## Starting a Windows program by its name (W3's first step, done)

`execve` of a file whose first two bytes are `MZ` (and that is at least 64 bytes long) is handled like a script that begins with `#!/ScarletDevilMansion/bin/winrun`
(`kernel/sys/exec.c`, the interpreter rule): the kernel runs `/ScarletDevilMansion/bin/winrun PATH args...`, so `chmod +x hello.exe; ./hello.exe` works from the shell, `$?` is the program's
status, and `argv[0]` of the Windows program is the path as typed. The file needs the execute bit like any program. The `#!` depth limit counts it too.
