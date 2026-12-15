# Windowed Linux programs: a Wayland bridge into Fairies (plan, 2026-12-08)

**The goal (the owner's priority 3 of 2026-11-30, after the unified root and SMP):** the programs of a Linux distribution open windows on HakureiDE: GTK and
Qt programs, SDL games, X11 programs through the distribution's own Xwayland, OpenGL through Mesa's software renderer (llvmpipe). This is COMPAT.md's
checkpoint L4 ("a minimal Wayland compositor over Fairies, shared-memory buffers only") made concrete. This page is the plan the lead and the agents
build from, the way [SMP.md](SMP.md) and [UNIFIED_ROOT.md](UNIFIED_ROOT.md) are; each phase gets its state section here as it lands. Nothing of the
bridge is built yet. What exists is the measuring tool, `tools/wayland-probe.py` (a Wayland compositor that only listens) and its helper
`tools/wayland-probe-shim.c`, and the numbers below come from them.

The short form of the recommendations (the decisions are at the end): **a native program, `wayland-bridge`, one per session, that is a Fairies client
and a Wayland server on `/run/user/UID/wayland-0`; every toplevel and popup becomes a Fairies window whose buffer the bridge fills by copying the client's
shared-memory buffer; server-side decorations (Fairies' frames) for every client that agrees to them; a hand-written US keymap instead of libxkbcommon;
GTK 3 first, then Mesa, then SDL, Qt and Xwayland.** The distribution's GTK 3 and 4, Qt 6, SDL 2, Mesa and Xwayland make no system call the Linux personality
does not answer (measured; the exceptions are System V shared memory for X's MIT-SHM, which Xwayland can be told not to use, and xterm's `setfsuid`); the
kernel work is small and almost all of it is on the native side.

## Where we start (read from the tree on 2026-12-08)

* **Fairies** (`user/lib/fairy/include/fairy.h`, `user/bin/fairyd/`, [DESKTOP.md](DESKTOP.md)): a client connects to `/tmp/fairy/fairyd.sock`, creates a
  window by naming a shared-memory file it made (`/tmp/fairy/<pid>-<n>.buf`, which fairyd opens and maps itself, `map_buffer` in `server.c`, and unlinks
  when the window goes), draws `0x00RRGGBB` pixels (no alpha) and sends `FM_COMMIT` with a damaged rectangle. Everything in the protocol is in logical
  pixels; the ui scale is an integer (1 to 4), and a window with `FW_HIDPI` has a buffer N times as large. Events: `FE_KEY` (a PS/2 set-1 code with `0x80`
  for the E0 keys, the modifiers, `down` 1, 0 or 2 for a repeat, the Unicode character), `FE_POINTER` (content coordinates, buttons as bits, the wheel),
  `FE_FOCUS`, `FE_CONFIGURE` (the content size to adopt), `FE_CLOSE`. Popups (`FW_POPUP`) never take the focus and get `FE_CLOSE` when the user clicks
  elsewhere (`wm_close_popups`). The cursor is one of eleven shapes (`FC_ARROW` ... `FC_NONE`). The clipboard is text of at most 1024 bytes
  (`FmClipboard`), and there is no event when it changes. A window's state is normal, maximized or minimized; fullscreen is a creation flag only; there is
  no request to start an interactive move or resize. fairyd holds at most 128 windows (`MAX_WINS`).
* **The Linux personality** ([COMPAT.md](COMPAT.md)): AF_UNIX streams with `SCM_RIGHTS` (up to 253 descriptors a message) and `MSG_CMSG_CLOEXEC`;
  `memfd_create` (an unlinked tmpfs file; `MFD_CLOEXEC` and `MFD_ALLOW_SEALING` only, any other flag `EINVAL`; seals accepted and not enforced, `F_GET_SEALS`
  answers 0); `poll`, `epoll`, `eventfd`, `timerfd`, `signalfd`; threads and futexes; `/dev/shm`. **A `MAP_SHARED` mapping of a tmpfs file is made at once:**
  every page is allocated (a hole too) and referenced when `mmap` returns (`kernel/sys/syscalls.c`, the `mmap_phys` branch), a range beyond the end of the
  file is `EINVAL`, and a later truncation cannot take a page away from the mapping (`tmp_page_at` in `kernel/fs/tmpfs.c`). `mremap` of such a mapping is
  `EINVAL` (`lnx_mremap`, "device and shared buffers are not moved"). There is no SysV shared memory (`shmget` and friends are not in the table) and no
  `inotify`. The tasks save FXSAVE state only (no AVX: `OSXSAVE` stays off).
* **The native side:** the native table and libc have `send`, `recv`, `sendto`, `recvfrom` and `getpeercred`, but **no `sendmsg` or `recvmsg`**, although the
  kernel's `unix_send_msg` and `unix_recv_msg` (`kernel/fs/socket.c`) already carry arrays of open files for the Linux personality. The native `poll`
  refuses more than 64 descriptors (`sys_poll`, `kernel/sys/syscalls.c`), while the readiness engine under it takes `PQ_MAX_ENTRIES`; there is no native
  `epoll`.
* **The session:** `/run` is a directory of the RAM root (`kernel/fs/layout.c`, root's, `0755`; phase 4 binds the OUTSIDEWORLD volume on `/usr /var /opt
  /srv /etc` only, so `/run` stays tmpfs and AF_UNIX sockets can be made in it). Nothing makes `/run/user/UID`, and nothing sets `XDG_RUNTIME_DIR` or
  `WAYLAND_DISPLAY`.
* **On this PC** (WSL's Ubuntu 24.04, nothing installed for this work): GTK 3.24.41, Mesa 25.2.8 with llvmpipe (LLVM 20.1.2) and lavapipe, libwayland
  1.22.0, libxkbcommon 1.6.0, xkb-data, GLib 2.80, dbus. **Not there when this plan was written:** GTK 4, Qt (5 or 6), SDL (2 or 3), Xwayland, xterm and the X
  applications, weston, mesa-utils, the protocol XML files (`wayland-protocols`, `libwayland-dev`), strace. (Later the same day, at the owner's yes, the lead
  installed GTK 4.14.5, Qt 6.4.2 with its Wayland plugin, SDL 2.30.0, Xwayland 23.2.6, xterm 390 and mesa-utils: "GTK 4, Qt 6, SDL 2 and Xwayland" below.)
  WSLg runs a compositor on `/run/user/1000/wayland-0`; it was not used (a window would open on the owner's desktop).

## What the clients need (measured on 2026-12-08)

### How it was measured

`tools/wayland-probe.py` is a compositor that only listens: it binds a socket in a private `XDG_RUNTIME_DIR`, advertises a chosen set of globals, does
just enough of each request to keep a client going (configure events, frame callbacks, buffer releases, a keymap, one output, a seat with a pointer and a
keyboard) and logs what the client binds, at which version, and what it asks for. Once the first toplevel frame arrives, a scripted session moves the
pointer into the window, types "Hi from the probe" (the keymap is the hand-written one below), selects all and copies (Ctrl+A, Ctrl+C), reads the copy
back from the client, offers a selection of its own and pastes it (Ctrl+V), right-clicks for the context menu, dismisses the popup and closes the window.
Its clients are built in: a GTK 3 window with a label, an entry and a button (`--client gtk3`, the same as a `GtkApplication`: `gtk3app`), and EGL with
OpenGL ES 2 on a bare surface (`--client egl`), both through ctypes over the distribution's own libraries, so nothing is compiled or installed. Written from
the protocol's documentation; `--selfcheck` compares its tables of the core protocol with the ones libwayland-client 1.22 exports (they agree, versions
included). Every run goes through `tools/wslcap.py`:

```
python tools/wslcap.py --light -- python3 tools/wayland-probe.py --client gtk3 [--offer core|all|LIST] [--without LIST] [--scale 2] --json build/wayland/x.json
python tools/wslcap.py --light -- env LIBGL_ALWAYS_SOFTWARE=1 GALLIUM_DRIVER=llvmpipe python3 tools/wayland-probe.py --client egl --json build/wayland/egl.json
python tools/wslcap.py --light -- python3 tools/wayland-probe.py --check-keymap
```

The system calls come from the project's own census (`tools/linuxcensus.c`, built into `build/wayland/`) run as the client under the probe, compared by
`--table-check` with the `[LNX_x] = NATIVE(...)/OWN(...)` entries of `kernel/linux/syscall.c`; the arguments of `memfd_create`, the seal commands, `mremap`,
`posix_fallocate` and `ftruncate` come from `tools/wayland-probe-shim.c`, an `LD_PRELOAD` library that logs them.

### GTK 3.24.41

**What it binds when everything is offered** (the probe offered the 7 core globals and 23 extensions):

| global | version bound | | global | version bound |
|---|---|---|---|---|
| `wl_compositor` | 3 | | `org_kde_kwin_server_decoration_manager` | 1 |
| `wl_subcompositor` | 1 | | `zxdg_output_manager_v1` | 3 |
| `wl_shm` | 1 | | `zwp_primary_selection_device_manager_v1` | 1 |
| `wl_seat` | 5 | | `zwp_text_input_manager_v3` | 1 |
| `wl_output` | 2 | | `xdg_activation_v1` | 1 |
| `wl_data_device_manager` | 3 | | `zwp_pointer_gestures_v1`, `zwp_tablet_manager_v2` | 1, 1 |
| `xdg_wm_base` | 6 | | `zwp_keyboard_shortcuts_inhibit_manager_v1` | 1 |
| | | | `zxdg_exporter_v1`, `zxdg_importer_v1` | 1, 1 |

Offered and **not** bound: `zxdg_decoration_manager_v1`, `wp_viewporter`, `wp_fractional_scale_manager_v1`, `wp_cursor_shape_manager_v1`, `wp_presentation`,
`wp_single_pixel_buffer_manager_v1`, the relative pointer and pointer constraints, idle inhibit, content type, tearing control, `zxdg_exporter_v2` and
`zxdg_importer_v2`.

**What it cannot do without** (the seven core globals offered, one left out per run):

| left out | result |
|---|---|
| `wl_compositor` | crashes (SIGSEGV) before any window |
| `wl_shm` | aborts: `gdk_wayland_display_set_cursor_theme: assertion failed: (display_wayland->shm)` |
| `xdg_wm_base` | refuses Wayland: "The Wayland compositor does not provide any supported shell interface, not using Wayland display", exit 1 |
| `wl_seat` | the window is drawn, no input at all (`gdk_seat_get_keyboard: assertion 'GDK_IS_SEAT (seat)' failed`) |
| `wl_data_device_manager` | the same: GTK makes its seat only when both are there, so no input |
| `wl_output` | works, with `gdk_monitor_get_scale_factor` criticals |
| `wl_subcompositor` | works, nothing printed |

With only the seven core globals the whole session works (typing, copy, paste, the context menu, close). **The minimum for a usable GTK 3 window is
`wl_compositor`, `wl_shm`, `xdg_wm_base`, `wl_seat` and `wl_data_device_manager`, with `wl_output` to keep it quiet.**

**Buffers.** Always `ARGB8888` (the probe offered `ARGB8888` and `XRGB8888`, the two every compositor must). The window's pool is a memfd named
`gdk-wayland`, sized with `ftruncate`; the cursors live in a second memfd (`memfd_create("wayland-cursor", MFD_CLOEXEC | MFD_ALLOW_SEALING)`, then
`F_ADD_SEALS` with `F_SEAL_SEAL | F_SEAL_SHRINK`), grown with `posix_fallocate` from 2 304 to 587 520 bytes in eight steps and announced with
`wl_shm_pool.resize` seven times. In a five-second session GTK committed 56 times, asked for 49 frame callbacks, and sent `set_window_geometry`,
`set_min_size` and `set_max_size` again with every frame. The first frame came 0.2 to 0.55 s after the start (WSL, a fast PC).

**Decorations, and how much alpha matters.** Offered `org_kde_kwin_server_decoration_manager` (its default mode "server"), GTK 3 asks for server-side
decorations and draws neither a title bar nor a shadow: a 360 x 160 window is a 360 x 160 buffer, every pixel opaque. With only the core globals it draws
its own: a 412 x 249 buffer whose window geometry is 360 x 197 at (26, 23) (a 37-pixel title bar above the content; the rest is the shadow margin). The
probe counted the alpha of the first buffer of each surface:

| surface | inside the window geometry (transparent / partial / opaque) | outside it (the shadow) |
|---|---|---|
| toplevel, client-side decorations | 0 / 40 / 70 880 | 8 468 / 23 200 / 0 |
| toplevel, server-side decorations | 0 / 0 / 57 600 | none |
| context menu (both cases) | 0 / 40 / 24 545 | 2 040 / 1 872 / 0 |

So a bridge that cuts each buffer to its window geometry and treats what is left as opaque gets every pixel right but the 40 of the four rounded corners
(the menu keeps its corners and its 6-pixel shadow in either mode, 161 x 177 around a geometry of 149 x 165 at (6, 5)).

**Scale.** With `wl_output.scale` 2 and the surfaces told they are on that output, GTK 3 draws at buffer scale 2: 720 x 320 for the same window (824 x 498
with its own decorations), 322 x 354 for the menu; the cursor surface stays at scale 1 (24 x 24).

**Input.** Typing with the hand-written keymap gave the entry "Hi from the probe" (the capital through Shift), from `wl_keyboard.key` events and
`modifiers` events for Shift and Control; Ctrl+A, Ctrl+C and Ctrl+V did what they should. GTK set three cursor images through `wl_pointer.set_cursor` (24 x 24 `wl_shm` surfaces, hot spots (11, 12),
(0, 0), (3, 1)). Offered `zwp_text_input_manager_v3`, GTK made a text-input object; typing worked the same without it.

**Clipboard.** After Ctrl+C GTK set a selection whose source offers `text/plain;charset=utf-8`, `UTF8_STRING`, `COMPOUND_TEXT`, `TEXT`, `text/plain`,
`STRING` (and two of them twice; a later selection adds `SAVE_TARGETS`); asked through `wl_data_source.send`, it wrote "Hi from the probe" into the pipe.
Offered the probe's own selection, GTK asked for `text/plain;charset=utf-8` on Ctrl+V and inserted "Gensokyo". **A detail that matters:** until the
compositor sent `wl_data_source.cancelled` to GTK's own source, Ctrl+V pasted GTK's own text, not the new selection (the first run).

**Popups.** The right click opened the entry's menu as an `xdg_popup` with a grab (the serial of the button press) and this positioner: anchor rectangle
(180, 41, 1 x 1) at the click, anchor and gravity both bottom-right, offset 0, size 149 x 165, constraint adjustment 63 (slide, flip and resize on both
axes). `popup_done` closed it; `xdg_toplevel.close` ended the program.

**D-Bus is not needed.** The `GtkApplication` client ran the same session with no session bus (no `DBUS_SESSION_BUS_ADDRESS`, no `bus` socket in its
`XDG_RUNTIME_DIR`, no `DISPLAY` for autolaunch) and printed nothing at all.

**System calls.** 57 different calls, 5 741 made, **every one answered by the Linux table** (the census counts the Python interpreter that hosts the ctypes
client too; it runs on TouhouOS already). The ones worth naming: `memfd_create` 3, `fallocate` 8, `ftruncate` 2, `sendmsg` 48, `recvmsg` 89, `poll` 230,
`epoll_create1` 3, `eventfd2` 3, `clone3` 5 (glibc falls back to `clone`), `mremap` 6, `prctl` 10, `ioctl` (`TCGETS`, `TIOCGWINSZ`, `FIOCLEX`). The
`mremap` calls do not come through the C library's `mremap` entry point (the shim saw none), so they are the C library's own `realloc` of large private
blocks, which the Linux personality grows and moves.

### Mesa 25.2.8: EGL and OpenGL ES through llvmpipe

With `LIBGL_ALWAYS_SOFTWARE=1 GALLIUM_DRIVER=llvmpipe`, a GLES 2 context on a 256 x 256 `wl_egl_window`:

* **Mesa binds `wl_shm` on a registry of its own, and `wp_presentation` when it is offered; nothing else (the `wl_compositor` and the surface are the
  program's), and it works with only `wl_compositor` and `wl_shm` offered.** It never asks for `zwp_linux_dmabuf_v1` or `wl_drm` when there are none.
* Two pools of 262 144 bytes, each a memfd `mesa-shared` (`MFD_CLOEXEC | MFD_ALLOW_SEALING`, sized with `ftruncate`, no seals), one `XRGB8888` buffer in each
  (the config had no alpha), double-buffered: per swap `attach`, `damage_buffer`, `frame`, `commit`, and it waits for the frame callback before the next.
  A third memfd ("allocation fd") is Mesa's own.
* `GL_RENDERER` is `llvmpipe (LLVM 20.1.2, 256 bits)` (AVX2 on this PC), `GL_VERSION` OpenGL ES 3.2 Mesa 25.2.8; five clears and swaps took 0.07 s.
* **System calls:** 55 different ones, 3 468 made, every one answered: the threads (`clone3`, `sched_getaffinity`, `sched_setaffinity`,
  `sched_setscheduler`, `setpriority`), `mincore`, `sysinfo`, `madvise`, `memfd_create`, `ftruncate`.
* **Size:** `libEGL_mesa` and what it pulls in are 38 libraries and 220 MiB, of which `libLLVM.so.20.1` is 137 MiB and `libgallium` 41 MiB. GTK 3 is 67
  libraries and 30 MiB, plus the Adwaita icons (14 MiB), the fonts (8 MiB, 104 faces, DejaVu Sans the default), the GSettings schemas and the gdk-pixbuf
  loaders.

### The keymap

`wl_keyboard.keymap` hands every client an XKB keymap as text, which the client's libxkbcommon compiles. A compositor normally makes it with libxkbcommon
from the distribution's `xkb-data`; the bridge is a native program and cannot link a glibc library, so the probe carries a **hand-written US keymap**
(`keymap_touhouos()`, written from the description of the XKB text format: keycodes = evdev codes + 8, four key types, the modifier actions, the US symbols).
`--check-keymap` compiles it with the distribution's libxkbcommon 1.6.0 and compares it with the distribution's own `evdev`/`pc105`/`us` keymap: **ours is
9 050 bytes and 252 lines, theirs 64 755 bytes and 1 910 lines, and all 636 combinations of its 106 keys with six modifier states (none, Shift, Caps Lock,
Shift with Caps Lock, Num Lock, Shift with Num Lock) give the same keysym and the same text**; the real modifiers have the same indices (Shift 0, Lock 1,
Control 2, Mod1 3, Mod2 4, Mod4 6). Every GTK run above typed with it.

### GTK 4, Qt 6, SDL 2 and Xwayland (measured on 2026-12-08, after the owner's yes to decision 4)

The lead installed into WSL's Ubuntu: GTK 4.14.5 (with `gtk4-demo` and `gtk4-widget-factory`), Qt 6.4.2 with its Wayland platform plugin, SDL 2.30.0,
Xwayland 23.2.6, xterm 390 and mesa-utils (`glxgears`, `es2gears_wayland`). The probe has a client for each (`--client gtk4` through ctypes; `qt6` and `sdl2`,
small programs of the same shape as the GTK ones, compiled on first use into `build/wayland/` from sources inside the probe; `xwayland`, `xwayland-rootless`,
`xwayland-glxgears`); every run had `GALLIUM_DRIVER=llvmpipe LIBGL_ALWAYS_SOFTWARE=1`, so Mesa did what it will do on TouhouOS.

| | GTK 4.14.5 | Qt 6.4.2 (Widgets) | SDL 2.30.0 |
|---|---|---|---|
| picks Wayland by itself (`WAYLAND_DISPLAY` set, no `DISPLAY`) | yes | yes (no `QT_QPA_PLATFORM`, no `XDG_SESSION_TYPE` needed) | yes (`SDL video driver: wayland`) |
| globals bound, everything offered | 24: as GTK 3 plus `wp_viewporter`, `wp_fractional_scale_manager_v1`, `wp_presentation`, `xdg_wm_dialog_v1`, idle inhibit, `zxdg_exporter_v2`/`importer_v2` (`wl_compositor` 5, `wl_seat` 8, `wl_output` 3) | 14: `wl_compositor` 4, `wl_seat` 7, `wl_output` 2, `xdg_wm_base` 2, `zxdg_decoration_manager_v1`, `wp_presentation`, `xdg_activation_v1`, xdg-output, primary selection, tablet, gestures | 19: `zxdg_decoration_manager_v1`, `wp_viewporter`, `wp_fractional_scale_manager_v1`, relative pointer, pointer constraints, idle and shortcuts inhibit, text-input v3, `xdg_wm_base` 3, `wl_seat` 8 |
| cannot do without (core offered, one left out) | `wl_compositor`, `wl_shm`, `wl_data_device_manager`, `xdg_wm_base` (each a clean "not using Wayland display", status 1); no input without `wl_seat`; `wl_output` and `wl_subcompositor` optional | crashes (SIGSEGV) without `wl_compositor` or `wl_shm`; no window without `xdg_wm_base` ("Loading shell integration failed"); no input without `wl_seat`; works without `wl_data_device_manager` (no clipboard) and `wl_output` ("Creating a fake screen") | crashes (SIGSEGV) without `wl_compositor`, `wl_shm` or `xdg_wm_base`; **refuses without `wl_output`** ("The video driver did not add any displays", status 1); no input without `wl_seat`; works without `wl_data_device_manager` |
| decorations | a plain window takes server-side ones through the KDE protocol (opaque 360 x 160 buffer); **`gtk4-demo` and `gtk4-widget-factory`, header-bar programs like most of GNOME's, ask for client mode** and draw their own (shadow of 14/12/14/17 pixels, 38 corner pixels not opaque) | server-side through `zxdg_decoration_manager_v1`; with none offered its own frame, **without a shadow** (the window geometry is the whole 366 x 193 buffer) | asks for `server_side` (`set_mode`); with no decoration protocol, libdecor's cairo plugin draws its frame as subsurfaces (a 320 x 37 title bar, shadow pieces of 368 x 248 and 368 x 285) |
| who draws the buffers | **Mesa**: OpenGL through EGL by default (the buffers are `mesa-shared` memfds; `ARGB8888`); `GSK_RENDERER=cairo` draws in software and works the same | Qt itself, in software (`XRGB8888`/`ARGB8888`); it probes EGL at start and carries on without | **Mesa, in every mode**: the default renderer is `opengl`, and the software renderer and `SDL_GetWindowSurface` present through EGL as well (`mesa-shared` memfds) |
| input, clipboard, popups | typing, copy and paste as GTK 3; clipboard types `text/plain;charset=utf-8` and `text/plain`; context menu as `xdg_popup`, anchor bottom-left, gravity bottom-right, adjustment 57, `reactive`; 3-pixel shadow | typing, copy and paste; types `text/plain`, `text/plain;charset=utf-8`; context menu `xdg_popup` anchor top-left, gravity bottom-right, adjustment 15 (slide, flip), no shadow | 17 characters typed, 17 text events (with text-input v3 enabled and no input method behind it); relative mode asks `get_relative_pointer` and `lock_pointer` (persistent); fullscreen asks `set_fullscreen` and draws 1024 x 768 when told so |
| scale 2 | with fractional scaling (2.0) offered: 720 x 320 at buffer scale 1, shown through `wp_viewporter` at 360 x 160; **without it, it stayed at 1x** although its surface was on a scale-2 output | buffer scale 2 (720 x 320, a 48 x 48 cursor) | not tried |
| system calls | 64, all in the Linux table | 57, all | 54, all |
| `memfd` | `MFD_CLOEXEC \| MFD_ALLOW_SEALING`, seals `SEAL \| SHRINK` (all three) | | |

GTK 4 also prints "Unable to acquire session bus" and carries on; its first frame took 3.8 s with OpenGL (llvmpipe starting) and 0.3 s with cairo. Qt warned
"Creating a fake screen" until the probe sent `wl_output.done` after the `zxdg_output_v1` events, as version 3 of xdg-output wants: a lesson for the bridge.

**Xwayland 23.2.6** (the probe starts it as a compositor does, with a listening socket of its own handed over by `-listenfd`; Xwayland refuses a
`/tmp/.X11-unix` without the sticky bit, which WSLg's lacks):

* **Rootful** (`-geometry 640x480`): one `xdg_toplevel` titled "Xwayland on :N" (app id `org.freedesktop.Xwayland`), 640 x 480 `XRGB8888`, first frame after
  0.65 s; it binds `wl_compositor` 4, `wl_shm`, `wl_seat` 8, `wl_output` 4, `xdg_wm_base` 1, xdg-output, `wp_viewporter`, `wp_tearing_control_manager_v1`,
  relative pointer, pointer constraints, gestures, tablet, shortcuts inhibit; **no `wl_data_device_manager` (so no clipboard between X and Wayland) and no
  decoration protocol**. It compiles the hand-written keymap with `xkbcomp` (warnings only), and **a line typed through the probe reached an xterm's `read`
  ("XTERM-READ Hi from the probe")**. X cursors arrive as `wl_pointer.set_cursor` images (xterm's I-beam, 9 x 16).
* **Rootless** (`-rootless`, no X window manager): it binds `xwayland_shell_v1` too, makes one `wl_surface` for the xterm, and **never commits a buffer to it
  nor asks for the `xwayland_surface_v1` association**: without the bridge's own X window manager (W7) a rootless X window shows nothing.
* **`glxgears`** in a rootful screen: GLX's software path with llvmpipe, nothing asked of the compositor beyond Xwayland's buffers; 455 to 462 frames a second
  with MIT-SHM here, **257 to 297 with `-extension MIT-SHM`** (the fallback works at about 60 % of the speed).
* **System calls:** Xwayland 59 and xterm 64 of 66 in the table (xterm, counted with the shell it starts, asks twice each for `setfsuid` and `setfsgid`,
  which the Linux table lacks; it carries on, as `top` does). With MIT-SHM, glxgears makes `shmget`, `shmat` and `shmctl` once and Xwayland `shmat`, `shmctl` and `shmdt`:
  **the only calls missing, and with `-extension MIT-SHM` none is.**

**Mesa's demos:** `es2gears_wayland` (OpenGL ES through EGL) needs only `wl_compositor`, `wl_shm` and `xdg_wm_base` (`XRGB8888`, 300 x 300); given more it loads
libdecor's GTK plugin, which binds a whole GTK set of globals, and without them libdecor says "falling back on no decorations" and the program runs on.

## The design

### The shape

* **One native program per session, `wayland-bridge`** (`user/bin/wayland-bridge/`, C against the project's libc and libfairy; the log tag could be
  **Parsee**, the bridge princess, who keeps watch over a bridge between two worlds: decision 7). It is a Fairies client like the terminal, with one
  Fairies connection for all its windows, and a Wayland server for every client of the session. Native, because it speaks Fairies, because its code is
  the project's own (the rule of [COMPAT.md](COMPAT.md): no other compositor's source is read or copied; a distribution's weston could only draw into
  Fairies through a backend of weston's own kind, which would be its code), and because the wire protocol is bytes and descriptors on a UNIX socket,
  which a native program can serve once it has `sendmsg` and `recvmsg`. One process for all clients, not one per client: the clipboard, drag and drop,
  popup grabs and the keyboard focus are between clients.
* **The session.** `/run/user/UID` (`0700`, owned by the user, removed at logout, as the XDG Base Directory specification describes `XDG_RUNTIME_DIR`) is
  made by root before the session drops its privileges (init or login: the place where pam_systemd does it on a distribution). `hakurei-session` starts
  `wayland-bridge` after fairyd; the bridge binds `wayland-0` there with a lock file beside it (`wayland-0.lock`, `flock`ed: one bridge per user) and the
  session puts `XDG_RUNTIME_DIR`, `WAYLAND_DISPLAY=wayland-0` and `XDG_SESSION_TYPE=wayland` into the environment of everything it starts, so a `bash`
  in the terminal hands them to every Linux program; native programs ignore them. `wayland=off` on the kernel command line leaves the bridge out.
* **The loop:** the Fairies descriptor, the listening socket, every client and a 60 Hz tick (frame callbacks) in one `poll` (more than 64 descriptors
  needs the native limit raised or a native `epoll`: W0). Client sockets are non-blocking; nothing the bridge does ever waits for a client.

### The wire and the objects

* The wire format of the Wayland documentation: a header (object id, opcode, size), arguments in 32-bit words, strings and arrays padded, descriptors in
  `SCM_RIGHTS`. **Interface tables written by hand** in C, one line a request or event with its signature (the probe's tables are the model: about a
  hundred lines for the core, xdg-shell and 23 extensions), pinned by a host test that compares the core with the tables libwayland-client exports (the probe's
  `--selfcheck`), the way `tests/host/test_linux_abi.py` pins the Linux numbers; the extensions are pinned by behaviour (real clients against the bridge).
* Per client: an object map (client ids from 1, server ids from `0xff000000`), the queue of received descriptors, an outgoing buffer with a cap; a
  destructor request answered with `wl_display.delete_id`; a protocol error answered with `wl_display.error` and the end of the connection, as the protocol
  prescribes; `SO_PEERCRED`/`getpeercred` for the log line and to refuse another user's client.

### A surface becomes a Fairies window

* **Roles.** An `xdg_toplevel` is a Fairies window (`FW_RESIZABLE`, plus `FW_NO_DECOR` when the client draws its own decorations), made when the first buffer
  arrives after the first configure, so no empty frame flashes; `set_title` is `FM_SET_TITLE` (63 bytes, cut at a character boundary); `set_parent` is
  `FM_SET_PARENT` and `FW_DIALOG`. An `xdg_popup` is an `FW_POPUP` window. Subsurfaces are composited by the bridge into their parent's buffer (W2). A cursor
  surface is not shown in W1 (Fairies' arrow), see "Input".
* **Buffers are copied.** A `wl_shm` pool is the client's descriptor mapped `MAP_SHARED`; `ARGB8888` and `XRGB8888` are the only formats offered, and they
  are Fairies' own pixel layout byte for byte (`0x00RRGGBB` in a little-endian word is `XRGB8888`; `ARGB8888` has its alpha in the byte Fairies ignores). On
  commit the bridge copies the damaged rectangles (`damage` in surface coordinates times the buffer scale, `damage_buffer` as is) from the client's buffer
  into its own Fairies buffer, cut to the window geometry, sends one `FM_COMMIT` per rectangle (fairyd merges them) and **releases the `wl_buffer` at once**,
  so a double-buffered client never waits for its buffer. Why a copy and not the client's memory: fairyd names a buffer by path and maps it itself, a memfd
  has no path, and a buffer handed to fairyd could not be released while it is on screen; a full 1024 x 768 frame is 3 MB to copy, well under a millisecond
  at memory speed on the Dell. A zero-copy path (`FM_ATTACH_FD`, which needs fd passing into fairyd) is for later and only if the copy shows in
  `/tmp/fairyd.stat` and the bridge's own statistics file.
* **Memory, and why the classic compositor crash cannot happen here.** On Linux a client can shrink its pool after the compositor mapped it, and the
  compositor takes a `SIGBUS` when it reads the vanished pages, so every Linux compositor guards its reads. Here the `mmap` of a tmpfs file maps every page
  at once with a reference and refuses a range beyond the file's end, and a later truncation leaves the mapping's pages in place: the bridge checks
  `fstat` at `create_pool` and `resize`, maps, and is done. The price is that a sparse file costs its whole size at the bridge's `mmap`, so pools are capped
  (256 MiB each, 512 MiB per client: errors `invalid_fd`/`no_memory`). `wl_shm_pool.resize` (GTK sent seven) is an `munmap` and a new `mmap`.
* **Frame callbacks** are answered when the copy has gone to fairyd, at the next tick of the bridge's 60 Hz clock, and held while the Fairies window is
  minimized (the client stops drawing, as on other compositors; `xdg_toplevel`'s `suspended` state says so to clients that bind version 6).
  `wp_presentation` comes with Mesa (W3), as a convenience: Mesa works without it.
* **Sizes.** In Wayland the compositor suggests and the client decides; in Fairies the server decides and the client follows. The bridge lets the Fairies
  content size follow the client's window geometry: `FE_CONFIGURE` (the user dragged a frame, or maximized) becomes `xdg_toplevel.configure` with the size
  and the states (`activated`, `maximized`, `resizing` while a drag lasts), one configure in flight at a time and newer sizes coalesced; when the client
  commits another size (its minimum, a fixed-size dialog) the bridge resizes the Fairies window to it (`FM_MOVE` with the size) and re-attaches its buffer.
  `set_min_size` is `FM_SET_MINSIZE`, sent only when it changes (GTK repeats it every frame). `set_maximized` and `set_minimized` are `FM_SET_STATE`;
  `set_fullscreen` needs a runtime fullscreen state in Fairies (W4, for games). Positions are fairyd's, as in Wayland, where a client has no say.
* **Decorations.** The bridge offers both decoration protocols and prefers server-side: `org_kde_kwin_server_decoration_manager` with the default mode
  "server" (measured: GTK 3 takes it) and `zxdg_decoration_manager_v1` answering `server_side` (Qt and SDL use it). Those windows get HakureiDE's frame,
  title and buttons from fairyd, and their close button is `xdg_toplevel.close`. A client that negotiates nothing gets no frame, which is the Wayland
  default (Mesa's demos, whose libdecor falls back to none: measured), and Alt+drag still moves it; the rootful Xwayland window, which negotiates nothing either
  (measured), is worth a Fairies frame by its app id `org.freedesktop.Xwayland`. A client that insists on drawing its own gets `FW_NO_DECOR`, and its
  `xdg_toplevel.move` and `resize` become two new Fairies requests, `FM_BEGIN_MOVE` and `FM_BEGIN_RESIZE` with the edges (fairyd's `wm.c` already drags frames;
  the requests start the same drag from a client's own title bar, with the serial of the press checked by the bridge). **Measured, that is most GTK 4
  programs**: a plain GTK 4 window takes the server-side mode, but `gtk4-demo` and `gtk4-widget-factory`, which have header bars as GNOME's programs do, ask
  the KDE protocol for client mode; Qt (with `zxdg_decoration_manager_v1`) and SDL ask for server-side ones, GTK 3 too.
* **Alpha.** Fairies has none. The bridge cuts each buffer to its window geometry and draws the inside as opaque: measured above, that is right for every
  pixel of a GTK 3 window with server-side decorations and wrong for 40 corner pixels of one with its own, and it drops the shadows, which a window
  manager with frames does not want anyway. Clients without a window geometry (SDL, Mesa, Xwayland) are shown whole, and an `ARGB8888` buffer whose alpha is
  garbage (common in games) is shown as the game meant it. Alpha windows in fairyd (`FW_ALPHA`, blended in `comp.c`) are for later, if GTK 4's rounded
  corners or translucent terminals are wanted (decision 3).
* **Scale.** `wl_output.scale` is `fairy_scale()`, and every surface is told which output it is on (`wl_surface.enter`; `preferred_buffer_scale` for
  version 6). A surface whose buffer scale equals the ui scale gets an `FW_HIDPI` window and is copied pixel for pixel; a buffer at scale 1 gets a plain
  window that fairyd enlarges, as for the native programs that opt out of hi-dpi; any other combination is scaled by the copy (nearest neighbour). Fairies'
  scales are integers, but **the bridge offers `wp_fractional_scale_manager_v1` announcing the whole scale (N x 120) together with `wp_viewporter`**: measured
  at scale 2, GTK 4 draws sharp at twice the size only then (720 x 320 for a 360 x 160 window, with the viewport's destination the logical size), and stays at
  1x without it, where Qt and GTK 3 take the integer `wl_output.scale`. A surface whose viewport destination is its logical size and whose buffer is N times
  that is copied pixel for pixel into an `FW_HIDPI` window.

### Popups and menus

The bridge places a popup itself, from its positioner as xdg-shell describes it: the anchor point on the anchor rectangle, the popup on the side the
gravity names, the offset added, then for each axis the adjustments the client allows, in the specification's order (flip, slide, resize), against the work
area (`fairy_work_area`) in the parent's coordinates. It sends `xdg_popup.configure` with the result relative to the parent's window geometry, then
makes an `FW_POPUP` window at the screen position (the parent's content origin, which `FeCreated` and `fairy_window_geometry` give, plus the offset),
cut to the popup's own window geometry (GTK's menus carry a 6-pixel shadow). fairyd closes popups when the user clicks elsewhere: that `FE_CLOSE` is
`popup_done` for the popup and every popup above it, topmost first. While a grab lasts, fairyd keeps the keyboard focus on the toplevel's window (popups
never take it), and the bridge moves the Wayland keyboard focus to the topmost grabbing popup and back. Submenus are popups whose parent is a popup;
`reposition` (version 3) is answered with `repositioned`. Tooltips are popups without a grab.

### Input

* **Keys.** Fairies' codes are PS/2 set-1 codes, and Linux's evdev codes (the numbers `wl_keyboard.key` carries) are the same numbers for every key
  without the `0x80` bit (1 to 88: Esc, the rows, the keypad, F1 to F12; 86 is the 102nd key). The E0 keys go through a table of 18: keypad Enter 96,
  right Ctrl 97, keypad `/` 98, right Alt 100, Home 102, Up 103, Page Up 104, Left 105, Right 106, End 107, Down 108, Page Down 109, Insert 110, Delete 111,
  left and right Super 125 and 126, Menu 127, Power 116. Releases are there (`down` 0); Fairies' repeats (`down` 2) are dropped, because Wayland clients
  repeat by themselves from `wl_keyboard.repeat_info`, which says what the kernel does for the USB keyboards the Dell has: a 500 ms delay, then one every
  33 ms (`keyboard.c`), so rate 30 and delay 500.
* **The keymap** is the hand-written US one above, written once into a file in `XDG_RUNTIME_DIR` and handed to each keyboard as a read-only descriptor
  (clients of version 7 and later map it privately). The bridge does not compile it: it keeps the modifier masks itself, from the keys held (Shift 1,
  Control 4, Alt 8 as Mod1, Super 64 as Mod4) and the locks toggled (Caps Lock 2, Num Lock 16 as Mod2), and sends `modifiers` when they change and on every
  `enter`, with the keys already held. Other layouts are other files of the same kind, checked against the distribution's the way `--check-keymap` does;
  Fairies itself is US-only (`fairy_key_char`), so that waits for Fairies (decision 8).
* **Pointer.** `FP_ENTER`, `FP_LEAVE` and motion are `wl_pointer` events in surface coordinates (the content position plus the window geometry's offset,
  as 24.8 fixed point); the three buttons are `BTN_LEFT` (0x110), `BTN_RIGHT` (0x111) and `BTN_MIDDLE` (0x112); a wheel notch is `axis` 10 with
  `axis_discrete` 1 (versions 5 to 7) or `axis_value120` 120 (8 and later), `axis_source` wheel and a `frame` after each group. Within a window with
  subsurfaces the bridge finds the surface under the pointer from their input regions. The serial of every press is kept to check the requests that need
  one (`xdg_popup.grab`, `move`, `resize`, `set_selection`).
* **Cursors.** `wp_cursor_shape_manager_v1` maps straight onto Fairies' shapes: default to `FC_ARROW`, text to `FC_TEXT`, pointer to `FC_HAND`, wait and
  progress to `FC_BUSY`, the four resize pairs to `FC_RESIZE_*`, move and grabbing to `FC_MOVE`, crosshair to `FC_CROSS`. **But no measured client binds it**
  (GTK 3.24, GTK 4.14, Qt 6.4, SDL 2.30, Xwayland 23.2: later releases of GTK, Qt and SDL 3 do): all of them set images with `wl_pointer.set_cursor` (24 x 24
  from the theme, 48 x 48 at scale 2, xterm's 9 x 16 I-beam through Xwayland). A cursor image is the arrow until Fairies can show one, so
  `FM_SET_CURSOR_IMAGE` (a small ARGB image and its hot spot) moves from W8 to W2; a null surface (Xwayland and SDL hide the pointer that way: measured) is
  `FC_NONE` from the start.
* **Not offered:** text input (no input method exists; Japanese input is a round of its own; measured, GTK 3, GTK 4 and SDL type the same with or without
  it), touch, tablets, pointer gestures; the relative pointer and pointer constraints come with SDL (W4), built on `fairy_warp_pointer` (SDL's relative mode
  asks for both and a persistent pointer lock: measured).

### The clipboard, both ways

* **Between Wayland clients** the bridge only forwards: when the focused client pastes, it gets a `wl_data_offer` with the source's types, and its
  `receive(type, fd)` becomes `send(type, fd)` to the source, so the data goes from client to client through the receiver's pipe, any type, any size. The
  new selection is offered to the client that has the keyboard focus whenever the focus moves, and the old source gets `cancelled` (measured: GTK keeps
  pasting its own text until it does). `set_selection` needs the serial of a recent input event of that client.
* **From Wayland to the native side:** when a client sets a selection with a text type, the bridge reads it at once (`text/plain;charset=utf-8` first)
  and gives it to `fairy_clipboard_set`. Reading at once also keeps the text alive after the source exits, as a clipboard manager would.
* **From the native side to Wayland:** Fairies has no event for a change of its clipboard, so the bridge asks (`fairy_clipboard_request`) whenever one of
  its windows gains the focus and, if the text differs from the last it knows, offers it to the focused client as `text/plain;charset=utf-8`,
  `text/plain`, `UTF8_STRING`, `TEXT` and `STRING`.
* **For Fairies:** the 1024-byte limit of `FmClipboard` cuts longer texts, and asking on every focus change is a workaround; a larger clipboard (a shared
  file, the way window buffers travel) and an `FE_CLIPBOARD_CHANGED` event for subscribers fix both (W2). The primary selection (middle-click paste) and
  drag and drop between Wayland clients come in W8; drag and drop to and from native programs is not in this plan.

### Many clients, and a client that misbehaves

* Each client is a socket in the loop and a set of objects; one client's windows are independent of another's. Limits per client: 65 536 objects, 32
  Fairies windows (fairyd's 128 are for the whole desktop), the pool sizes above, 4 MiB of events waiting to be read.
* **A protocol error** (an unknown object, a bad opcode or argument, a buffer outside its pool, a bad descriptor, a stride that does not fit) is
  `wl_display.error` and the end of the connection; the client's windows go with it and its selection is kept as text if it was read. A client that does not
  read its socket fills its 4 MiB and is disconnected; nothing ever blocks on a client. A client that does not answer `xdg_wm_base.ping` within 5 s gets
  "(not responding)" in its title, and the close button then offers to end it, as the Spell Manager does.
* A client that dies is a socket at end of file: everything it had goes. If the bridge itself dies, its clients lose their connection and end (as on Linux
  when the compositor goes); `hakurei-session` starts it once more.

### Xwayland (X11 programs)

Xwayland is an X server that is a Wayland client: it shows X programs by making Wayland surfaces of their windows. There are two ways to run it.

* **Rootful** (`Xwayland :0 -geometry 1024x768` and the like): the whole X screen is one `xdg_toplevel`, and the X programs run inside it with the
  distribution's own window manager, or none. The bridge needs nothing beyond what GTK needs (a pointer and keyboard grab for games is the relative
  pointer and constraints of W4). This is the first step (W6): xterm in one window, measured to work against the probe (a typed line reached xterm's `read`),
  and with no clipboard to the rest: rootful Xwayland does not bind `wl_data_device_manager`.
* **Rootless** (`-rootless`, every X window its own Wayland surface): the compositor is also the X window manager. The bridge connects to Xwayland as an X11
  client (a descriptor passed with `-wm`), takes `SubstructureRedirect` on the root, and makes every X toplevel a Fairies window by pairing the X window with
  its `wl_surface` (the `WL_SURFACE_SERIAL` client message with `xwayland_shell_v1`, or the older `WL_SURFACE_ID`). It reads the ICCCM and EWMH properties
  that matter (`WM_NAME`/`_NET_WM_NAME`, `WM_CLASS`, `WM_NORMAL_HINTS`, `WM_TRANSIENT_FOR`, `WM_PROTOCOLS` with `WM_DELETE_WINDOW`, `_NET_WM_WINDOW_TYPE` for
  menus and tooltips, `_NET_WM_STATE` for fullscreen and maximized) and bridges the X selections (`CLIPBOARD`, `PRIMARY`, with `INCR` transfers) with the
  Wayland ones. All of it is written from the X Window System protocol, the ICCCM and the EWMH specifications (public documents of X.Org and
  freedesktop.org): an X11 client of about 2 000 lines (W7). Until then there is no clipboard between X programs and the rest. Measured: rootless Xwayland
  without a window manager makes the xterm's `wl_surface` and never commits to it.
* **What Xwayland asks of the system** (measured with Xwayland 23.2.6 under the census, and from its manual page): it compiles keymaps by running `xkbcomp`
  (it took the hand-written keymap, with warnings only); its 59 system calls are all in the Linux table. **Its listening socket is best made by the bridge and
  handed over with `-listenfd`** (that is how the probe starts it; the bridge makes `/tmp/.X11-unix` with mode 1777 or uses the abstract `@/tmp/.X11-unix/XN`,
  which Xlib tries first), and it is best started with a socketpair in `WAYLAND_SOCKET`, so the bridge knows which client is Xwayland (only Xwayland may bind
  `xwayland_shell_v1`); without a GPU it draws into `wl_shm` buffers (glamor falls back to software, as its log says). **The MIT-SHM extension** uses System V
  shared memory, which the Linux personality lacks: measured, glxgears makes `shmget`, `shmat` and `shmctl` once and Xwayland `shmat`, `shmctl` and `shmdt`,
  the only missing calls of the whole X stack besides xterm's `setfsuid`/`setfsgid`. W6 starts Xwayland with `-extension MIT-SHM` (measured: glxgears then
  makes no missing call and runs at about 60 % of its speed, 257 to 297 frames a second against 455 to 462 here), and SysV shared memory (about 300 lines in
  `kernel/linux`) is worth its round once X programs matter.
* **OpenGL for X programs** (glxgears): with no GPU, the X program's own Mesa renders with llvmpipe and puts the image into its window (GLX's software
  path), so it needs nothing from the bridge (measured).

### OpenGL through Mesa's llvmpipe

Measured above: Mesa asks only for `wl_compositor` and `wl_shm`, double-buffers in two memfds and waits for frame callbacks; the bridge has nothing
special to do. **More depends on it than OpenGL programs** (measured): GTK 4 draws with OpenGL by default (or software with `GSK_RENDERER=cairo`), and SDL 2
presents through EGL even with its software renderer and its window surface, so W3 comes before SDL and before GTK 4 programs. What the system must give it: executable memory for LLVM's code (`mmap`/`mprotect` with `PROT_EXEC`, which `uvm.c` honours: NX is set only
without it), one thread per processor (`sched_getaffinity` says 1 today and 4 after SMP's phase D; `LP_NUM_THREADS` overrides), the memfds, and 220 MiB of
libraries, which belong on the OUTSIDEWORLD volume rather than in RAM (the Dell's 7.7 GiB could hold them in the RAM root too, within tmpfs's half of RAM).
**Speed:** `GL_RENDERER` says "256 bits" in WSL because llvmpipe uses AVX2 there; TouhouOS keeps `OSXSAVE` off and saves FXSAVE state only, so LLVM and
Mesa will find no AVX and pick their 128-bit paths. Measured with `LP_NATIVE_VECTOR_WIDTH=128`, which makes llvmpipe do the same in WSL: the renderer string
says "128 bits", and glxgears through Xwayland runs no slower: 494 to 504 frames a second against 364 to 481 at 256 bits in its 300 x 300 window, and at
1200 x 900 240 to 349 against 247 to 257 (the PC was busy with other agents' jobs, hence the spread). glxgears' cost is not in the vector width; a program
heavy with textures and shaders may differ (not measured). So AVX is not a prerequisite for anything in this plan. XSAVE support in the
kernel (`XCR0` on every processor, a per-task XSAVE area, the extended state in a Linux signal frame with its magic numbers, `AT_HWCAP2` and
`AT_MINSIGSTKSZ` to match) is a kernel round of its own that helps every AVX program; it is not needed for anything to work. Lavapipe (Vulkan) presents
through `wl_shm` the same way and is not in this plan. GTK 4's renderer, Qt Quick and SDL's renderer sit on Mesa, so W3 comes before W4, W5 and W8.

### What is missing, by where the code lives

| where | what | phase |
|---|---|---|
| native ABI and libc | `sendmsg` and `recvmsg` with `SCM_RIGHTS` and `MSG_CMSG_CLOEXEC` (the kernel's `unix_send_msg`/`unix_recv_msg` carry the files already; the native `struct msghdr` and `struct cmsghdr` can have Linux's layout, so `kernel/linux/net.c`'s parsing serves both; POSIX names the same members); the native `poll` above 64 descriptors, or a native `epoll` over the existing `kernel/fs/epoll.c` | W0 |
| init or login, `hakurei-session` | `/run/user/UID` (`0700`, the user's, gone at logout); the environment (`XDG_RUNTIME_DIR`, `WAYLAND_DISPLAY`, `XDG_SESSION_TYPE`; later `DISPLAY`, `SDL_VIDEODRIVER=wayland`); starting the bridge after fairyd | W0, W1 |
| Fairies (fairyd, libfairy) | `FM_BEGIN_MOVE`/`FM_BEGIN_RESIZE` (client-side decorations); a runtime fullscreen state; a larger clipboard and `FE_CLIPBOARD_CHANGED`; cursor images (`FM_SET_CURSOR_IMAGE`); later and optional `FW_ALPHA` and `FM_ATTACH_FD` | W2, W4, W8 |
| the Linux personality | nothing for GTK 3, GTK 4, Qt 6, SDL 2, Mesa and Xwayland (measured: every system call each makes is in the table); xterm's `setfsuid` and `setfsgid` (it carries on without them; they belong to the Linux credential code). SysV shared memory for MIT-SHM (W6, measured: the only calls an X OpenGL program misses; `-extension MIT-SHM` avoids them at about 60 % of the speed); optional, each with a differential test against WSL: `mremap` of shared mappings (Linux grows and moves them; no measured client does it), enforced memfd seals, `MFD_NOEXEC_SEAL`/`MFD_EXEC` (Linux 6.3; today `EINVAL`, as on older kernels), `inotify` (GLib falls back; not called in these runs) | W6, later |
| the kernel, for speed | XSAVE/AVX state per task (llvmpipe at 256 bits) | after W3, if wanted |
| the Linux root | a GUI profile of `tools/make-linux-root.py`: libwayland, libxkbcommon, GTK 3 and its 67 libraries, fonts with a fontconfig cache, the Adwaita icons, compiled GSettings schemas, the gdk-pixbuf loaders' cache (about 60 MB); Mesa (220 MiB) for the OUTSIDEWORLD volume; later SDL, Qt with `qt6-wayland`, Xwayland, xkbcomp, xterm, which this PC does not have (decision 4) | W0, W3, W4-W6 |

## Phases

Each phase is done when its tests pass in QEMU (`tests/case_wayland.py`, prefix `wayland_`) with the whole suite still passing, and is then tried on the
Dell. A size is in agent rounds (one agent, one brief, about a working day). **The test clients:** (1) a static glibc program of our own that speaks the
wire format directly, with no libwayland (`tests/linux/src/wl_raw.c`, built in WSL like the other Linux test programs): it binds the core globals, opens a
200 x 120 window with a known pattern, and prints every event it gets in a stable form (the globals, the formats, the keymap's size and first line, the
configure sizes and states, key codes, pointer events, close), so its output can be pinned against the probe in WSL and compared with the bridge in the
guest, as the oracle tests of COMPAT.md do; (2) the probe's own ctypes clients (`--as-client gtk3`, `egl`) run by the real Python 3.12 inside the guest
over the distribution's libwayland-client, GTK 3 and Mesa, which makes the distribution's own libwayland the judge of the bridge's wire format, and with
`WAYLAND_DEBUG=1` it prints every message as the client understood it.

| phase | what | done in QEMU when | on the Dell | size |
|---|---|---|---|---|
| **W0** the ground | native `sendmsg`/`recvmsg` with descriptors and the libc wrappers; the native `poll` limit (or native `epoll`); `/run/user/UID` and the environment in the session; the GUI profile of `make-linux-root.py` (GTK 3, about 60 MB) | `native_fd_passing`: a native program passes a tmpfs descriptor over a socketpair and both sides map the same page and see each other's writes; `MSG_CMSG_CLOEXEC` honoured; `poll` of 200 descriptors; a session shows `XDG_RUNTIME_DIR=/run/user/1000` with mode `0700` and the user as owner, gone after logout; the GUI root unpacks and `ldd` of `libgtk-3.so.0` finds every library in the guest | the on-device check with the session's new environment | 1 |
| **W1** the bridge | the wire and the objects; `wl_compositor`, `wl_surface`, `wl_region`, `wl_shm` and pools and buffers, `wl_output`, `wl_seat` with `wl_pointer` and `wl_keyboard` (the keymap, the code table, the modifiers, repeat info), `xdg_wm_base`/`xdg_surface`/`xdg_toplevel`, both decoration protocols; toplevels as Fairies windows (copy, damage, frame callbacks, sizes, states, close); the errors and the limits | `wayland_raw_window`: `wl_raw`'s window is on the screen with its pattern (pixels read through `Qemu.pixel`) and a Fairies frame titled as it asked; keys typed with QEMU's `sendkey` arrive with the right evdev codes and modifiers; a click lands at the right surface coordinates; resizing the frame gives a configure with the new size; the close button ends the program; its output equals the stored one made against the probe; `wayland_two_clients` (two windows, focus moves between them); `wayland_bad_client` (a bad object id, a buffer outside its pool, a 1 GiB sparse pool, a client that never reads: each disconnected with the right error, the bridge alive, its memory back) | `wl_raw` at the Dell's resolution, typed to on the USB keyboard; the copy's cost per frame in the bridge's statistics file and `/tmp/fairyd.stat` | 2 |
| **W2** GTK 3 | positioners and `xdg_popup` with grabs; `wl_data_device` and the clipboard both ways; subsurfaces; the scale (`FW_HIDPI`, `wl_surface.enter`, `preferred_buffer_scale`); `wp_cursor_shape_manager_v1`, `zxdg_output_manager_v1`, `xdg_activation_v1`; the Fairies changes: `FM_BEGIN_MOVE`/`RESIZE`, the larger clipboard and its event, `FM_SET_CURSOR_IMAGE` (every measured toolkit sets cursor images) | `wayland_gtk3_window`: the probe's GTK client in the guest: the window has Fairies' frame and the label's pixels; typed text arrives (its `ENTRY-TEXT` line); Ctrl+C in GTK puts the text on the Fairies clipboard (read with a native tool) and a text copied in the terminal pastes into GTK; a right click opens the menu at the click as a popup and a click elsewhere closes it; at `ui.scale=2` the window is `FW_HIDPI` with buffers twice the size; the close button ends it with status 0 | a GTK window from the root on the Dell; copy between the terminal and GTK; the ui scale on the owner's monitor | 2 |
| **W3** Mesa | the GUI root with Mesa (on the OUTSIDEWORLD volume, or a 300 MB RAM root); the probe's EGL client given an `xdg_toplevel`; `wp_presentation`; whatever the JIT and the threads turn up | `wayland_mesa_llvmpipe`: the EGL client prints a renderer string with `llvmpipe` and `128 bits`, its window shows the clear colour, 300 frames run and the frame callbacks pace them at 60 Hz or less | frames per second of the EGL client on the i5-7500, with `smp=off` and (after SMP phase D) with four cores | 1 |
| **W4** SDL 2 and 3 | after W3 (SDL presents through EGL in every mode: measured); relative pointer and pointer constraints over `fairy_warp_pointer`; `wp_viewporter`; idle inhibit (the screen lock waits); a runtime fullscreen state in Fairies (SDL 2 picks Wayland by itself: no session variable needed) | `wayland_sdl`: an SDL program of our own (C, built in WSL against the distribution's SDL) draws through its renderer, reads keys and the mouse, goes fullscreen and back, grabs the mouse in relative mode | an SDL game from the distribution on the Dell's screen | 1-2 |
| **W5** Qt 6 | measured: nothing Qt Widgets asks for is beyond W1 and W2 (`zxdg_decoration_manager_v1`, popups, the data device, xdg-output with `wl_output.done` after it); the root grows by Qt and its Wayland plugin | `wayland_qt`: the probe's Qt client in the guest: server-side decorations, typing, the context menu, the clipboard | a Qt program on the Dell | 0.5-1 |
| **W6** Xwayland, rootful | starting Xwayland with `-listenfd` (measured to work, as the probe starts it) and `WAYLAND_SOCKET`; `DISPLAY` in the session; `-extension MIT-SHM` (measured: no missing call, 60 % of the speed) or SysV shared memory in the Linux personality; a Fairies frame for its window, which negotiates no decorations | `wayland_xwayland_xterm`: xterm in the X screen's window, typed to (its `read` gets the line, as against the probe), output read back; `glxgears` through llvmpipe draws frames | xterm on the Dell | 1 |
| **W7** Xwayland, rootless | the X window manager in the bridge; `xwayland_shell_v1`; the X selections bridged | `wayland_xwm`: two xterms as two Fairies windows with their titles, closed with the close button (`WM_DELETE_WINDOW`), text copied from xterm pasted into GTK and back | X programs on the Dell's desktop beside native ones | 2-3 |
| **W8** GTK 4 and the rest | after W3 (GTK 4 draws through EGL; `GSK_RENDERER=cairo` before it); client-side decorations with move and resize (measured: GTK 4's header-bar programs ask for them); fractional scaling announcing the whole scale, with `wp_viewporter` (sharp at scale 2: measured); the primary selection; drag and drop between Wayland clients; `FW_ALPHA` if decided | `wayland_gtk4`: `gtk4-demo` moved and resized by its own header bar; the probe's GTK 4 client typing and pasting; middle-click paste; a drag from one GTK window to another | a GTK 4 program on the Dell | 2 |

**Size:** 12 to 15 agent rounds in all (13 to 16 before the measurements of Qt and Xwayland showed those two phases smaller). GTK 3 programs work after W2 (five rounds), OpenGL ES programs after W3 (six); that much is COMPAT.md's L4 as
written (its sound half, ALSA over `/dev/audio`, is a separate piece). The packages W4 to W8 test against are on the PC since 2026-12-08 (decision 4, the
owner's yes; nothing more is installed without another), and the probe has measured each of them: see "GTK 4, Qt 6, SDL 2 and Xwayland" above.

**How it fits SMP's phases.** The bridge is a user program, and nothing in it needs more than one processor; nothing in SMP's phases needs the bridge.
The kernel part of W0 (native `sendmsg` and `recvmsg`) is small and lives beside the socket code that SMP's phase D splits Giant in ("pipes and sockets"),
so W0 should land before D starts, or the two agents merge with care; W0's other parts and W1 to W3 can run beside SMP's phases A to C now. Mesa's
llvmpipe is a natural load for SMP: its threads, futexes and JIT code on four cores make W3's Dell measurement worth repeating after SMP's phase D, and a
GTK or llvmpipe program is a good addition to `smp_stress`.

## Risks, and how each is kept small

| risk | how it would show | what keeps it small |
|---|---|---|
| A detail of the protocol wrong (an event missing, out of order, in a wrong version) | a toolkit that hangs, warns or crashes | the probe as the model of what a working session looks like; the distribution's own libwayland-client in the guest as the judge (`WAYLAND_DEBUG=1`); `wl_raw`'s stored output; the core tables pinned against libwayland's |
| GTK's popups, menus and focus are subtle | a menu at the wrong place, a menu that does not close, keys going to the wrong surface | the measured positioner of the probe as a test vector; fairyd's own popup rules (`FE_CLOSE` on outside clicks) underneath |
| A client with a huge pool | the bridge's memory gone (mappings are made at once here) | the caps per pool and per client, checked before `mmap`; `wayland_bad_client` |
| The copy too slow at 2560 x 1440 (four times the pixels) | high frame times in the bridge's statistics | damage-limited copies (a caret blink is a few hundred pixels); `FM_ATTACH_FD` (zero-copy) only if measured necessary |
| Keyboard layouts other than US | wrong characters for a user who has another keyboard | US only, as Fairies; a layout is a data file checked against the distribution's with `--check-keymap` |
| Toolkits move on (newer protocol versions, new required globals) | a new GTK or Qt refuses to start | the bridge offers the versions of current libwayland and xdg-shell; the probe is rerun for every new distribution and toolkit, and it names what a client binds and needs |
| The GUI libraries are big (Mesa 220 MiB) | a RAM root that crowds out programs | GTK 3 in RAM (60 MB), Mesa on the OUTSIDEWORLD volume (phase 4; on the Dell phase 5); the RAM root as a stopgap within tmpfs's half of RAM |
| SDL and GTK 4 need OpenGL even for ordinary drawing (measured: SDL 2 in every mode, GTK 4 by default) | their programs fail before W3 | W3 before W4 and W8; `GSK_RENDERER=cairo` for GTK 4 until then |
| Xwayland's window manager is big and full of ICCCM corners | X programs with wrong titles, sizes or focus | rootful first (no window manager of ours); rootless only after it, from the ICCCM and EWMH specifications, one property at a time |
| Another user's program reaching the bridge | windows or clipboard of one user seen by another | the socket in the user's `0700` directory; `getpeercred` checked; only the focused client receives selections |
| A bridge crash | every Wayland window of the session gone | the session restarts the bridge once; protocol errors end the client, never the bridge; `wayland_bad_client` |

## Decisions for the owner

1. **Buffers copied, not shared** (recommended to start: simple, releases at once, fairyd unchanged), or zero-copy through a new fd-passing request in
   Fairies (later, if the copy shows in the measurements).
2. **Decorations:** HakureiDE's frames for every client that agrees (recommended: GTK 3, Qt and SDL all ask for them, so Linux windows look like the
   desktop's own), the Wayland default (none) for clients that negotiate nothing, and the client's own for GTK 4 with two new Fairies requests to move and
   resize; or client-side decorations everywhere (simpler for the bridge, but every toolkit then looks different and needs alpha for its shadows).
3. **Alpha:** cut to the window geometry and opaque (recommended: measured, 40 corner pixels wrong in a GTK 3 window with its own decorations, none with
   Fairies' frames), or alpha windows in fairyd now (rounded corners and shadows of GTK 4, translucent terminals; blending costs CPU in `comp.c`).
4. **Packages for the tests that this PC lacks** (decided on 2026-12-08: the owner said yes, and the lead installed GTK 4, Qt 6 with its Wayland plugin,
   SDL 2, Xwayland, xterm and mesa-utils into WSL; nothing more without a fresh yes): may an agent install into WSL (or download into `build/`, as test
   inputs, never into the tree) SDL 2 and 3, Qt 6 with `qt6-wayland`, GTK 4, Xwayland, `x11-xkb-utils`, xterm and `mesa-utils`?
5. **The protocol tables:** written by hand from the documentation, as the probe's are (recommended: about a hundred lines; the core pinned against
   libwayland's exported tables), or the protocol XML files (MIT-licensed specification text) committed with a generator of our own.
6. **When to start:** W0 to W2 now, beside SMP's phases A to C (recommended: the bridge is user space; W0's socket calls before SMP's phase D), or after
   SMP.
7. **Name and voice:** `wayland-bridge` (descriptive, as THEMING.md wants module names) with the log tag **Parsee** (Parsee Mizuhashi, the bridge
   princess, who keeps watch over a bridge between two worlds: "Parsee: a window from the Outside World crossed the bridge (gtk3-demo, 360x160)",
   "... was turned back at the bridge: xdg_surface@14 never acknowledged its configure"), or another.
8. **Keyboard layouts:** US only, as Fairies, until Fairies itself learns layouts (recommended), or keymaps for other layouts in the bridge earlier.

## Not in this plan

A GPU (DRM/KMS, render nodes, dmabuf, `wl_drm`, Vulkan on hardware), input methods, touch and tablets, screen capture and the desktop portals, more than one
screen, fractional scaling, colour management and HDR, a session D-Bus (not needed: measured), drag and drop between Wayland and native programs, Kappa or
any native program as a Wayland client, sound (ALSA over `/dev/audio` is L4's other half).

## State

The lead decided on 2026-12-08: choices 1, 2, 3, 5, 7 and 8 as recommended (copied buffers, HakureiDE's frames, alpha cut and opaque, hand-written protocol
tables, `wayland-bridge` with the log tag Parsee, US keyboard only); choice 4 (packages for the tests) the owner approved the same day, and the lead
installed them. The probe exists (`tools/wayland-probe.py` and `tools/wayland-probe-shim.c`; the numbers above come from it, run in WSL through
`tools/wslcap.py`), with clients for GTK 3 and 4, Qt 6, SDL 2, Xwayland (rootful, rootless, glxgears) and EGL; rerun it for every new distribution or
toolkit. Phases W0, W1 (the bridge) and W2 (GTK 3 in full) are below.

### State: W0, the ground (2026-12-08, branch `agent/wayland-w0`)

* **Descriptor passing for native programs.** System calls 125 (`sendmsg`) and 126 (`recvmsg`) are the Linux personality's own handlers, registered for the
  native numbers in `kernel/linux/net.c` (the way `l3.c` registers the native `mknod`), not a copy: the native `struct msghdr`, `struct cmsghdr`, `struct iovec`
  (new `<sys/uio.h>`) and `struct ucred` in `<sys/socket.h>` have Linux's layout, `SCM_RIGHTS`, `SCM_CREDENTIALS`, `SO_PASSCRED`, `MSG_CTRUNC` and
  `MSG_CMSG_CLOEXEC` Linux's values (`shared/netabi.h`), and the C library has POSIX's `CMSG_*` macros. What the personalities do differently is decided further
  down by the caller's ABI, as before (NETWORK.md, "Using it").
* **`poll` beyond 64 descriptors, and `ppoll`.** The Linux personality's code for a poll vector moved to `kernel/fs/pollq.c` (`pollq_poll_user`) and serves both
  personalities: up to `RLIMIT_NOFILE` entries (1024 by default, 4096 at most) where the native call stopped at 64; a negative descriptor stays `POLLNVAL` for a
  native program and is ignored for a Linux one, as each always had it. The native `ppoll` (128) takes a `struct timespec` time limit (not written back, as POSIX
  has it) and a signal mask for the wait, kept the way `sigsuspend` keeps one (`Task.saved_mask`: a handler that runs returns to the old mask, and without one the
  old mask is back when the call returns).
* **The session's run-time directory.** `user/libc/src/rundir.c` (libgap: `gap_rundir_make`, `gap_rundir_release`, `gap_rundir_sweep`, `gap_session_env`):
  whoever starts a session makes `/run/user/UID` as root before becoming the user (`init` for the console and the desktop, `login` for the text door, `sshd`'s
  session child), mode `0700`, owned by the user, in `/run/user` (root's, `0755`); a file or link in its place is replaced, a second session of the same user
  keeps the directory and its contents. It goes when the session's user has no process left: `init` after `send_home` (which ends the resident's processes; it
  waits up to two seconds for them to go, zombies do not count), `sshd` after the connection, and after the text door, whose user `init` does not know, a sweep
  of every user without a process. Root's `/run/user/0` stays (init is root's). The variables: `XDG_RUNTIME_DIR` (only when the directory is there and the user's),
  `XDG_SESSION_TYPE=wayland` and `WAYLAND_DISPLAY=wayland-0` in the desktop session, `XDG_SESSION_TYPE=tty` and no `WAYLAND_DISPLAY` on the console, at the text
  door and over ssh. Everything the desktop starts (the panel, a terminal, a shell in it) inherits them; nothing in `hakurei-session`, `hakurei-shell` or
  `gapterm` rebuilds the environment. Until the bridge exists a GTK program in the desktop finds no socket and says "cannot open display", as it would on Linux.
* **The GUI root.** `tools/make-linux-root.py --gui` adds GTK 3 to the default root: `gtk-query-settings` (a GTK program that opens the display and prints the
  settings) and every library `ldd` names for it, gdk-pixbuf's loaders without the SVG one (librsvg), the DejaVu fonts with fontconfig's configuration, the
  GSettings schemas, the XKB data, the Adwaita and hicolor icon themes and the C.UTF-8 locale: `linux-root-gui.tar`, 1 397 files, 68.3 MB (25.6 MB of it data).
  `--mesa` adds GLVND's `libEGL`, its vendor file, `libEGL_mesa` with what `ldd` names for it and the software driver's names (`linux-root-mesa.tar`, or with
  `--gui` `linux-root-gui-mesa.tar`): built once at 14:12, `linux-root-gui-mesa.tar` has 1 454 files and 294 MB (GLVND's `libEGL`, `libGL` and `libGLESv2`,
  `libEGL_mesa`, `libGLX_mesa`, libgallium 41.5 MiB, libLLVM 137 MiB, the DRI loader `libdril_dri.so` with the software driver's names, the vendor file,
  drirc); it is for W3 and not tried in QEMU yet. Nothing was installed on the PC for either by this work (the lead's later installs are listed above).
* **Tests** (`python tools/qemu-slot.py --slots 3 -- python tests/run_all.py wayland_`, `tests/case_wayland.py`):
  - `wayland_native_fd_passing`: `user/test/fdpass.c` (in `/ScarletDevilMansion/lib/kernel-tests`), a native program: a tmpfs file passed in `SCM_RIGHTS`
    arrives as a new descriptor of the same file, close-on-exec with `MSG_CMSG_CLOEXEC` and not without; mapped `MAP_SHARED` on both sides it is one page, also
    when a forked child received it and wrote; three descriptors in a message; a short control buffer gives the two that fit and `MSG_CTRUNC`, and the third is
    not left open; a closed descriptor is `EBADF`; `SCM_CREDENTIALS` with `SO_PASSCRED` names the sender; a datagram socketpair carries one too; `poll` over 200
    descriptors, `RLIMIT_NOFILE` entries taken and one more `EINVAL`, a negative descriptor `POLLNVAL`; `ppoll`'s 60 ms limit; `ppoll` with a mask that lets a
    blocked, pending `SIGUSR1` through runs its handler and ends with `EINTR`, after which the old mask is back. The same file built with glibc passes all 35
    checks on the real Linux in WSL (`gcc -D_GNU_SOURCE user/test/fdpass.c`; the negative descriptor and the `sigset_t` are the two places marked `__linux__`),
    so the expectations are Linux's.
  - `tests/host/test_msghdr_abi.py` (host, WSL: `python tools/hosttest.py discover -s tests/host -p "test_msghdr_abi.py"`): `tests/host/msghdr_abi.c` built
    against glibc and against the project's own headers prints the same 41 lines: the sizes and offsets of `struct msghdr`, `cmsghdr`, `iovec` and `ucred`,
    `CMSG_LEN` and `CMSG_SPACE` of 0 to 17 bytes, the constants, and how `CMSG_NXTHDR` walks a buffer of two messages. One handler serves both personalities
    only while this holds.
  - `wayland_session_runtime_dir`: reimu's console session has `/run/user/1000` (`drwx------ reimu`), `XDG_RUNTIME_DIR` and `XDG_SESSION_TYPE=tty` without
    `WAYLAND_DISPLAY`; a file left in it is gone in the next session (the shell's `exit`, init's send_home, the release, a fresh directory).
  - `wayland_text_login_runtime_dir`: marisa through the text door gets `/run/user/1001`; after her `exit` the sweep removes it (her second login finds it empty).
  - `wayland_desktop_session_environment`: in the desktop a terminal opened with Ctrl+Alt+T reports `wayland wayland-0 /run/user/1000 drwx------` through `logger`.
  - `wayland_gtk3_asks_for_a_display` (needs WSL): the GUI root unpacked by `linuxroot`; `gtk-query-settings` with no compositor prints `cannot open display:` and
    ends with status 1, and with `fdpass listen` on `/run/user/0/wayland-0` its first message is `wl_display.get_registry` (object 1, opcode 1, 12 bytes) and it
    gives up the same way when the socket closes, exactly what the same program does on the real Linux in WSL (checked there with a Python listener).
  - **Runs** (QEMU, 2026-12-08, 13:40): the five `wayland_` tests with `login_text`, `autologin_option`, `ssh_login_and_exec` and `ssh_pty_shell` (the session
    code of `init`, `login` and `sshd` changed) and, earlier, `jobctl_shell_console`: 10 tests, none failed; at 14:27 `linux_net_sockets_match_linux` and
    `linux_net_events_match_linux` (the Linux `sendmsg`/`recvmsg` and the poll code that moved, against a real Linux's output): 2 tests, none failed. In the
    guest `gtk-query-settings` without a compositor ended 0.9 s after it started (67 libraries loaded by the distribution's `ld.so`).

### State: W1, the bridge (2026-12-08, branch `agent/wayland-w1`)

* **`wayland-bridge`** (`user/bin/wayland-bridge/`, 2 130 lines of C in six files and a header, plus the generated `keymap.h`; log tag Parsee): one process, one thread, a
  Fairies client and a Wayland server on `$XDG_RUNTIME_DIR/$WAYLAND_DISPLAY` (`wayland-0` when the variable is not set). It does not start when a
  compositor already answers there, removes a stale socket, writes the keymap beside the socket (`wayland-0.keymap`, 9 051 bytes with its zero, mode
  `0400`), and ends on `SIGTERM` or when fairyd goes away, removing both. `poll()` waits on fairyd's connection, the listening socket and every client,
  and at most 16 ms while a surface has frame callbacks waiting.
* **The wire** (`wire.c`, `proto.c`): the interface tables are written by hand, 27 interfaces, one line a request or event with its signature, as the
  probe's. Per client: the object map (ids dense as libwayland makes them, at most 2^20), the descriptors queued in the order they came (at most 64 ahead of
  their messages), an outgoing buffer of at most 1 MiB. Every message is checked before a handler sees it: its size (8 to 4 096 bytes, a multiple of 4),
  the object, the opcode, every argument against the signature (lengths, a string's terminating zero and no zero inside it, nulls only where allowed, new
  ids, objects that exist and are of the kind the handler needs). A broken message is answered with `wl_display.error` (or the interface's own error) and
  the end of the connection; the teardown runs between messages, never inside one, and undoes everything the client made (windows, pools, focus).
  Another user's client is refused (`getpeercred`), and at most 64 clients are connected.
* **Globals**: `wl_compositor` 6, `wl_shm` 1 (`ARGB8888`, `XRGB8888`), `wl_output` 4, `wl_seat` 9, `wl_data_device_manager` 3 (its objects are accepted
  and stay silent until the clipboard phase; GTK takes no input without it), `xdg_wm_base` 6, `zxdg_decoration_manager_v1` 1,
  `org_kde_kwin_server_decoration_manager` 1. Not yet: `wl_subcompositor`, the viewporter and fractional scale, cursor shapes, `zxdg_output_manager_v1`,
  primary selection, text input (W2 and later, as planned).
* **A toplevel is a Fairies window** (`xdg.c`), made when the first buffer arrives after the first configure, with HakureiDE's frame when server-side
  decorations were agreed (KDE's protocol: default mode server; xdg-decoration: the mode the client asks, server-side when it asks none) and without one
  otherwise, Wayland's default. fairyd puts a window without a frame at (0, 0), and its Alt+drag needs a frame, so such a window cannot be moved yet: a
  Fairies matter for W2 together with `FM_BEGIN_MOVE`. The copy: the bounding box of the commit's damage (`damage` times the buffer scale, `damage_buffer`
  as is), cut to the window geometry, made opaque (the top byte cleared), nearest neighbour when the buffer's scale is not the window's; one `FM_COMMIT`;
  `wl_buffer.release` at once. Frame callbacks go out at the next tick of the 60 Hz clock and wait while the window is minimized (fairyd's window list,
  which the bridge subscribes to, says so and gives the windows' positions).
* **Sizes**: fairyd's `FE_CONFIGURE` (a drag of the frame, maximize, focus) becomes `xdg_toplevel.configure` with the size and the states `activated` and
  `maximized`, one in flight at a time, newer ones coalesced and sent when the client acknowledges. A buffer of another size gets the window a new Fairies
  buffer (`fairy_window_resize`); when the client has caught up with every configure and still commits another size (its own choice: the `g` key of
  `wl_raw`, a fixed-size dialog), the window takes it with `FM_MOVE` (the outer position from the window list, the content size: fairyd reads `FmMove`'s
  `w` and `h` as the content size, as kappa's `kwin_move` does, although `fairy.h` calls them the outer size). `set_min_size` is `FM_SET_MINSIZE` when it
  changes; min = max gives a window that cannot be resized; `set_maximized`, `unset_maximized`, `set_minimized` are `FM_SET_STATE`, and the first two are
  answered with a configure, as is `set_fullscreen`, which Fairies cannot do yet (W4). The title is cut to 63 bytes at a character boundary. Popups are
  dismissed at once with `popup_done` (W2 places them). Unmapping (a null buffer) closes the window, and the next commit starts over with a configure.
* **Input** (`seat.c`): keys with their evdev codes (the set-1 code, or the table of 18 for the E0 keys), Fairies' repeats dropped, `repeat_info` 30
  and 500; the modifiers from the bits of every key and pointer event plus Num Lock followed by its key (on at start, as in fairyd), sent after each key
  that changes them and on every `enter`; the pointer in surface coordinates (the window geometry's offset added), the three buttons, the wheel as
  `axis` 10 with `axis_discrete` (5 to 7) or `axis_value120` (8 and later), a `frame` after each event for version 5 and later; a cursor surface gives the
  arrow and a null one hides the pointer (`FC_NONE`), images are W2.
* **Fairies and libfairy are unchanged.** Nothing was missing for W1. Two notes for later: libfairy keeps no decoration sizes from `FeCreated` (not
  needed: `FM_MOVE` takes the content size), and `fairy_window_create` waits for fairyd's answer, up to 10 s when fairyd is out of windows (128):
  the bridge then does not ask again for that window for 10 s.
* **Found on the way, outside the bridge.** (1) **A kernel #GP from an ordinary program**: libwayland sends `msg_controllen` = `CMSG_LEN` of its
  descriptors (20 bytes for one), not `CMSG_SPACE`; `cmsg_collect` (`kernel/linux/net.c`) stepped by the aligned length past the end, `total - off`
  wrapped, and the next header was read from beyond its buffer: `EINVAL` with luck, otherwise a panic in `memcpy` under `msg_send`, which GTK 3's
  first `wl_shm.create_pool` in the guest did. The walk now ends where Linux's `CMSG_NXTHDR` ends it; since W0 the native `sendmsg` is the same
  handler, so `user/test/fdpass.c` checks it from a native program (an `SCM_RIGHTS` with `CMSG_LEN`, 20 times; 37 checks, all pass on the real Linux
  in WSL too). (2) Not changed, noted: `vfs_open` checks a newly created file's own mode for the access the creating `open` asks, so
  `open(O_CREAT|O_WRONLY, 0400)` fails for anyone but root, where POSIX and Linux grant it; the bridge writes its keymap with `0600` and makes it
  `0400` after (it first failed exactly so in reimu's session).
* **When it starts: at login.** `hakurei-session` starts it in a desktop (not the login screen), after fairyd listens and before the shell, when the
  bridge is installed and the Linux root has `libwayland-client.so.0` (`/usr/lib/x86_64-linux-gnu`, `/usr/lib64` or `/usr/lib`); it starts it again
  after a crash (not after it ended by itself because fairyd went away), three times at most, and ends it with the session. Why not on demand: a Wayland program looks for `$WAYLAND_DISPLAY` once, when it
  starts, and falls back or gives up when nobody answers (GTK says "cannot open display"), so the socket must be there before the first program; doing
  that on demand means socket activation (the session listens and hands the socket over at the first connection), more code in the session for little:
  the idle bridge is one sleeping process. Why only with such a root: without the library there is no client to serve. By hand it is
  `wayland-bridge &` from a terminal of the desktop (or from the console after `fairyd` and `hakurei-shell`, as the tests do).
* **`wl_raw`** (`user/test/wl_raw.c`, in `/ScarletDevilMansion/lib/kernel-tests`): our own client, no library: one window in a frame with a pattern
  (four quadrants inside a 2-pixel border, a black square where each click landed), reports everything it hears on the kernel log (tag `wl_raw`); keys
  `c` (other colours), `g` (grows itself by 40 x 30), `a` (60 frames through frame callbacks, timed), `q`; `--shadow N` (a transparent margin and a window
  geometry), `--scale N`, `--no-deco`, and `--bad KIND`, eight ways of breaking the protocol.
* **A host test with real toolkits** (`tests/host/test_wayland_bridge.py`, `python tools/hosttest.py discover -s tests/host -p "test_wayland_bridge.py"`):
  the bridge's own sources built for Linux with gcc, with `tests/host/wayland_bridge/` standing in for what only TouhouOS has (`gensokyo.h`'s log, clock and
  `getpeercred`; a libfairy whose windows are memory and whose input comes from a script), and real clients against it in WSL. Measured at 15:05:
  `wl_raw` passes every check there too (pixels of its last frame included); **the probe's GTK 3, GTK 4 and Qt 6 windows open in a frame (360 x 160) and
  "Hi" typed through the bridge arrives in their entries**; SDL 2's window opens and draws (1 659 frames in 3.3 s: it does not wait for frame callbacks);
  every client ends on `xdg_toplevel.close`. GTK 3's last frame, dumped by the stand-in, is the label, the entry with "Hi" and the button, as drawn.
  Twenty `wl_raw` windows at once with the eight broken clients among them: each broken one gets its own error (the same texts the QEMU test wants) and
  the twenty draw to the end. And the tables: the 18 core interfaces of `proto.c` agree with the ones libwayland-client 1.22 exports, message by
  message, for the versions offered (this check found `wl_shm.release`, which is version 2, listed under version 1). The whole file: 7 tests, all pass.
* **QEMU tests** (`tests/case_wayland_bridge.py`; `python tools/qemu-slot.py --slots 3 -- python tests/run_all.py wayland_raw wayland_shadow wayland_two
  wayland_bad wayland_gtk3_window`): `wayland_raw_window` (the pattern's pixels in the first window's place, the frame, keys with their codes and the
  modifiers, a click at the right surface coordinates, the wheel, a drag of the frame's corner gives `configure 380x240` and a pattern that fills it, `g`
  makes the window 420 x 270 by the client's choice, 60 frames through frame callbacks, the close button); `wayland_shadow_and_scale` (a 12-pixel
  transparent margin cut away, the click's coordinates include it; a buffer at scale 2 on a scale-1 screen shown at its logical size; no decorations
  asked: no frame, at (0, 0)); `wayland_two_clients` (keys go to the focused window only; a click moves the keyboard); `wayland_bad_clients` (the eight
  broken clients one after the other, each with its error in its own log and the bridge's, then a good window); `wayland_gtk3_window_in_the_guest` (needs
  WSL: the root built with `make-linux-root.py --python --gui`, 2 426 files, 94 MB; `hakurei-session` started by hand as root starts the bridge by itself;
  the probe's GTK 3 window through Python's ctypes gets a frame, its first frame is on the screen, "Hi" typed reaches its entry, Alt+F4 ends it).
* **Runs** (QEMU, 2026-12-08). 15:44: the bridge did not start in reimu's session (the keymap file's mode, above) and GTK 3 panicked the kernel
  (the control-message walk, above): both fixed. 16:04, with the fixes: `wayland_shadow_and_scale`, `wayland_two_clients`, `wayland_bad_clients`,
  `wayland_gtk3_window_in_the_guest`, `wayland_native_fd_passing` and `linux_net_sockets_match_linux` (the Linux `sendmsg` still answers as a real
  Linux) pass; `wayland_raw_window` passed every check up to the click's black square, which it looked for under the arrow (the screenshot: the
  square is there, the arrow on top of it). 16:09: `wayland_raw_window`, looking at a corner of the square, and `wayland_shadow_and_scale` pass: all
  W1 tests pass; `wl_raw`'s 60 frames through frame callbacks took 1 213 ms in the guest. **GTK 3 in the guest**: the session started the bridge by itself, the
  window's first frame came 10.5 s after `python3` started (Python, ctypes, GTK 3 and 60-odd libraries through the distribution's `ld.so`), "Hi"
  arrived in the entry, Alt+F4 ended it through `xdg_toplevel.close`; GLib's file monitor asked for `inotify_init1` and went on without it.

### State: W2, GTK 3 in full (2026-12-15, branch `agent/wayland-w2`)

* **Popups** (`xdg.c`): `xdg_positioner` kept whole (size, anchor rectangle, anchor, gravity, constraint adjustments, offset; checked as xdg-shell
  says: a size and an anchor rectangle are needed, anchor and gravity at most 8); `xdg_popup` placed by the bridge: the anchor point on the anchor
  rectangle, the popup on the gravity's side, the offset, then per axis flip (kept only if the flipped place fits, the offset mirrored), slide and
  resize against fairyd's work area in the parent's coordinates; `xdg_popup.configure` relative to the parent's window geometry, then an
  `FW_POPUP | FW_NO_DECOR | FW_SKIP_TASKS` window (with `FW_HIDPI` at scale) at the screen position (the parent's content origin, from the window
  list and `fairy_window_decor`, or a parent popup's place), cut to the popup's own window geometry as toplevels are. fairyd's `FE_CLOSE` on a click
  elsewhere is `popup_done` for the popup and every popup above it, topmost first, and its window goes at once; a toplevel that unmaps takes its popups
  with it. A popup with a grab takes the keyboard while it is up: fairyd keeps the focus on the toplevel, and `keyboard_target` sends its keys to the
  topmost grabbing popup over it (`wl_keyboard.leave`/`enter` as it comes and goes). `reposition` answers `repositioned` and moves the window at the
  next commit. Tooltips are popups without a grab. A popup whose parent is not on the screen gets `popup_done` at once.
* **The clipboard** (`data.c`): one selection; `set_selection` is taken only with the serial of one of the client's sixteen latest input events
  (keys, buttons, enters); the client with the keyboard is offered it (`data_offer` with its types, then `selection`) whenever the keyboard comes to
  it and whenever it changes; a paste (`receive(type, fd)`) between Wayland clients is forwarded to the source (`send(type, fd)`), any type, any
  size. To Fairies: a selection with a text type is read at once through the bridge's own pipe (UTF-8 first, at most 1 MiB) and given to
  `fairy_clipboard_set`; the text outlives its source (a clipboard manager's behaviour). From Fairies: `FE_CLIPBOARD_CHANGED` (another client's
  change) makes the whole text, fetched with `fairy_clipboard_fetch`, the selection, offered as the five text types; the bridge writes it into the
  receiver's pipe itself (non-blocking, in the poll loop), and the old Wayland source hears `cancelled`. Drag and drop and the primary selection are
  W8's.
* **Subsurfaces** (`sub.c`): `wl_subcompositor` and `wl_subsurface`: a surface in a tree keeps its last pixels (premultiplied ARGB), and the root's
  window is drawn from the tree, bottom first, the root opaque and the others blended over it (nearest neighbour between buffer scales);
  synchronized commits are cached and shown at the parent's commit, desynchronized ones at once; positions apply at the parent's commit, the
  stacking order (`place_above`, `place_below`) at once (a simplification). The pointer goes to the topmost surface whose input region (its bounding
  box: the bridge keeps no more of a region) holds it, and an implicit grab keeps the surface a press went to.
* **Pointer images** (`seat.c`): `wl_pointer.set_cursor` with a surface: its pixels (kept at every commit, so the order of `set_cursor` and the
  commit does not matter) go to fairyd with the hot spot and the buffer scale (`FM_SET_CURSOR_IMAGE`), for the window under the pointer; a null
  surface hides the pointer (`FC_NONE`). `wp_cursor_shape_manager_v1` maps the 34 CSS names onto Fairies' ten shapes. Measured on the host: GTK 3,
  GTK 4 and Qt 6 all set 24 x 24 images (GTK 3's arrow, I-beam and hand).
* **The scale**: `wl_output.scale`, `wl_surface.enter` and `preferred_buffer_scale` (version 6) say the ui scale; a surface whose buffer scale is the
  ui scale gets an `FW_HIDPI` window and is copied pixel for pixel (W1's code; W2 tests it at `ui.scale=2`).
* **Also**: `zxdg_output_manager_v1` (version 3: logical position and size, name, description, then `wl_output.done`), `xdg_activation_v1` (tokens
  `parsee-<ms>-<n>`; `activate` brings the toplevel forward through `FM_ACTIVATE`; Qt 6 uses it when its menu closes), `xdg_toplevel.move` and
  `resize` (`FM_BEGIN_MOVE`/`RESIZE`, with a recent input serial; an edge that is not one of the eight is `invalid_resize_edge`). The 18 core tables
  still agree with libwayland's, now with `wl_subcompositor` and `wl_subsurface`.
* **Fairies** (the part of `docs/DESKTOP.md` that says what is new): `FM_BEGIN_MOVE`, `FM_BEGIN_RESIZE`, a clipboard of up to 1 MiB
  (`FM_CLIPBOARD_SET_FILE`, `FM_CLIPBOARD_GET_FILE`/`FE_CLIPBOARD_FILE`, `FM_SUBSCRIBE_CLIPBOARD`/`FE_CLIPBOARD_CHANGED`) and `FM_SET_CURSOR_IMAGE`.
  Native programs are untouched: the old messages are the same, `FE_CLIPBOARD` still carries at most 1024 bytes (now cut at a character), and the
  desktop groups pass (below). Before the merge the lead found that the new file handling, and the older window buffers, gave a resident a way to
  root through the login screen's fairyd (root's): fixed the same day ("Who may talk to fairyd" in `docs/DESKTOP.md`: a fairyd serves its own user
  and root only, `/tmp/fairy` is sticky and root's, a client's file is one plain name opened without links, its own, deleted only if unchanged).
  The bridge did not change for it: it makes and reads its files through libfairy.
* **Tests.** QEMU (`tests/case_wayland_bridge.py`; `python tools/qemu-slot.py --slots 3 -- python tests/run_all.py wayland_,fairies_`):
  `wayland_gtk3_window` (row W2's test, the guest with `make-linux-root.py --python --gui`: HakureiDE's red title bar and the label's dark pixels;
  "Hi" typed arrives; Ctrl+A, Ctrl+C put it on the Fairies clipboard, which `fairyclip get` (a native tool, `user/test/fairyclip.c`) prints; a
  text `fairyclip set` put there pastes into GTK with Ctrl+V; a right click opens GTK's menu as a popup at the click, within 4 pixels; a click on
  the desktop closes it; the close button ends the program with status 0), `wayland_gtk3_window_scale2` (`ui.scale=2` at 2048 x 1536: the
  window is `FW_HIDPI`, its buffers 720 x 320 for 360 x 160, the label drawn at twice the size), `wayland_raw_w2_cases` (`wl_raw`'s green
  pointer image on the screen, its popup at the click with the keyboard and a click in it, closed by a click on the desktop, the magenta
  subsurface on the screen and the pointer reported on it, copy into Fairies and paste from it), `wayland_raw_csd_move` (a window without a
  frame moves itself, `FM_BEGIN_MOVE`, and keeps the keyboard), `wayland_bad_clients` with W2's four broken requests (a positioner without a
  size, a surface as its own subsurface, cursor shape 99, resize edge 3), `fairies_clipboard_large_and_events` (5 000 bytes and 1 MiB through
  the file, the old message's 1024, a subscriber's events and whose change it was). Host (`tests/host/test_wayland_bridge.py`, 13 tests): the
  probe's GTK 3, GTK 4 and Qt 6 windows copy into the stand-in Fairies clipboard, paste from it and open their context menus as popups that a
  click elsewhere closes; `wl_raw`'s popup, submenu (its own grab; `popup_done` topmost first; the keyboard follows the grabs down again),
  tooltip (no grab), subsurface (its pixels in the window, the pointer on it), copy and paste, pointer image; the broken requests; the 20 core
  tables (with `wl_subcompositor` and `wl_subsurface`) against libwayland's.
* **Runs** (2026-12-15). The Fairies changes against the native desktop: `desktop_`, `explorer_`, `notebook_`, `sketchbook_`, `hidpi_`,
  `tooltip_`, `apps_`, `vnc_`, `lock_`, `login_screen`, `hwaudit_fairyd_frame_stats`, the W1 bridge tests and the clipboard test: 66 tests, none
  failed (12:30). The W2 tests: all pass (12:33 to 12:42), and at 12:46 the ten W1 and W2 tests on the final build, none failed. Two failures on the way, both of `wayland_raw_w2_cases`: its own expectation of
  where the pointer enters the subsurface (that depends on the pointer's path), and at 12:38 a popup placed at the previous motion's position:
  fairyd sends motion at most every 8 ms, so the last motion of a quick move can be dropped, and the client places its menu where it last heard
  the pointer; the bridge now tells the press's own position first when it differs (`seat.c`), which GTK's menus need as much. Measured: 1 MiB set and fetched back through the files in 30 ms in the guest;
  GTK 3's menu (149 x 165) opened at the click; `wl_raw`'s 60 frames through frame callbacks in 1 213 ms (W1's clock, unchanged). The host
  run's dumps show GTK 3's menu (Cut, Copy, Paste, Delete, Select All, Insert Emoji) cut to its window geometry, its shadow left out.
* **Approximations and what is left.** The stacking order of subsurfaces (`place_above`, `place_below`) applies at once, not at the parent's
  commit; an input region is its bounding box; opaque regions are not used. A popup's grab is kept even with a stale serial (other compositors
  dismiss such a popup at once). Reading a client's selection has no time limit: a source that never closes its pipe keeps it open (only that
  pipe). No measured client binds `wp_cursor_shape_manager_v1` (they all set images); its mapping is tested only for its error.
  `fairy_window_create` still waits up to 10 s when fairyd has its 128 windows. GTK 4 and Qt 6 run only in the host test (the guest's GUI root
  has GTK 3 alone). Drag and drop, the primary selection, text input, fullscreen and pointer warps are later phases (W4, W8).
