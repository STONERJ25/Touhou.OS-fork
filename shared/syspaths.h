/*
 * Where TouhouOS keeps its own things (docs/UNIFIED_ROOT.md, phase 1A), named once for the kernel and for user space: the kernel and libgap take these paths
 * from here, so that moving a place again is a change of one line (plus tools/build.py's BIN and SBIN, which lay the image out; tests/host/test_layout_paths.py
 * says when the two disagree). The programs still spell many of them out; they move to this header in a later round.
 *
 * Only TouhouOS's places are here. The conventional names (/bin, /usr, /etc ...) belong to a Linux distribution, and the files every program shares keep their
 * conventional names in /etc (passwd, group, hosts ...). The exceptions are the two fallbacks the kernel makes for scripts (kernel/fs/layout.c), conventional
 * names on purpose. Every macro is a string literal, so they join: GAP_BIN "/ls".
 */
#ifndef SHARED_SYSPATHS_H
#define SHARED_SYSPATHS_H

#define GAP_PROGRAMS       "/ScarletDevilMansion"               /* the programs, their libraries, the manual (Patchouli's library) */
#define GAP_BIN            GAP_PROGRAMS "/bin"
#define GAP_SBIN           GAP_PROGRAMS "/sbin"
#define GAP_LIB            GAP_PROGRAMS "/lib"
#define GAP_SHARE          GAP_PROGRAMS "/share"
#define GAP_SHELL          GAP_BIN "/gapsh"                     /* TouhouOS's shell: system(), popen(), the fallback /usr/bin/sh */
#define GAP_ENV            GAP_BIN "/env"
#define GAP_INIT           GAP_SBIN "/init"                     /* the first program the kernel starts (init=PATH on the kernel command line wins) */
#define GAP_WINRUN         GAP_BIN "/winrun"                    /* runs a Windows program: execve of an MZ file starts it (docs/WINDOWS.md) */
#define GAP_KERNEL_TESTS   GAP_LIB "/kernel-tests"
#define GAP_DEFAULT_PATH   GAP_BIN ":" GAP_SBIN ":/usr/bin:/usr/sbin"     /* PATH: TouhouOS's programs first, then a distribution's */

#define GAP_SHRINE         "/Hakurei"
#define GAP_SETTINGS       GAP_SHRINE "/etc"                    /* TouhouOS's own settings, which no Linux program reads (rule 4) */
#define GAP_TIMEZONE       GAP_SETTINGS "/timezone"             /* a POSIX TZ string (Debian's /etc/timezone holds a zone name) */

#define GAP_FALLBACK_SH    "/usr/bin/sh"                        /* links to GAP_SHELL and GAP_ENV until a distribution's own files replace them */
#define GAP_FALLBACK_ENV   "/usr/bin/env"

#endif
