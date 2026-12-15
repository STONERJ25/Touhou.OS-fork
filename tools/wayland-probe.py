#!/usr/bin/env python3
"""wayland-probe: a Wayland compositor that only listens (docs/WAYLAND.md, "What the clients need", 2026-12-08).

What does a distribution's GTK, SDL, Qt or Mesa client ask of a compositor? This program answers by being one: it listens on a UNIX socket in a private
XDG_RUNTIME_DIR, advertises a chosen set of globals, does just enough of each request to keep the client going (configure events, frame callbacks,
buffer releases, a keymap, one output, a seat) and logs every request: the globals a client binds and at which version, the shm formats and buffer sizes
it uses, the positioners of its popups, the cursors it sets, what it offers to the clipboard. A scripted session then moves the pointer into the window,
types, copies, pastes, opens the context menu and closes the window, so input, the clipboard and popups are seen as well.

Sources: the protocol's specification (the documentation of wayland.xml, xdg-shell.xml and the extension XML files, as text) and the wire format of the
Wayland documentation ("Wire Format"); no compositor's code. The keymap the probe sends is either the distribution's own US keymap, compiled by its
libxkbcommon, or the hand-written one below (KEYMAP_TOUHOUOS, written from the XKB text format's description), which `--check-keymap` compares key by key
with the distribution's.

It runs on Linux (WSL on the development PC; never on TouhouOS) and needs Python 3 and, for the built-in clients, the distribution's own shared libraries
(GTK 3, libwayland-client, libEGL, libxkbcommon), called through ctypes: nothing is built, downloaded or installed.

  python3 tools/wayland-probe.py [OPTIONS] -- PROGRAM [ARGS...]     run PROGRAM as the client
  python3 tools/wayland-probe.py [OPTIONS] --client gtk3|gtk3app|egl a built-in client (GTK 3 window with an entry; the same as a GtkApplication; EGL+GLES2)
  python3 tools/wayland-probe.py [OPTIONS] --client gtk4|qt6|sdl2    the same window in GTK 4 (ctypes), Qt 6 Widgets and SDL 2 (the last two compiled on first use
                                                                     into build/wayland/ from the sources below, with the distribution's headers through pkg-config)
  python3 tools/wayland-probe.py --check-keymap                      compile KEYMAP_TOUHOUOS and compare it with the distribution's US keymap
  python tools/wayland-probe.py --keymap-header FILE                 write the hand-written keymap as a C string (the bridge's keymap.h; any OS)
  python3 tools/wayland-probe.py --selfcheck                         compare the core signatures below with libwayland-client's own tables
  python3 tools/wayland-probe.py --table-check CENSUS                which system calls of a census (tools/linuxcensus.c) the Linux table lacks

  A census of a client: build tools/linuxcensus.c (gcc -O2 -o build/wayland/linuxcensus tools/linuxcensus.c) and run the client under it, e.g.
  python3 tools/wayland-probe.py --json build/wayland/c.json -- build/wayland/linuxcensus python3 tools/wayland-probe.py --as-client gtk3
  (the census lands in build/wayland/c.json.out), then --table-check build/wayland/c.json.out.

  --offer all|core|LIST   globals to advertise (default all: core plus the extensions in EXTRAS); LIST is comma-separated interface names
  --without LIST          leave these out of the offer (to see which ones a client cannot do without)
  --keymap xkb|touhouos   the keymap sent to wl_keyboard (default touhouos)
  --script none|gtk       the scripted session after the first frame (default gtk for the GTK clients, none otherwise)
  --timeout S             give up after S seconds (default 20)
  --scale N               the output's scale (wl_output.scale; the surfaces are told they are on it), default 1
  --json FILE             write the summary as JSON too
"""
import mmap
import argparse
import array
import ctypes
import json
import os
import select
import socket
import struct
import subprocess
import sys
import tempfile
import time

# ---------------------------------------------------------------------------------------------------------------------------- the protocol tables
# Each interface: (version the probe offers, requests, events). A request or event is "name ARG ARG ...", ARG one of
#   i int, u uint, f fixed (24.8), s string, ?s nullable string, o object, ?o nullable object, n:IFACE typed new object, N untyped new object
#   (interface string, version, id: wl_registry.bind only), a array, h file descriptor (passed in SCM_RIGHTS).
# Opcodes are the positions in the lists. Requests named destroy or release are destructors.
CORE = {
    "wl_display": (1, ["sync n:wl_callback", "get_registry n:wl_registry"], ["error o u s", "delete_id u"]),
    "wl_registry": (1, ["bind u N"], ["global u s u", "global_remove u"]),
    "wl_callback": (1, [], ["done u"]),
    "wl_compositor": (6, ["create_surface n:wl_surface", "create_region n:wl_region"], []),
    "wl_shm_pool": (1, ["create_buffer n:wl_buffer i i i i u", "destroy", "resize i"], []),
    "wl_shm": (1, ["create_pool n:wl_shm_pool h i", "release"], ["format u"]),
    "wl_buffer": (1, ["destroy"], ["release"]),
    "wl_data_offer": (3, ["accept u ?s", "receive s h", "destroy", "finish", "set_actions u u"], ["offer s", "source_actions u", "action u"]),
    "wl_data_source": (3, ["offer s", "destroy", "set_actions u"],
                       ["target ?s", "send s h", "cancelled", "dnd_drop_performed", "dnd_finished", "action u"]),
    "wl_data_device": (3, ["start_drag ?o o ?o u", "set_selection ?o u", "release"],
                       ["data_offer n:wl_data_offer", "enter u o f f ?o", "leave", "motion u f f", "drop", "selection ?o"]),
    "wl_data_device_manager": (3, ["create_data_source n:wl_data_source", "get_data_device n:wl_data_device o"], []),
    "wl_shell": (1, ["get_shell_surface n:wl_shell_surface o"], []),
    "wl_shell_surface": (1, ["pong u", "move o u", "resize o u u", "set_toplevel", "set_transient o i i u", "set_fullscreen u u ?o",
                             "set_popup o u o i i u", "set_maximized ?o", "set_title s", "set_class s"], ["ping u", "configure u i i", "popup_done"]),
    "wl_surface": (6, ["destroy", "attach ?o i i", "damage i i i i", "frame n:wl_callback", "set_opaque_region ?o", "set_input_region ?o", "commit",
                       "set_buffer_transform i", "set_buffer_scale i", "damage_buffer i i i i", "offset i i"],
                   ["enter o", "leave o", "preferred_buffer_scale i", "preferred_buffer_transform u"]),
    "wl_seat": (9, ["get_pointer n:wl_pointer", "get_keyboard n:wl_keyboard", "get_touch n:wl_touch", "release"], ["capabilities u", "name s"]),
    "wl_pointer": (9, ["set_cursor u ?o i i", "release"],
                   ["enter u o f f", "leave u o", "motion u f f", "button u u u u", "axis u u f", "frame", "axis_source u", "axis_stop u u",
                    "axis_discrete u i", "axis_value120 u i", "axis_relative_direction u u"]),
    "wl_keyboard": (9, ["release"], ["keymap u h u", "enter u o a", "leave u o", "key u u u u", "modifiers u u u u u", "repeat_info i i"]),
    "wl_touch": (9, ["release"], ["down u u o i f f", "up u u i", "motion u i f f", "frame", "cancel", "shape i f f", "orientation i f"]),
    "wl_output": (4, ["release"], ["geometry i i i i i s s i", "mode u i i i", "done", "scale i", "name s", "description s"]),
    "wl_region": (1, ["destroy", "add i i i i", "subtract i i i i"], []),
    "wl_subcompositor": (1, ["destroy", "get_subsurface n:wl_subsurface o o"], []),
    "wl_subsurface": (1, ["destroy", "set_position i i", "place_above o", "place_below o", "set_sync", "set_desync"], []),
    "xdg_wm_base": (6, ["destroy", "create_positioner n:xdg_positioner", "get_xdg_surface n:xdg_surface o", "pong u"], ["ping u"]),
    "xdg_positioner": (6, ["destroy", "set_size i i", "set_anchor_rect i i i i", "set_anchor u", "set_gravity u", "set_constraint_adjustment u",
                           "set_offset i i", "set_reactive", "set_parent_size i i", "set_parent_configure u"], []),
    "xdg_surface": (6, ["destroy", "get_toplevel n:xdg_toplevel", "get_popup n:xdg_popup ?o o", "set_window_geometry i i i i", "ack_configure u"],
                    ["configure u"]),
    "xdg_toplevel": (6, ["destroy", "set_parent ?o", "set_title s", "set_app_id s", "show_window_menu o u i i", "move o u", "resize o u u",
                         "set_max_size i i", "set_min_size i i", "set_maximized", "unset_maximized", "set_fullscreen ?o", "unset_fullscreen",
                         "set_minimized"], ["configure i i a", "close", "configure_bounds i i", "wm_capabilities a"]),
    "xdg_popup": (6, ["destroy", "grab o u", "reposition o u"], ["configure i i i i", "popup_done", "repositioned u"]),
}
# The extensions a toolkit may ask for (wayland-protocols' stable and staging protocols, two KDE ones that GTK 3 and Qt know, Mesa's wl_drm). Only the
# requests are needed to follow a client; events are listed where the probe sends some.
EXTRAS = {
    "zxdg_decoration_manager_v1": (1, ["destroy", "get_toplevel_decoration n:zxdg_toplevel_decoration_v1 o"], []),
    "zxdg_toplevel_decoration_v1": (1, ["destroy", "set_mode u", "unset_mode"], ["configure u"]),
    "org_kde_kwin_server_decoration_manager": (1, ["create n:org_kde_kwin_server_decoration o"], ["default_mode u"]),
    "org_kde_kwin_server_decoration": (1, ["release", "request_mode u"], ["mode u"]),
    "wp_viewporter": (1, ["destroy", "get_viewport n:wp_viewport o"], []),
    "wp_viewport": (1, ["destroy", "set_source f f f f", "set_destination i i"], []),
    "wp_fractional_scale_manager_v1": (1, ["destroy", "get_fractional_scale n:wp_fractional_scale_v1 o"], []),
    "wp_fractional_scale_v1": (1, ["destroy"], ["preferred_scale u"]),
    "zwp_text_input_manager_v3": (1, ["destroy", "get_text_input n:zwp_text_input_v3 o"], []),
    "zwp_text_input_v3": (1, ["destroy", "enable", "disable", "set_surrounding_text s i i", "set_text_change_cause u", "set_content_type u u",
                              "set_cursor_rectangle i i i i", "commit"],
                          ["enter o", "leave o", "preedit_string ?s i i", "commit_string ?s", "delete_surrounding_text u u", "done u"]),
    "zwp_primary_selection_device_manager_v1": (1, ["create_source n:zwp_primary_selection_source_v1",
                                                    "get_device n:zwp_primary_selection_device_v1 o", "destroy"], []),
    "zwp_primary_selection_device_v1": (1, ["set_selection ?o u", "destroy"], ["data_offer n:zwp_primary_selection_offer_v1", "selection ?o"]),
    "zwp_primary_selection_source_v1": (1, ["offer s", "destroy"], ["send s h", "cancelled"]),
    "zwp_primary_selection_offer_v1": (1, ["receive s h", "destroy"], ["offer s"]),
    "zxdg_output_manager_v1": (3, ["destroy", "get_xdg_output n:zxdg_output_v1 o"], []),
    "zxdg_output_v1": (3, ["destroy"], ["logical_position i i", "logical_size i i", "done", "name s", "description s"]),
    "xdg_activation_v1": (1, ["destroy", "get_activation_token n:xdg_activation_token_v1", "activate s o"], []),
    "xdg_activation_token_v1": (1, ["set_serial u o", "set_app_id s", "set_surface o", "commit", "destroy"], ["done s"]),
    "wp_cursor_shape_manager_v1": (1, ["destroy", "get_pointer n:wp_cursor_shape_device_v1 o", "get_tablet_tool_v2 n:wp_cursor_shape_device_v1 o"], []),
    "wp_cursor_shape_device_v1": (1, ["destroy", "set_shape u u"], []),
    "zwp_relative_pointer_manager_v1": (1, ["destroy", "get_relative_pointer n:zwp_relative_pointer_v1 o"], []),
    "zwp_relative_pointer_v1": (1, ["destroy"], ["relative_motion u u f f f f"]),
    "zwp_pointer_constraints_v1": (1, ["destroy", "lock_pointer n:zwp_locked_pointer_v1 o o ?o u", "confine_pointer n:zwp_confined_pointer_v1 o o ?o u"], []),
    "zwp_locked_pointer_v1": (1, ["destroy", "set_cursor_position_hint f f", "set_region ?o"], ["locked", "unlocked"]),
    "zwp_confined_pointer_v1": (1, ["destroy", "set_region ?o"], ["confined", "unconfined"]),
    "wp_presentation": (1, ["destroy", "feedback o n:wp_presentation_feedback"], ["clock_id u"]),
    "wp_presentation_feedback": (1, [], ["sync_output o", "presented u u u u u u u", "discarded"]),
    "zwp_idle_inhibit_manager_v1": (1, ["destroy", "create_inhibitor n:zwp_idle_inhibitor_v1 o"], []),
    "zwp_idle_inhibitor_v1": (1, ["destroy"], []),
    "zwp_keyboard_shortcuts_inhibit_manager_v1": (1, ["destroy", "inhibit_shortcuts n:zwp_keyboard_shortcuts_inhibitor_v1 o o"], []),
    "zwp_keyboard_shortcuts_inhibitor_v1": (1, ["destroy"], ["active", "inactive"]),
    "zwp_pointer_gestures_v1": (3, ["get_swipe_gesture n:zwp_pointer_gesture_swipe_v1 o", "get_pinch_gesture n:zwp_pointer_gesture_pinch_v1 o",
                                    "release", "get_hold_gesture n:zwp_pointer_gesture_hold_v1 o"], []),
    "zwp_pointer_gesture_swipe_v1": (3, ["destroy"], []),
    "zwp_pointer_gesture_pinch_v1": (3, ["destroy"], []),
    "zwp_pointer_gesture_hold_v1": (3, ["destroy"], []),
    "zwp_tablet_manager_v2": (1, ["get_tablet_seat n:zwp_tablet_seat_v2 o", "destroy"], []),
    "zwp_tablet_seat_v2": (1, ["destroy"], []),
    "zxdg_exporter_v1": (1, ["destroy", "export n:zxdg_exported_v1 o"], []),
    "zxdg_exported_v1": (1, ["destroy"], ["handle s"]),
    "zxdg_importer_v1": (1, ["destroy", "import n:zxdg_imported_v1 s"], []),
    "zxdg_imported_v1": (1, ["destroy", "set_parent_of o"], ["destroyed"]),
    "zxdg_exporter_v2": (1, ["destroy", "export_toplevel n:zxdg_exported_v2 o"], []),
    "zxdg_exported_v2": (1, ["destroy"], ["handle s"]),
    "zxdg_importer_v2": (1, ["destroy", "import_toplevel n:zxdg_imported_v2 s"], []),
    "zxdg_imported_v2": (1, ["destroy", "set_parent_of o"], ["destroyed"]),
    "wp_single_pixel_buffer_manager_v1": (1, ["destroy", "create_u32_rgba_buffer n:wl_buffer u u u u"], []),
    "wp_content_type_manager_v1": (1, ["destroy", "get_surface_content_type n:wp_content_type_v1 o"], []),
    "wp_content_type_v1": (1, ["destroy", "set_content_type u"], []),
    "wp_tearing_control_manager_v1": (1, ["destroy", "get_tearing_control n:wp_tearing_control_v1 o"], []),
    "wp_tearing_control_v1": (1, ["set_presentation_hint u", "destroy"], []),
    # rootless Xwayland pairs each X window with its wl_surface through this (staging xwayland-shell-v1); a compositor offers it to Xwayland only
    "xwayland_shell_v1": (1, ["destroy", "get_xwayland_surface n:xwayland_surface_v1 o"], []),
    "xwayland_surface_v1": (1, ["set_serial u u", "destroy"], []),
    # GTK 4 marks its dialogs modal through this (staging xdg-dialog-v1)
    "xdg_wm_dialog_v1": (1, ["destroy", "get_xdg_dialog n:xdg_dialog_v1 o"], []),
    "xdg_dialog_v1": (1, ["destroy", "set_modal", "unset_modal"], []),
}
PROTO = dict(CORE)
PROTO.update(EXTRAS)
# The globals of --offer core and --offer all. wl_shell (deprecated) is offered only when named: a client that needs it is worth knowing about.
GLOBALS_CORE = ["wl_compositor", "wl_subcompositor", "wl_shm", "wl_seat", "wl_output", "wl_data_device_manager", "xdg_wm_base"]
GLOBALS_EXTRA = ["zxdg_decoration_manager_v1", "org_kde_kwin_server_decoration_manager", "wp_viewporter", "wp_fractional_scale_manager_v1",
                 "zwp_text_input_manager_v3", "zwp_primary_selection_device_manager_v1", "zxdg_output_manager_v1", "xdg_activation_v1",
                 "wp_cursor_shape_manager_v1", "zwp_relative_pointer_manager_v1", "zwp_pointer_constraints_v1", "wp_presentation",
                 "zwp_idle_inhibit_manager_v1", "zwp_keyboard_shortcuts_inhibit_manager_v1", "zwp_pointer_gestures_v1", "zwp_tablet_manager_v2",
                 "zxdg_exporter_v1", "zxdg_importer_v1", "zxdg_exporter_v2", "zxdg_importer_v2", "wp_single_pixel_buffer_manager_v1",
                 "wp_content_type_manager_v1", "wp_tearing_control_manager_v1", "xwayland_shell_v1", "xdg_wm_dialog_v1"]
SERVER_ID0 = 0xff000000

# The US layout as Linux evdev key codes (the wl_keyboard key numbers; XKB keycodes are these plus 8): code -> (unshifted, shifted) characters.
US = {2: "1!", 3: "2@", 4: "3#", 5: "4$", 6: "5%", 7: "6^", 8: "7&", 9: "8*", 10: "9(", 11: "0)", 12: "-_", 13: "=+", 15: "\t\t", 16: "qQ", 17: "wW",
      18: "eE", 19: "rR", 20: "tT", 21: "yY", 22: "uU", 23: "iI", 24: "oO", 25: "pP", 26: "[{", 27: "]}", 28: "\r\r", 30: "aA", 31: "sS", 32: "dD",
      33: "fF", 34: "gG", 35: "hH", 36: "jJ", 37: "kK", 38: "lL", 39: ";:", 40: "'\"", 41: "`~", 43: "\\|", 44: "zZ", 45: "xX", 46: "cC", 47: "vV",
      48: "bB", 49: "nN", 50: "mM", 51: ",<", 52: ".>", 53: "/?", 57: "  "}
EV = {"esc": 1, "backspace": 14, "enter": 28, "lctrl": 29, "lshift": 42, "lalt": 56, "capslock": 58, "end": 107, "home": 102, "lmeta": 125}
BTN_LEFT, BTN_RIGHT = 0x110, 0x111

# ---------------------------------------------------------------------------------------------------------------------------- the hand-written keymap
# What a compositor without libxkbcommon sends (docs/WAYLAND.md, "Input"): the XKB text format V1, keycodes = evdev + 8, four key types, the
# modifier actions, and the US symbols. --check-keymap compiles it with the distribution's libxkbcommon and compares every key with the full "us" keymap.
_ROWS = [("TLDE", "grave asciitilde"), ("AE01", "1 exclam"), ("AE02", "2 at"), ("AE03", "3 numbersign"), ("AE04", "4 dollar"), ("AE05", "5 percent"),
         ("AE06", "6 asciicircum"), ("AE07", "7 ampersand"), ("AE08", "8 asterisk"), ("AE09", "9 parenleft"), ("AE10", "0 parenright"),
         ("AE11", "minus underscore"), ("AE12", "equal plus"), ("AD11", "bracketleft braceleft"), ("AD12", "bracketright braceright"),
         ("BKSL", "backslash bar"), ("AC10", "semicolon colon"), ("AC11", "apostrophe quotedbl"), ("AB08", "comma less"), ("AB09", "period greater"),
         ("AB10", "slash question"), ("LSGT", "less greater")]
_LETTERS = [("AD", "qwertyuiop"), ("AC", "asdfghjkl"), ("AB", "zxcvbnm")]
_KEYCODES = {"ESC": 9, "BKSP": 22, "TAB": 23, "RTRN": 36, "LCTL": 37, "TLDE": 49, "LFSH": 50, "BKSL": 51, "RTSH": 62, "KPMU": 63, "LALT": 64,
             "SPCE": 65, "CAPS": 66, "NMLK": 77, "SCLK": 78, "KP7": 79, "KP8": 80, "KP9": 81, "KPSU": 82, "KP4": 83, "KP5": 84, "KP6": 85, "KPAD": 86,
             "KP1": 87, "KP2": 88, "KP3": 89, "KP0": 90, "KPDL": 91, "LSGT": 94, "FK11": 95, "FK12": 96, "KPEN": 104, "RCTL": 105, "KPDV": 106,
             "PRSC": 107, "RALT": 108, "HOME": 110, "UP": 111, "PGUP": 112, "LEFT": 113, "RGHT": 114, "END": 115, "DOWN": 116, "PGDN": 117,
             "INS": 118, "DELE": 119, "POWR": 124, "PAUS": 127, "LWIN": 133, "RWIN": 134, "COMP": 135}
_KEYCODES.update({f"AE{i:02d}": 9 + i for i in range(1, 13)})
_KEYCODES.update({f"AD{i:02d}": 23 + i for i in range(1, 13)})
_KEYCODES.update({f"AC{i:02d}": 37 + i for i in range(1, 12)})
_KEYCODES.update({f"AB{i:02d}": 51 + i for i in range(1, 11)})
_KEYCODES.update({f"FK{i:02d}": 66 + i for i in range(1, 11)})
_SINGLE = {"ESC": "Escape", "BKSP": "BackSpace", "RTRN": "Return", "LCTL": "Control_L", "RCTL": "Control_R", "LFSH": "Shift_L", "RTSH": "Shift_R",
           "LWIN": "Super_L", "RWIN": "Super_R", "COMP": "Menu", "SPCE": "space", "CAPS": "Caps_Lock",
           "NMLK": "Num_Lock", "SCLK": "Scroll_Lock", "PRSC": "Print", "PAUS": "Pause", "INS": "Insert", "DELE": "Delete", "HOME": "Home",
           "END": "End", "PGUP": "Prior", "PGDN": "Next", "UP": "Up", "DOWN": "Down", "LEFT": "Left", "RGHT": "Right", "KPDV": "KP_Divide",
           "KPMU": "KP_Multiply", "KPSU": "KP_Subtract", "KPAD": "KP_Add", "KPEN": "KP_Enter", "POWR": "XF86PowerOff"}
_KEYPAD = {"KP7": "KP_Home KP_7", "KP8": "KP_Up KP_8", "KP9": "KP_Prior KP_9", "KP4": "KP_Left KP_4", "KP5": "KP_Begin KP_5",
           "KP6": "KP_Right KP_6", "KP1": "KP_End KP_1", "KP2": "KP_Down KP_2", "KP3": "KP_Next KP_3", "KP0": "KP_Insert KP_0",
           "KPDL": "KP_Delete KP_Decimal"}


def keymap_touhouos():
    codes = "\n".join(f"        <{n}> = {c};" for n, c in sorted(_KEYCODES.items(), key=lambda kv: kv[1]))
    sym = [f'        key <{n}> {{ [ {s} ] }};' for n, s in _SINGLE.items()]
    sym.append('        key <TAB> { [ Tab, ISO_Left_Tab ] };')
    sym.append('        key <LALT> { [ Alt_L, Meta_L ] };')        # Shift+Alt is Meta, as in the distribution's keymap
    sym.append('        key <RALT> { [ Alt_R, Meta_R ] };')
    sym += [f'        key <FK{i:02d}> {{ [ F{i} ] }};' for i in range(1, 13)]
    sym += [f'        key <{n}> {{ [ {s.split()[0]}, {s.split()[1]} ] }};' for n, s in _ROWS]
    for row, letters in _LETTERS:
        sym += [f'        key <{row}{i + 1:02d}> {{ type = "ALPHABETIC", [ {ch}, {ch.upper()} ] }};' for i, ch in enumerate(letters)]
    sym += [f'        key <{n}> {{ type = "KEYPAD", [ {s.split()[0]}, {s.split()[1]} ] }};' for n, s in _KEYPAD.items()]
    return f"""xkb_keymap {{
    xkb_keycodes "touhouos" {{
        minimum = 8;
        maximum = 255;
{codes}
        indicator 1 = "Caps Lock";
        indicator 2 = "Num Lock";
        indicator 3 = "Scroll Lock";
    }};
    xkb_types "touhouos" {{
        virtual_modifiers NumLock,Alt,Super;
        type "ONE_LEVEL" {{ modifiers = none; level_name[Level1] = "Any"; }};
        type "TWO_LEVEL" {{ modifiers = Shift; map[Shift] = Level2; level_name[Level1] = "Base"; level_name[Level2] = "Shift"; }};
        type "ALPHABETIC" {{ modifiers = Shift+Lock; map[Shift] = Level2; map[Lock] = Level2; level_name[Level1] = "Base"; level_name[Level2] = "Caps"; }};
        type "KEYPAD" {{ modifiers = Shift+NumLock; map[NumLock] = Level2; level_name[Level1] = "Base"; level_name[Level2] = "Number"; }};
    }};
    xkb_compat "touhouos" {{
        virtual_modifiers NumLock,Alt,Super;
        interpret Shift_L {{ action = SetMods(modifiers = Shift); }};
        interpret Shift_R {{ action = SetMods(modifiers = Shift); }};
        interpret Control_L {{ action = SetMods(modifiers = Control); }};
        interpret Control_R {{ action = SetMods(modifiers = Control); }};
        interpret Alt_L {{ virtualModifier = Alt; action = SetMods(modifiers = modMapMods); }};
        interpret Alt_R {{ virtualModifier = Alt; action = SetMods(modifiers = modMapMods); }};
        interpret Super_L {{ virtualModifier = Super; action = SetMods(modifiers = modMapMods); }};
        interpret Super_R {{ virtualModifier = Super; action = SetMods(modifiers = modMapMods); }};
        interpret Caps_Lock {{ action = LockMods(modifiers = Lock); }};
        interpret Num_Lock {{ virtualModifier = NumLock; action = LockMods(modifiers = NumLock); }};
        indicator "Caps Lock" {{ whichModState = locked; modifiers = Lock; }};
        indicator "Num Lock" {{ whichModState = locked; modifiers = NumLock; }};
    }};
    xkb_symbols "touhouos" {{
        name[Group1] = "English (US)";
{chr(10).join(sym)}
        modifier_map Shift {{ <LFSH>, <RTSH> }};
        modifier_map Lock {{ <CAPS> }};
        modifier_map Control {{ <LCTL>, <RCTL> }};
        modifier_map Mod1 {{ <LALT>, <RALT> }};
        modifier_map Mod2 {{ <NMLK> }};
        modifier_map Mod4 {{ <LWIN>, <RWIN> }};
    }};
}};
"""


def keymap_header(path):
    """The keymap above as a C string, for user/bin/wayland-bridge/keymap.h: the bridge sends the same bytes the probe does (checked by --check-keymap)."""
    text = keymap_touhouos()
    lines = ["/* GENERATED by tools/wayland-probe.py --keymap-header: the hand-written US keymap (XKB text format V1, keycodes = evdev + 8) that",
             " * --check-keymap compares key by key with a distribution's own. Regenerate it after changing keymap_touhouos(); do not edit. */",
             "static const char KEYMAP_TEXT[] ="]
    for line in text.splitlines(keepends=True):
        lines.append('    "' + line.replace("\\", "\\\\").replace('"', '\\"').replace("\n", "\\n") + '"')
    lines[-1] += ";"
    with open(path, "w", newline="\n") as f:
        f.write("\n".join(lines) + "\n")
    print(f"{path}: {len(text.encode())} bytes of keymap")
    return 0


class Xkb:
    """The distribution's libxkbcommon through ctypes: the full US keymap for comparison, and the compiler that checks ours."""

    class RuleNames(ctypes.Structure):
        _fields_ = [("rules", ctypes.c_char_p), ("model", ctypes.c_char_p), ("layout", ctypes.c_char_p), ("variant", ctypes.c_char_p),
                    ("options", ctypes.c_char_p)]

    def __init__(self):
        x = self.x = ctypes.CDLL("libxkbcommon.so.0")
        for name, res in (("xkb_context_new", ctypes.c_void_p), ("xkb_keymap_new_from_names", ctypes.c_void_p),
                          ("xkb_keymap_new_from_string", ctypes.c_void_p), ("xkb_keymap_get_as_string", ctypes.c_void_p),
                          ("xkb_state_new", ctypes.c_void_p), ("xkb_state_key_get_one_sym", ctypes.c_uint32),
                          ("xkb_state_update_key", ctypes.c_int), ("xkb_state_key_get_utf8", ctypes.c_int),
                          ("xkb_keysym_get_name", ctypes.c_int), ("xkb_state_serialize_mods", ctypes.c_uint32),
                          ("xkb_keymap_mod_get_index", ctypes.c_uint32)):
            getattr(x, name).restype = res
        self.ctx = x.xkb_context_new(0)

    def compile_names(self, layout=b"us"):
        names = self.RuleNames(b"evdev", b"pc105", layout, None, None)
        return self.x.xkb_keymap_new_from_names(ctypes.c_void_p(self.ctx), ctypes.byref(names), 0)

    def compile_string(self, text):
        return self.x.xkb_keymap_new_from_string(ctypes.c_void_p(self.ctx), text.encode(), 1, 0)

    def as_string(self, keymap):
        p = self.x.xkb_keymap_get_as_string(ctypes.c_void_p(keymap), 1)
        return ctypes.string_at(p).decode()

    def mod_index(self, keymap, name):
        return self.x.xkb_keymap_mod_get_index(ctypes.c_void_p(keymap), name.encode())

    def table(self, keymap):
        """For every evdev code 1..255 and five modifier situations: the keysym name and the UTF-8 text a client's libxkbcommon would produce."""
        x, out = self.x, {}
        for situation, held in (("plain", []), ("shift", [EV["lshift"]]), ("caps", ["caps"]), ("shift+caps", ["caps", EV["lshift"]]),
                                ("numlock", ["num"]), ("shift+numlock", ["num", EV["lshift"]])):
            for code in range(1, 256):
                st = x.xkb_state_new(ctypes.c_void_p(keymap))
                for h in held:
                    k = {"caps": EV["capslock"], "num": 69}.get(h, h) + 8
                    x.xkb_state_update_key(ctypes.c_void_p(st), k, 1)
                    if h in ("caps", "num"):
                        x.xkb_state_update_key(ctypes.c_void_p(st), k, 0)        # a lock key: press and release
                sym = x.xkb_state_key_get_one_sym(ctypes.c_void_p(st), code + 8)
                nb = ctypes.create_string_buffer(64)
                x.xkb_keysym_get_name(sym, nb, 64)
                tb = ctypes.create_string_buffer(64)
                x.xkb_state_key_get_utf8(ctypes.c_void_p(st), code + 8, tb, 64)
                out[(situation, code)] = (nb.value.decode(), tb.value.decode("utf-8", "replace"))
                x.xkb_state_unref(ctypes.c_void_p(st))
        return out


def check_keymap():
    xkb = Xkb()
    ours_text = keymap_touhouos()
    ours = xkb.compile_string(ours_text)
    if not ours:
        print("the hand-written keymap does NOT compile (libxkbcommon's messages are above)")
        return 1
    full = xkb.compile_names()
    full_text = xkb.as_string(full)
    t_ours, t_full = xkb.table(ours), xkb.table(full)
    mapped = [c for c in range(1, 256) if t_ours[("plain", c)][0] != "NoSymbol"]
    differ = [(s, c, t_full[(s, c)], t_ours[(s, c)]) for (s, c) in t_ours if c in mapped and t_ours[(s, c)] != t_full[(s, c)]]
    print(f"hand-written keymap: {len(ours_text)} bytes, {ours_text.count(chr(10))} lines, {len(mapped)} keys; "
          f"the distribution's US keymap (evdev/pc105/us, as libxkbcommon writes it): {len(full_text)} bytes, {full_text.count(chr(10))} lines")
    mods = {m: (xkb.mod_index(ours, m), xkb.mod_index(full, m)) for m in ("Shift", "Lock", "Control", "Mod1", "Mod2", "Mod4", "Alt", "Super", "NumLock")}
    print("modifier indices (ours, full):", ", ".join(f"{m} {a}/{b}" for m, (a, b) in mods.items()))
    for s, c, f, o in differ:
        print(f"  differs: {s:14} code {c:3}: full {f!r}  ours {o!r}")
    print(f"{len(mapped) * 6 - len(differ)} of {len(mapped) * 6} (key, modifier) combinations agree")
    return 0 if not differ else 2


def selfcheck():
    """The core tables above against the ones libwayland-client exports (the same specification, compiled): names and argument kinds."""
    lib = ctypes.CDLL("libwayland-client.so.0")

    class Msg(ctypes.Structure):
        _fields_ = [("name", ctypes.c_char_p), ("signature", ctypes.c_char_p), ("types", ctypes.c_void_p)]

    class Iface(ctypes.Structure):
        _fields_ = [("name", ctypes.c_char_p), ("version", ctypes.c_int), ("method_count", ctypes.c_int), ("methods", ctypes.POINTER(Msg)),
                    ("event_count", ctypes.c_int), ("events", ctypes.POINTER(Msg))]

    def kinds(sig):
        out, nullable = [], False
        for ch in sig:
            if ch.isdigit():
                continue
            if ch == "?":
                nullable = True
                continue
            out.append(("?" if nullable else "") + ch)
            nullable = False
        return out

    def ours(spec):
        out = []
        for a in spec.split()[1:]:
            out += ["s", "u", "n"] if a == "N" else [a.split(":")[0]]
        return out

    bad = 0
    for name, (ver, reqs, evs) in CORE.items():
        if name.startswith("xdg_"):
            continue
        try:
            it = Iface.in_dll(lib, name + "_interface")
        except ValueError:
            print(f"{name}: not exported by this libwayland-client")
            continue
        for kind, mine, n, arr in (("request", reqs, it.method_count, it.methods), ("event", evs, it.event_count, it.events)):
            theirs = [(arr[i].name.decode(), kinds(arr[i].signature.decode())) for i in range(n)]
            for i, (tn, tk) in enumerate(theirs):
                if i >= len(mine):
                    print(f"{name}.{tn}: {kind} {i} missing here (libwayland {it.version}, ours {ver})")
                    bad += 1
                    continue
                mn, mk = mine[i].split()[0], ours(mine[i])
                if mn != tn or mk != tk:
                    print(f"{name} {kind} {i}: ours {mn} {mk}, libwayland {tn} {tk}")
                    bad += 1
        if it.version != ver:
            print(f"{name}: libwayland-client knows version {it.version}, the probe offers {ver}")
    print("selfcheck:", "the core tables agree with libwayland-client" if not bad else f"{bad} differences")
    return 1 if bad else 0


# ---------------------------------------------------------------------------------------------------------------------------- the wire format
def pad4(n):
    return (n + 3) & ~3


class Client:
    def __init__(self, sock, probe):
        self.sock, self.probe = sock, probe
        self.buf, self.fds = b"", []
        self.objects = {1: ("wl_display", 1)}
        self.next_server_id = SERVER_ID0
        self.out = []                                    # (bytes, fds) waiting to be sent
        self.dead = False

    def new_server_id(self, iface, version):
        oid = self.next_server_id
        self.next_server_id += 1
        self.objects[oid] = (iface, version)
        return oid

    def send(self, oid, event, *args):
        iface, version = self.objects[oid]
        evs = PROTO[iface][2]
        names = [e.split()[0] for e in evs]
        op = names.index(event)
        kinds = evs[op].split()[1:]
        body, fds = b"", []
        for k, v in zip(kinds, args):
            t = k.lstrip("?")
            if t in ("i",):
                body += struct.pack("<i", v)
            elif t in ("u", "o") or t.startswith("n"):
                body += struct.pack("<I", v or 0)
            elif t == "f":
                body += struct.pack("<i", int(round(v * 256)))
            elif t in ("s",):
                if v is None:
                    body += struct.pack("<I", 0)
                else:
                    b = v.encode() + b"\0"
                    body += struct.pack("<I", len(b)) + b + b"\0" * (pad4(len(b)) - len(b))
            elif t == "a":
                body += struct.pack("<I", len(v)) + v + b"\0" * (pad4(len(v)) - len(v))
            elif t == "h":
                fds.append(v)
        msg = struct.pack("<II", oid, ((8 + len(body)) << 16) | op) + body
        self.out.append((msg, fds))
        self.probe.log_event(self, iface, oid, event, args)

    def flush(self):
        while self.out and not self.dead:
            msg, fds = self.out[0]
            try:
                if fds:
                    self.sock.sendmsg([msg], [(socket.SOL_SOCKET, socket.SCM_RIGHTS, array.array("i", fds))])
                else:
                    self.sock.sendall(msg)
            except (BrokenPipeError, ConnectionResetError, OSError):
                self.dead = True
                return
            self.out.pop(0)

    def receive(self):
        try:
            data, anc, _flags, _addr = self.sock.recvmsg(65536, socket.CMSG_SPACE(4 * 64))
        except (ConnectionResetError, OSError):
            data, anc = b"", []
        if not data:
            self.dead = True
            return
        for level, kind, payload in anc:
            if level == socket.SOL_SOCKET and kind == socket.SCM_RIGHTS:
                a = array.array("i")
                a.frombytes(payload[: len(payload) - len(payload) % 4])
                self.fds += list(a)
        self.buf += data
        while len(self.buf) >= 8:
            oid, word = struct.unpack_from("<II", self.buf, 0)
            size, op = word >> 16, word & 0xFFFF
            if size < 8 or len(self.buf) < size:
                break
            body, self.buf = self.buf[8:size], self.buf[size:]
            self.dispatch(oid, op, body)

    def dispatch(self, oid, op, body):
        if oid not in self.objects:
            self.probe.note(self, f"request {op} on unknown object {oid} ({len(body)} bytes)")
            return
        iface, version = self.objects[oid]
        reqs = PROTO.get(iface, (0, [], []))[1]
        if op >= len(reqs):
            self.probe.note(self, f"{iface}@{oid}: unknown request {op} ({len(body)} bytes)")
            return
        spec = reqs[op].split()
        name, args, off = spec[0], [], 0
        try:
            for k in spec[1:]:
                t = k.lstrip("?")
                if t == "N":
                    n = struct.unpack_from("<I", body, off)[0]
                    s = body[off + 4: off + 4 + n - 1].decode()
                    off += 4 + pad4(n)
                    ver, new = struct.unpack_from("<II", body, off)
                    off += 8
                    args.append((s, ver, new))
                elif t in ("i",):
                    args.append(struct.unpack_from("<i", body, off)[0])
                    off += 4
                elif t in ("u", "o") or t.startswith("n"):
                    v = struct.unpack_from("<I", body, off)[0]
                    off += 4
                    if t.startswith("n:"):
                        self.objects[v] = (t[2:], version)
                    args.append(v)
                elif t == "f":
                    args.append(struct.unpack_from("<i", body, off)[0] / 256.0)
                    off += 4
                elif t == "s":
                    n = struct.unpack_from("<I", body, off)[0]
                    args.append(None if n == 0 else body[off + 4: off + 4 + n - 1].decode("utf-8", "replace"))
                    off += 4 + pad4(n)
                elif t == "a":
                    n = struct.unpack_from("<I", body, off)[0]
                    args.append(body[off + 4: off + 4 + n])
                    off += 4 + pad4(n)
                elif t == "h":
                    args.append(self.fds.pop(0) if self.fds else -1)
        except struct.error:
            self.probe.note(self, f"{iface}.{name}: message too short")
            return
        if spec[0] in ("destroy", "release") and oid != 1:
            self.probe.request(self, iface, oid, name, args)
            self.objects.pop(oid, None)
            if oid < SERVER_ID0:
                self.send(1, "delete_id", oid)
            return
        self.probe.request(self, iface, oid, name, args)


# ---------------------------------------------------------------------------------------------------------------------------- the compositor's side
class Probe:
    def __init__(self, offer, keymap_kind, script, timeout, scale=1):
        self.offer, self.keymap_kind, self.script, self.timeout, self.scale = offer, keymap_kind, script, timeout, scale
        self.script_delay = 0.0                           # seconds between the first toplevel frame and the scripted session (--script-delay)
        self.outputs = []                                 # (client, wl_output id)
        self.globals = [(i + 1, iface, PROTO[iface][0]) for i, iface in enumerate(offer)]
        self.clients, self.serial = [], 100
        self.binds, self.counts, self.notes, self.facts = [], {}, [], {}
        self.timers = []                                  # (when, fn)
        self.surfaces = {}                                # (client, id) -> dict
        self.t0 = time.monotonic()
        self.first_frame_at = None
        self.toplevels = []                               # (client, xdg_toplevel id, wl_surface id)
        self.selection = None                             # (client, wl_data_source id, [mime])
        self.device_of = {}                               # client -> [wl_data_device ids]
        self.keyboards, self.pointers = [], []
        self.client_said = []
        self.keymap_fd = None
        self.focus = None

    # -- bookkeeping
    def now_ms(self):
        return int((time.monotonic() - self.t0) * 1000) & 0xFFFFFFFF

    def next_serial(self):
        self.serial += 1
        return self.serial

    def note(self, client, text):
        self.notes.append(f"{time.monotonic() - self.t0:6.2f}s {text}")

    def fact(self, key, value):
        self.facts.setdefault(key, [])
        if value not in self.facts[key]:
            self.facts[key].append(value)

    def log_event(self, client, iface, oid, event, args):
        pass

    def later(self, seconds, fn):
        self.timers.append((time.monotonic() + seconds, fn))

    # -- requests
    def request(self, c, iface, oid, name, args):
        key = f"{iface}.{name}"
        self.counts[key] = self.counts.get(key, 0) + 1
        h = getattr(self, "on_" + key.replace(".", "__"), None)
        if h:
            h(c, oid, *args)

    def on_wl_display__sync(self, c, oid, cb):
        c.send(cb, "done", self.serial)
        c.send(1, "delete_id", cb)
        c.objects.pop(cb, None)

    def on_wl_display__get_registry(self, c, oid, reg):
        for name, iface, ver in self.globals:
            c.send(reg, "global", name, iface, ver)

    def on_wl_registry__bind(self, c, oid, name, new):
        iface, ver, nid = new
        offered = {n: (i, v) for n, i, v in self.globals}
        if name not in offered or offered[name][0] != iface:
            self.note(c, f"bind of global {name} as {iface}: not what was offered")
        elif ver > offered[name][1]:
            self.note(c, f"bind of {iface} at version {ver}, above the {offered[name][1]} offered")
        c.objects[nid] = (iface, ver)
        self.binds.append((iface, ver))
        if iface == "wl_shm":
            for fmt in (0, 1):                         # ARGB8888 and XRGB8888 are the two every compositor must offer
                c.send(nid, "format", fmt)
        elif iface == "wl_seat":
            c.send(nid, "capabilities", 3)            # pointer and keyboard
            if ver >= 2:
                c.send(nid, "name", "seat0")
        elif iface == "wl_output":
            self.outputs.append((c, nid))
            c.send(nid, "geometry", 0, 0, 340, 270, 0, "TouhouOS", "Fairies screen", 0)
            c.send(nid, "mode", 3, 1024 * self.scale, 768 * self.scale, 60000)
            if ver >= 2:
                c.send(nid, "scale", self.scale)
            if ver >= 4:
                c.send(nid, "name", "FAIRY-1")
                c.send(nid, "description", "the Fairies window server's screen")
            if ver >= 2:
                c.send(nid, "done")
        elif iface == "org_kde_kwin_server_decoration_manager":
            c.send(nid, "default_mode", 2)
        elif iface == "wp_presentation":
            c.send(nid, "clock_id", 1)
        elif iface == "xdg_wm_base":
            self.later(0.5, lambda: (c.send(nid, "ping", self.next_serial()) if nid in c.objects else None))

    def on_wl_shm__create_pool(self, c, oid, pool, fd, size):
        st = os.fstat(fd) if fd >= 0 else None
        self.fact("shm pool sizes", size)
        if st:
            self.fact("shm pool files", f"st_size {st.st_size} {'>= size' if st.st_size >= size else '< SIZE'}; "
                                        f"link {os.readlink(f'/proc/self/fd/{fd}') if os.path.exists(f'/proc/self/fd/{fd}') else '?'}")
        self.surfaces[(c, "pool", pool)] = {"fd": fd, "size": size}

    def on_wl_shm_pool__create_buffer(self, c, oid, buf, offset, w, h, stride, fmt):
        self.fact("buffer formats", {0: "ARGB8888", 1: "XRGB8888"}.get(fmt, hex(fmt)))
        self.fact("buffer sizes", f"{w}x{h} stride {stride}")
        self.surfaces[(c, "buffer", buf)] = {"pool": oid, "w": w, "h": h, "fmt": fmt, "offset": offset, "stride": stride}

    def on_wl_shm_pool__resize(self, c, oid, size):
        self.fact("shm pool resizes", size)
        if (c, "pool", oid) in self.surfaces:
            self.surfaces[(c, "pool", oid)]["size"] = size

    def on_wl_compositor__create_surface(self, c, oid, sid):
        self.surfaces[(c, sid)] = {"role": None, "buffer": None, "frames": [], "committed": 0, "scale": 1}

    def surf(self, c, sid):
        return self.surfaces.setdefault((c, sid), {"role": None, "buffer": None, "frames": [], "committed": 0, "scale": 1})

    def on_wl_surface__attach(self, c, oid, buf, x, y):
        self.surf(c, oid)["pending"] = buf

    def on_wl_surface__frame(self, c, oid, cb):
        self.surf(c, oid)["frames"].append(cb)

    def on_wl_surface__set_buffer_scale(self, c, oid, scale):
        self.fact("buffer scales", scale)
        self.surf(c, oid)["scale"] = scale

    def alpha_census(self, c, s, b):
        """How much of an ARGB8888 buffer is not opaque, inside the window geometry and outside it (the client's shadow margin)."""
        pool = self.surfaces.get((c, "pool", b["pool"]))
        if not pool or b["fmt"] != 0 or pool["fd"] < 0:
            return
        stride = b.get("stride", b["w"] * 4)
        try:
            m = mmap.mmap(pool["fd"], pool["size"], mmap.MAP_SHARED, mmap.PROT_READ)
        except (OSError, ValueError):
            return
        gx, gy, gw, gh = s.get("geometry", (0, 0, b["w"], b["h"]))
        sc = s.get("scale", 1)
        x0, x1 = max(0, min(b["w"], gx * sc)), max(0, min(b["w"], (gx + gw) * sc))
        y0, y1 = gy * sc, (gy + gh) * sc
        inside = [0, 0, 0]                                # alpha 0, between, 255
        outside = [0, 0, 0]

        def count(part, seg):
            z, f = seg.count(0), seg.count(255)
            part[0] += z
            part[1] += len(seg) - z - f
            part[2] += f
        for y in range(b["h"]):
            row = m[b["offset"] + y * stride: b["offset"] + y * stride + b["w"] * 4][3::4]   # little-endian ARGB8888: B, G, R, A
            if y0 <= y < y1:
                count(inside, row[x0:x1])
                count(outside, row[:x0])
                count(outside, row[x1:])
            else:
                count(outside, row)
        m.close()
        self.fact("alpha (transparent, partial, opaque pixels) inside / outside the window geometry",
                  f"{s['role']} {b['w']}x{b['h']}: inside {inside}, outside {outside}")

    def on_wl_surface__commit(self, c, oid):
        s = self.surf(c, oid)
        s["committed"] += 1
        if s.get("pending_geometry"):
            s["geometry"] = s.pop("pending_geometry")
        if s["committed"] == 1 or (s.get("role") in ("toplevel", "popup") and not s.get("entered")):
            for oc, out in self.outputs:
                if oc is c and out in c.objects and s.get("role") in ("toplevel", "popup"):
                    c.send(oid, "enter", out)
                    s["entered"] = True
        if "pending" in s:
            buf = s.pop("pending")
            if buf:
                b = self.surfaces.get((c, "buffer", buf))
                self.fact("committed buffers", f"{s['role'] or 'no role'} {b['w']}x{b['h']}" if b else f"{s['role']} (not wl_shm)")
                if b and s["role"] in ("toplevel", "popup") and not s.get("alpha_done"):
                    s["alpha_done"] = True
                    self.alpha_census(c, s, b)
                if s["role"] == "toplevel" and self.first_frame_at is None:
                    self.first_frame_at = time.monotonic()
                    self.note(c, f"first toplevel frame: {b['w']}x{b['h']}" if b else "first toplevel frame")
                    if self.script == "gtk":
                        self.start_script(c, oid)
                if buf in c.objects:
                    self.later(0.005, lambda: c.send(buf, "release") if buf in c.objects else None)
        if s.get("needs_configure"):
            s["needs_configure"] = False
            self.configure(c, oid)
        frames, s["frames"] = s["frames"], []
        for cb in frames:
            self.later(0.016, lambda cb=cb: self.frame_done(c, cb))

    def frame_done(self, c, cb):
        if cb in c.objects:
            c.send(cb, "done", self.now_ms())
            c.send(1, "delete_id", cb)
            c.objects.pop(cb, None)

    def on_xdg_wm_base__get_xdg_surface(self, c, oid, xs, sid):
        self.surfaces[(c, "xdg", xs)] = {"surface": sid}

    def on_xdg_surface__get_toplevel(self, c, oid, tl):
        sid = self.surfaces[(c, "xdg", oid)]["surface"]
        s = self.surf(c, sid)
        s.update(role="toplevel", xdg=oid, toplevel=tl, needs_configure=True)
        self.toplevels.append((c, tl, sid))

    def on_xdg_surface__get_popup(self, c, oid, popup, parent, positioner):
        sid = self.surfaces[(c, "xdg", oid)]["surface"]
        s = self.surf(c, sid)
        pos = self.surfaces.get((c, "positioner", positioner), {})
        s.update(role="popup", xdg=oid, popup=popup, needs_configure=True, positioner=dict(pos))
        self.fact("popups (positioner)", json.dumps(pos, sort_keys=True))
        self.note(c, f"popup {popup} with positioner {pos}")

    def positioner(self, c, oid):
        return self.surfaces.setdefault((c, "positioner", oid), {})

    def on_xdg_wm_base__create_positioner(self, c, oid, p):
        self.positioner(c, p)

    def on_xdg_positioner__set_size(self, c, oid, w, h):
        self.positioner(c, oid)["size"] = [w, h]

    def on_xdg_positioner__set_anchor_rect(self, c, oid, x, y, w, h):
        self.positioner(c, oid)["anchor_rect"] = [x, y, w, h]

    def on_xdg_positioner__set_anchor(self, c, oid, a):
        self.positioner(c, oid)["anchor"] = a

    def on_xdg_positioner__set_gravity(self, c, oid, g):
        self.positioner(c, oid)["gravity"] = g

    def on_xdg_positioner__set_constraint_adjustment(self, c, oid, a):
        self.positioner(c, oid)["constraint_adjustment"] = a

    def on_xdg_positioner__set_offset(self, c, oid, x, y):
        self.positioner(c, oid)["offset"] = [x, y]

    def on_xdg_positioner__set_reactive(self, c, oid):
        self.positioner(c, oid)["reactive"] = True

    def on_xdg_positioner__set_parent_size(self, c, oid, w, h):
        self.positioner(c, oid)["parent_size"] = [w, h]

    def on_xdg_surface__set_window_geometry(self, c, oid, x, y, w, h):
        self.fact("window geometry", f"{x},{y} {w}x{h}")
        sid = self.surfaces.get((c, "xdg", oid), {}).get("surface")
        if sid:
            self.surf(c, sid)["pending_geometry"] = (x, y, w, h)

    def on_xdg_toplevel__set_title(self, c, oid, t):
        self.fact("titles", t)

    def on_xdg_toplevel__set_app_id(self, c, oid, a):
        self.fact("app ids", a)

    def on_xdg_toplevel__set_min_size(self, c, oid, w, h):
        self.fact("min sizes", f"{w}x{h}")

    def on_xdg_popup__grab(self, c, oid, seat, serial):
        self.fact("popup grabs", f"serial {serial}")

    def on_xdg_toplevel__move(self, c, oid, seat, serial):
        self.fact("interactive moves asked (xdg_toplevel.move)", f"serial {serial}")

    def on_xdg_toplevel__resize(self, c, oid, seat, serial, edges):
        self.fact("interactive resizes asked (xdg_toplevel.resize)", f"edges {edges}")

    def on_xdg_toplevel__set_fullscreen(self, c, oid, output):
        self.fact("fullscreen asked", "set_fullscreen")
        s = next((s for k, s in self.surfaces.items() if len(k) == 2 and k[0] is c and s.get("toplevel") == oid), None)
        if s:                                                    # say yes: a configure with the output's size and the fullscreen state (2)
            c.send(oid, "configure", 1024, 768, struct.pack("<II", 2, 4))
            c.send(s["xdg"], "configure", self.next_serial())

    def on_xdg_toplevel__unset_fullscreen(self, c, oid):
        self.fact("fullscreen asked", "unset_fullscreen")

    def on_xwayland_surface_v1__set_serial(self, c, oid, lo, hi):
        self.fact("xwayland_surface_v1.set_serial", "seen")

    def on_zwp_pointer_constraints_v1__lock_pointer(self, c, oid, new, surface, pointer, region, lifetime):
        self.fact("pointer locks asked", f"lifetime {lifetime}")
        c.send(new, "locked")

    def on_zwp_relative_pointer_manager_v1__get_relative_pointer(self, c, oid, new, pointer):
        self.fact("relative pointers asked", "get_relative_pointer")

    def on_wp_viewport__set_destination(self, c, oid, w, h):
        self.fact("viewport destinations", f"{w}x{h}")

    def on_wp_viewport__set_source(self, c, oid, x, y, w, h):
        self.fact("viewport sources", f"{x},{y} {w}x{h}")

    def configure(self, c, sid):
        s = self.surf(c, sid)
        if s["role"] == "toplevel":
            states = struct.pack("<I", 4) if self.focus == (c, sid) else b""     # 4: activated
            c.send(s["toplevel"], "configure", 0, 0, states)
            if c.objects.get(s["toplevel"], ("", 0))[1] >= 4:
                c.send(s["toplevel"], "configure_bounds", 1024, 740)
            if c.objects.get(s["toplevel"], ("", 0))[1] >= 5:
                c.send(s["toplevel"], "wm_capabilities", struct.pack("<III", 1, 2, 4))   # window menu, maximize, fullscreen
        elif s["role"] == "popup":
            p = s.get("positioner", {})
            ax, ay, aw, ah = p.get("anchor_rect", [0, 0, 0, 0])
            w, h = p.get("size", [100, 100])
            ox, oy = p.get("offset", [0, 0])
            c.send(s["popup"], "configure", ax + ox, ay + ah + oy, w, h)
        c.send(s["xdg"], "configure", self.next_serial())

    def on_zxdg_decoration_manager_v1__get_toplevel_decoration(self, c, oid, dec, tl):
        c.send(dec, "configure", 2)

    def on_zxdg_toplevel_decoration_v1__set_mode(self, c, oid, mode):
        self.fact("xdg-decoration modes asked", {1: "client_side", 2: "server_side"}.get(mode, mode))
        c.send(oid, "configure", 2)

    def on_org_kde_kwin_server_decoration_manager__create(self, c, oid, dec, surface):
        c.send(dec, "mode", 2)

    def on_org_kde_kwin_server_decoration__request_mode(self, c, oid, mode):
        self.fact("kde decoration modes asked", {0: "none", 1: "client", 2: "server"}.get(mode, mode))
        c.send(oid, "mode", mode)

    def on_wp_fractional_scale_manager_v1__get_fractional_scale(self, c, oid, fs, surface):
        c.send(fs, "preferred_scale", 120 * self.scale)              # (in 120ths: the output's whole scale)

    def on_zxdg_output_manager_v1__get_xdg_output(self, c, oid, xo, output):
        ver = c.objects[xo][1]
        c.send(xo, "logical_position", 0, 0)
        c.send(xo, "logical_size", 1024, 768)
        if ver >= 2:
            c.send(xo, "name", "FAIRY-1")
            c.send(xo, "description", "the Fairies window server's screen")
        if ver < 3:
            c.send(xo, "done")
        elif output in c.objects and c.objects[output][1] >= 2:
            c.send(output, "done")                               # version 3: the output's own done closes the xdg_output's events too

    def on_xdg_activation_token_v1__commit(self, c, oid):
        c.send(oid, "done", f"probe-token-{self.next_serial()}")

    def on_wp_presentation__feedback(self, c, oid, surface, fb):
        self.later(0.016, lambda: (c.send(fb, "discarded"), c.send(1, "delete_id", fb), c.objects.pop(fb, None)) if fb in c.objects else None)

    def on_wl_seat__get_keyboard(self, c, oid, kb):
        text = keymap_touhouos() if self.keymap_kind == "touhouos" else Xkb().as_string(Xkb().compile_names())
        data = text.encode() + b"\0"
        fd = os.memfd_create("probe-keymap", os.MFD_CLOEXEC)
        os.write(fd, data)
        c.send(kb, "keymap", 1, fd, len(data))
        self.fact("keymap", f"{self.keymap_kind}, {len(data)} bytes")
        if c.objects[kb][1] >= 4:
            c.send(kb, "repeat_info", 25, 600)
        self.keyboards.append((c, kb))

    def on_wl_seat__get_pointer(self, c, oid, ptr):
        self.pointers.append((c, ptr))

    def on_wl_pointer__set_cursor(self, c, oid, serial, surface, hx, hy):
        self.fact("cursors set", "hidden (null surface)" if not surface else f"a surface, hotspot {hx},{hy}")
        if surface:
            self.surf(c, surface)["role"] = "cursor"

    def on_wp_cursor_shape_device_v1__set_shape(self, c, oid, serial, shape):
        self.fact("cursor shapes asked", shape)

    def on_wl_data_device_manager__get_data_device(self, c, oid, dev, seat):
        self.device_of.setdefault(c, []).append(dev)

    def on_wl_data_device_manager__create_data_source(self, c, oid, src):
        self.surfaces[(c, "source", src)] = {"mimes": []}

    def on_wl_data_source__offer(self, c, oid, mime):
        self.surfaces.setdefault((c, "source", oid), {"mimes": []})["mimes"].append(mime)

    def on_wl_data_device__set_selection(self, c, oid, src, serial):
        mimes = self.surfaces.get((c, "source", src), {}).get("mimes", []) if src else []
        self.selection = (c, src, mimes) if src else None
        self.fact("clipboard offers (wl_data_source mime types)", ", ".join(mimes) if src else "(cleared)")

    def on_wl_data_offer__receive(self, c, oid, mime, fd):
        self.fact("clipboard reads (mime asked of the compositor's offer)", mime)
        try:
            os.write(fd, "Gensokyo".encode())
        finally:
            os.close(fd)

    def on_zwp_text_input_v3__enable(self, c, oid):
        self.fact("text-input-v3", "enabled")

    # -- the scripted session (GTK clients)
    def start_script(self, c, sid):
        kbd = [k for cc, k in self.keyboards if cc is c]
        ptr = [p for cc, p in self.pointers if cc is c]
        steps = []
        # where to click: the client may have printed "ENTRY-AT x y w h" (surface coordinates of its text entry)
        def entry_xy():
            for line in reversed(self.client_said):              # the latest report: a toolkit may learn its decoration margins late
                if line.startswith("ENTRY-AT"):
                    x, y, w, h = map(int, line.split()[1:5])
                    return x + w // 2, y + h // 2
            return 100, 100

        def pointer_enter():
            x, y = entry_xy()
            for p in ptr:
                c.send(p, "enter", self.next_serial(), sid, float(x), float(y))
                if c.objects[p][1] >= 5:
                    c.send(p, "frame")

        def keyboard_enter():
            self.focus = (c, sid)
            for k in kbd:
                c.send(k, "enter", self.next_serial(), sid, b"")
                c.send(k, "modifiers", self.next_serial(), 0, 0, 0, 0)
            for d in self.device_of.get(c, []):
                c.send(d, "selection", 0)
            self.configure(c, sid)                    # now activated

        def mods(mask):
            for k in kbd:
                c.send(k, "modifiers", self.next_serial(), mask, 0, 0, 0)

        def key(code, down):
            for k in kbd:
                c.send(k, "key", self.next_serial(), self.now_ms(), code, 1 if down else 0)

        def type_text(text):
            for ch in text:
                code = next((k for k, v in US.items() if ch in v), None)
                if code is None:
                    continue
                shift = US[code][1] == ch and US[code][0] != ch
                if shift:
                    key(EV["lshift"], True)
                    mods(1)
                key(code, True)
                key(code, False)
                if shift:
                    key(EV["lshift"], False)
                    mods(0)

        def chord(code):                               # Ctrl+key
            key(EV["lctrl"], True)
            mods(4)
            key(code, True)
            key(code, False)
            key(EV["lctrl"], False)
            mods(0)

        def read_selection():
            if not self.selection:
                self.note(c, "no selection was set by the client after Ctrl+C")
                return
            sc, src, mimes = self.selection
            mime = next((m for m in mimes if m.startswith("text/plain;charset=utf-8")), mimes[0] if mimes else "text/plain")
            r, w = os.pipe()
            sc.send(src, "send", mime, w)
            sc.flush()
            os.close(w)
            got = b""
            end = time.monotonic() + 2
            while time.monotonic() < end:
                rr, _, _ = select.select([r] + [x.sock for x in self.clients if not x.dead], [], [], 0.05)
                for x in self.clients:
                    if x.sock in rr:
                        x.receive()
                        x.flush()
                if r in rr:
                    chunk = os.read(r, 4096)
                    if not chunk:
                        break
                    got += chunk
            os.close(r)
            self.fact("clipboard text read from the client", got.decode("utf-8", "replace"))

        def offer_selection():
            if self.selection:                         # the compositor's own selection replaces the client's: its source is told so first
                sc, src, _ = self.selection
                if src in sc.objects:
                    sc.send(src, "cancelled")
                self.selection = None
            for d in self.device_of.get(c, []):
                off = c.new_server_id("wl_data_offer", c.objects[d][1])
                c.send(d, "data_offer", off)
                for m in ("text/plain;charset=utf-8", "text/plain", "UTF8_STRING", "TEXT", "STRING"):
                    c.send(off, "offer", m)
                c.send(d, "selection", off)

        def right_click():
            x, y = entry_xy()
            for p in ptr:
                c.send(p, "motion", self.now_ms(), float(x), float(y))
                if c.objects[p][1] >= 5:
                    c.send(p, "frame")
                c.send(p, "button", self.next_serial(), self.now_ms(), BTN_RIGHT, 1)
                if c.objects[p][1] >= 5:
                    c.send(p, "frame")
                c.send(p, "button", self.next_serial(), self.now_ms(), BTN_RIGHT, 0)
                if c.objects[p][1] >= 5:
                    c.send(p, "frame")

        def popup_done():
            for k, s in list(self.surfaces.items()):
                if len(k) == 2 and k[0] is c and s.get("role") == "popup" and s.get("popup") in c.objects:
                    c.send(s["popup"], "popup_done")

        def close():
            for cc, tl, _ in self.toplevels:
                if cc.objects.get(tl, ("",))[0] == "xdg_toplevel":     # (an id that was destroyed may name another object by now)
                    cc.send(tl, "close")

        steps = [(0.3, pointer_enter), (0.5, keyboard_enter), (0.9, lambda: type_text("Hi from the probe")),
                 (1.45, lambda: (key(EV["enter"], True), key(EV["enter"], False))), (1.6, lambda: chord(30)),
                 (1.8, lambda: chord(46)), (2.3, read_selection), (2.6, lambda: (key(EV["end"], True), key(EV["end"], False))),
                 (2.8, offer_selection), (3.0, lambda: chord(47)), (3.6, right_click), (4.6, popup_done), (5.2, close)]
        for t, fn in steps:
            self.later(t + self.script_delay, fn)

    # -- the loop
    def run(self, argv, env):
        rundir = tempfile.mkdtemp(prefix="wlprobe-")
        os.chmod(rundir, 0o700)
        path = os.path.join(rundir, "probe-0")
        ls = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        ls.bind(path)
        ls.listen(8)
        env = dict(env)
        env.update(XDG_RUNTIME_DIR=rundir, WAYLAND_DISPLAY="probe-0")
        for k in ("DISPLAY", "DBUS_SESSION_BUS_ADDRESS", "WAYLAND_SOCKET"):
            env.pop(k, None)
        proc = subprocess.Popen(argv, env=env, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        os.set_blocking(proc.stdout.fileno(), False)
        os.set_blocking(proc.stderr.fileno(), False)
        err, out = b"", b""
        end = time.monotonic() + self.timeout
        exited_at = None
        while time.monotonic() < end:
            socks = [ls] + [c.sock for c in self.clients if not c.dead] + [proc.stdout, proc.stderr]
            wait = 0.02
            if self.timers:
                wait = max(0.0, min(wait, min(t for t, _ in self.timers) - time.monotonic()))
            rr, _, _ = select.select(socks, [], [], wait)
            if ls in rr:
                s, _ = ls.accept()
                self.clients.append(Client(s, self))
            for c in self.clients:
                if not c.dead and c.sock in rr:
                    c.receive()
            for f, which in ((proc.stdout, "out"), (proc.stderr, "err")):
                if f in rr:
                    chunk = f.read() or b""
                    if which == "out":
                        out += chunk
                        self.client_said = out.decode("utf-8", "replace").splitlines()
                    else:
                        err += chunk
            due = [x for x in self.timers if x[0] <= time.monotonic()]
            self.timers = [x for x in self.timers if x[0] > time.monotonic()]
            for _, fn in due:
                try:
                    fn()
                except Exception as e:            # the probe keeps listening whatever a step finds
                    self.note(None, f"script step failed: {e!r}")
            for c in self.clients:
                c.flush()
            if proc.poll() is not None:
                exited_at = exited_at or time.monotonic()
                if time.monotonic() - exited_at > 0.3:
                    break
        if proc.poll() is None:
            proc.kill()
            self.note(None, "the client was still running at the time limit and was killed")
        rest_out, rest_err = proc.communicate()
        out += rest_out or b""
        err += rest_err or b""
        self.client_said = out.decode("utf-8", "replace").splitlines()
        ls.close()
        os.unlink(path)
        return proc.returncode, out.decode("utf-8", "replace"), err.decode("utf-8", "replace")

    def summary(self, rc, out, err):
        binds = {}
        for iface, ver in self.binds:
            binds.setdefault(iface, set()).add(ver)
        return {"exit status": rc, "offered": [g[1] for g in self.globals],
                "bound": {k: sorted(v) for k, v in sorted(binds.items())},
                "offered, not bound": sorted(set(g[1] for g in self.globals) - set(binds)),
                "requests": dict(sorted(self.counts.items())), "facts": self.facts, "notes": self.notes,
                "client stdout": out.splitlines()[-12:], "client stderr": [l for l in err.splitlines() if l.strip()][-25:]}


# ---------------------------------------------------------------------------------------------------------------------------- built-in clients
# How long the built-in GTK clients stay up before they end by themselves ("TIMEOUT"); a slow machine (a guest) may want more.
CLIENT_SECONDS = int(os.environ.get("WAYLAND_PROBE_CLIENT_SECONDS", "15"))


def client_gtk3(app):
    """A GTK 3 window (a label, a text entry, a button), through ctypes: no headers, no build. It prints where its entry is, and its text at the end."""
    gtk, gobj, glib = (ctypes.CDLL(n) for n in ("libgtk-3.so.0", "libgobject-2.0.so.0", "libglib-2.0.so.0"))
    P = ctypes.c_void_p
    for f in ("gtk_window_new", "gtk_box_new", "gtk_label_new", "gtk_entry_new", "gtk_button_new_with_label", "gtk_application_new",
              "gtk_application_window_new"):
        getattr(gtk, f).restype = P
    gtk.gtk_entry_get_text.restype = ctypes.c_char_p
    CB2 = ctypes.CFUNCTYPE(None, P, P)
    SRC = ctypes.CFUNCTYPE(ctypes.c_int, P)
    keep = []
    entry = None

    class Alloc(ctypes.Structure):
        _fields_ = [("x", ctypes.c_int), ("y", ctypes.c_int), ("w", ctypes.c_int), ("h", ctypes.c_int)]

    def report(_):
        a = Alloc()
        gtk.gtk_widget_get_allocation(P(entry), ctypes.byref(a))
        if a.w <= 1:
            return 1                                   # not laid out yet: ask again
        print(f"ENTRY-AT {a.x} {a.y} {a.w} {a.h}", flush=True)
        return 0

    def changed(e, d):
        print("ENTRY-TEXT", repr(gtk.gtk_entry_get_text(P(e)).decode("utf-8", "replace")), flush=True)

    def build(win):
        nonlocal entry
        gtk.gtk_window_set_title(P(win), b"Probe window")
        gtk.gtk_window_set_default_size(P(win), 360, 160)
        box = gtk.gtk_box_new(1, 6)
        entry = gtk.gtk_entry_new()
        keep.append(CB2(changed))
        gobj.g_signal_connect_data(P(entry), b"changed", keep[-1], None, None, 0)
        for w in (gtk.gtk_label_new(b"Hello from GTK 3"), entry, gtk.gtk_button_new_with_label(b"A button")):
            gtk.gtk_box_pack_start(P(box), P(w), 0, 0, 0)
        gtk.gtk_container_add(P(win), P(box))
        gtk.gtk_widget_show_all(P(win))
        keep.append(SRC(report))
        glib.g_timeout_add(100, keep[-1], None)

    if not app:
        if not gtk.gtk_init_check(None, None):
            print("gtk_init_check failed: no display", flush=True)
            return 1
        win = gtk.gtk_window_new(0)
        keep.append(CB2(lambda w, d: gtk.gtk_main_quit()))
        gobj.g_signal_connect_data(P(win), b"destroy", keep[-1], None, None, 0)
        build(win)
        keep.append(SRC(lambda _: (print("TIMEOUT", flush=True), gtk.gtk_main_quit(), 0)[2]))
        glib.g_timeout_add(CLIENT_SECONDS * 1000, keep[-1], None)
        gtk.gtk_main()
        return 0
    appobj = gtk.gtk_application_new(b"org.touhouos.WaylandProbe", 0)

    def activate(a, d):
        build(gtk.gtk_application_window_new(P(a)))
    keep.append(CB2(activate))
    gobj.g_signal_connect_data(P(appobj), b"activate", keep[-1], None, None, 0)
    gio = ctypes.CDLL("libgio-2.0.so.0")
    return gio.g_application_run(P(appobj), 0, None)


def client_egl():
    """EGL on Wayland with GLES 2 through ctypes: a surface without a role (enough to see what Mesa asks of a compositor), five frames, the renderer's name."""
    wl, wegl, egl = (ctypes.CDLL(n) for n in ("libwayland-client.so.0", "libwayland-egl.so.1", "libEGL.so.1"))
    P, U = ctypes.c_void_p, ctypes.c_uint32
    wl.wl_display_connect.restype = P
    wl.wl_proxy_marshal_flags.restype = P
    wl.wl_proxy_get_version.restype = U
    wegl.wl_egl_window_create.restype = P
    for f in ("eglGetPlatformDisplay", "eglChooseConfig", "eglCreateContext", "eglCreateWindowSurface", "eglGetProcAddress", "eglQueryString"):
        getattr(egl, f).restype = P if f != "eglQueryString" else ctypes.c_char_p
    egl.eglGetPlatformDisplay.argtypes = [U, P, P]
    disp = wl.wl_display_connect(None)
    if not disp:
        print("no Wayland display", flush=True)
        return 1
    iface = lambda n: P(ctypes.addressof(ctypes.c_char.in_dll(wl, n)))
    reg = wl.wl_proxy_marshal_flags(P(disp), 1, iface("wl_registry_interface"), U(1), U(0), P(None))
    found = {}
    GLOBAL = ctypes.CFUNCTYPE(None, P, P, U, ctypes.c_char_p, U)
    REMOVE = ctypes.CFUNCTYPE(None, P, P, U)

    class Listener(ctypes.Structure):
        _fields_ = [("g", GLOBAL), ("r", REMOVE)]
    lis = Listener(GLOBAL(lambda d, r, name, i, v: found.__setitem__(i.decode(), (name, v))), REMOVE(lambda d, r, n: None))
    wl.wl_proxy_add_listener(P(reg), ctypes.byref(lis), None)
    wl.wl_display_roundtrip(P(disp))
    name, ver = found["wl_compositor"]
    comp = wl.wl_proxy_marshal_flags(P(reg), 0, iface("wl_compositor_interface"), U(min(ver, 4)), U(0), U(name), ctypes.c_char_p(b"wl_compositor"),
                                     U(min(ver, 4)), P(None))
    surf = wl.wl_proxy_marshal_flags(P(comp), 0, iface("wl_surface_interface"), U(wl.wl_proxy_get_version(P(comp))), U(0), P(None))
    win = wegl.wl_egl_window_create(P(surf), 256, 256)
    d = egl.eglGetPlatformDisplay(0x31D8, P(disp), None)      # EGL_PLATFORM_WAYLAND_KHR
    major, minor = ctypes.c_int(), ctypes.c_int()
    if not egl.eglInitialize(P(d), ctypes.byref(major), ctypes.byref(minor)):
        print("eglInitialize failed", hex(egl.eglGetError()), flush=True)
        return 1
    egl.eglBindAPI(0x30A0)                                     # EGL_OPENGL_ES_API
    attrs = (ctypes.c_int * 13)(0x3033, 4, 0x3024, 8, 0x3023, 8, 0x3022, 8, 0x3040, 4, 0x3038, 0, 0)
    cfg, n = P(), ctypes.c_int()
    egl.eglChooseConfig(P(d), attrs, ctypes.byref(cfg), 1, ctypes.byref(n))
    ctx = egl.eglCreateContext(P(d), cfg, None, (ctypes.c_int * 3)(0x3098, 2, 0x3038))
    es = egl.eglCreateWindowSurface(P(d), cfg, P(win), None)
    egl.eglMakeCurrent(P(d), P(es), P(es), P(ctx))
    gp = lambda n, t: t(egl.eglGetProcAddress(n))
    clear_color = gp(b"glClearColor", ctypes.CFUNCTYPE(None, ctypes.c_float, ctypes.c_float, ctypes.c_float, ctypes.c_float))
    clear = gp(b"glClear", ctypes.CFUNCTYPE(None, U))
    get_string = gp(b"glGetString", ctypes.CFUNCTYPE(ctypes.c_char_p, U))
    print("EGL", egl.eglQueryString(P(d), 0x3053), egl.eglQueryString(P(d), 0x3054), flush=True)
    print("GL_RENDERER", get_string(0x1F01), "GL_VERSION", get_string(0x1F02), flush=True)
    t = time.monotonic()
    for i in range(5):
        clear_color(0.78, 0.06, 0.18, 1.0)
        clear(0x4000)
        egl.eglSwapBuffers(P(d), P(es))
    print(f"5 frames in {time.monotonic() - t:.3f} s", flush=True)
    return 0


def client_gtk4():
    """The GTK 3 client's window in GTK 4 (a label, an entry, a button), through ctypes. It prints where its entry is in surface coordinates (the window's
    offset in its surface, the shadow margin of client-side decorations, included) and its text whenever it changes."""
    gtk, gobj, glib = (ctypes.CDLL(n) for n in ("libgtk-4.so.1", "libgobject-2.0.so.0", "libglib-2.0.so.0"))
    P, D = ctypes.c_void_p, ctypes.c_double
    for f in ("gtk_window_new", "gtk_box_new", "gtk_label_new", "gtk_entry_new", "gtk_button_new_with_label", "gtk_widget_get_native"):
        getattr(gtk, f).restype = P
    gtk.gtk_editable_get_text.restype = ctypes.c_char_p
    glib.g_main_loop_new.restype = P
    CB2 = ctypes.CFUNCTYPE(None, P, P)
    CLOSE = ctypes.CFUNCTYPE(ctypes.c_int, P, P)
    SRC = ctypes.CFUNCTYPE(ctypes.c_int, P)
    keep = []
    gtk.gtk_init()
    win = gtk.gtk_window_new()
    gtk.gtk_window_set_title(P(win), b"Probe window")
    gtk.gtk_window_set_default_size(P(win), 360, 160)
    box = gtk.gtk_box_new(1, 6)
    entry = gtk.gtk_entry_new()
    for w in (gtk.gtk_label_new(b"Hello from GTK 4"), entry, gtk.gtk_button_new_with_label(b"A button")):
        gtk.gtk_box_append(P(box), P(w))
    gtk.gtk_window_set_child(P(win), P(box))
    loop = glib.g_main_loop_new(None, 0)

    def changed(e, d):
        print("ENTRY-TEXT", repr(gtk.gtk_editable_get_text(P(e)).decode("utf-8", "replace")), flush=True)

    def report(_):
        w, h = gtk.gtk_widget_get_width(P(entry)), gtk.gtk_widget_get_height(P(entry))
        if w <= 1:
            return 1
        x, y, sx, sy = D(), D(), D(), D()
        gtk.gtk_widget_translate_coordinates(P(entry), P(win), D(0), D(0), ctypes.byref(x), ctypes.byref(y))
        gtk.gtk_native_get_surface_transform(P(gtk.gtk_widget_get_native(P(entry))), ctypes.byref(sx), ctypes.byref(sy))
        print(f"ENTRY-AT {int(sx.value + x.value)} {int(sy.value + y.value)} {w} {h}", flush=True)
        return 0
    keep += [CB2(changed), CLOSE(lambda w, d: (glib.g_main_loop_quit(P(loop)), 0)[1]), SRC(report),
             SRC(lambda _: (print("TIMEOUT", flush=True), glib.g_main_loop_quit(P(loop)), 0)[2])]
    gobj.g_signal_connect_data(P(entry), b"changed", keep[0], None, None, 0)
    gobj.g_signal_connect_data(P(win), b"close-request", keep[1], None, None, 0)
    glib.g_timeout_add(100, keep[2], None)
    glib.g_timeout_add(CLIENT_SECONDS * 1000, keep[3], None)
    gtk.gtk_window_present(P(win))
    glib.g_main_loop_run(P(loop))
    return 0


# Qt 6 and SDL 2 clients: small programs of the same shape as the GTK ones, compiled on first use into build/wayland/ with the distribution's headers
# (qt6-base-dev, libsdl2-dev) through pkg-config. They print ENTRY-AT (where the probe should click) and what they receive.
QT6_SOURCE = r"""
#include <QApplication>
#include <QLabel>
#include <QLineEdit>
#include <QPushButton>
#include <QTimer>
#include <QVBoxLayout>
#include <QWidget>
#include <QWindow>
#include <cstdio>
int main(int argc, char **argv) {
    QApplication app(argc, argv);
    QWidget w;
    w.setWindowTitle("Probe window");
    auto *lay = new QVBoxLayout(&w);
    auto *edit = new QLineEdit;
    lay->addWidget(new QLabel("Hello from Qt 6"));
    lay->addWidget(edit);
    lay->addWidget(new QPushButton("A button"));
    w.resize(360, 160);
    QObject::connect(edit, &QLineEdit::textChanged, [](const QString &t) { std::printf("ENTRY-TEXT '%s'\n", t.toUtf8().constData()); std::fflush(stdout); });
    w.show();
    auto report = [&] {
        QPoint p = edit->mapTo(&w, QPoint(0, 0));
        QMargins m = w.windowHandle() ? w.windowHandle()->frameMargins() : QMargins();
        std::printf("PLATFORM %s\nENTRY-AT %d %d %d %d\n", qPrintable(QGuiApplication::platformName()), p.x() + m.left(), p.y() + m.top(), edit->width(), edit->height());
        std::fflush(stdout);
    };
    QTimer::singleShot(400, report);
    QTimer::singleShot(1500, report);                      // again once the decorations are settled (server-side ones have no margins)
    QTimer::singleShot(15000, &app, &QApplication::quit);
    return app.exec();
}
"""

SDL2_SOURCE = r"""
#include <SDL.h>
#include <stdio.h>
#include <string.h>
int main(int argc, char **argv) {
    if (SDL_Init(SDL_INIT_VIDEO) != 0) { printf("SDL_Init: %s\n", SDL_GetError()); return 1; }
    printf("SDL video driver: %s\n", SDL_GetCurrentVideoDriver());
    SDL_Window *w = SDL_CreateWindow("Probe window", SDL_WINDOWPOS_UNDEFINED, SDL_WINDOWPOS_UNDEFINED, 320, 200, SDL_WINDOW_RESIZABLE);
    if (!w) { printf("SDL_CreateWindow: %s\n", SDL_GetError()); return 1; }
    const char *mode = argc > 1 ? argv[1] : "renderer";
    SDL_Renderer *r = NULL;
    SDL_Surface *s = NULL;
    if (!strcmp(mode, "surface")) {
        s = SDL_GetWindowSurface(w);
        printf("window surface: %s\n", s ? "yes" : SDL_GetError());
    } else {
        r = SDL_CreateRenderer(w, -1, !strcmp(mode, "software") ? SDL_RENDERER_SOFTWARE : 0);
        SDL_RendererInfo info;
        if (r && SDL_GetRendererInfo(r, &info) == 0) printf("renderer: %s\n", info.name);
        else printf("renderer: none (%s)\n", SDL_GetError());
    }
    printf("ENTRY-AT 100 80 10 10\n");
    fflush(stdout);
    SDL_StartTextInput();
    Uint32 t0 = SDL_GetTicks();
    int frames = 0, phase = 0;
    for (;;) {
        SDL_Event e;
        while (SDL_PollEvent(&e)) {
            if (e.type == SDL_QUIT) { printf("QUIT after %d frames\n", frames); fflush(stdout); SDL_Quit(); return 0; }
            if (e.type == SDL_TEXTINPUT) printf("TEXT '%s'\n", e.text.text);
            if (e.type == SDL_KEYDOWN) printf("KEY %s\n", SDL_GetKeyName(e.key.keysym.sym));
            if (e.type == SDL_MOUSEBUTTONDOWN) printf("BUTTON %d at %d,%d\n", e.button.button, e.button.x, e.button.y);
            fflush(stdout);
        }
        Uint32 t = SDL_GetTicks() - t0;
        if (phase == 0 && t > 6000) { phase = 1; printf("relative mouse: %d\n", SDL_SetRelativeMouseMode(SDL_TRUE)); fflush(stdout); }
        if (phase == 1 && t > 7000) { phase = 2; SDL_SetRelativeMouseMode(SDL_FALSE); printf("fullscreen: %d\n", SDL_SetWindowFullscreen(w, SDL_WINDOW_FULLSCREEN_DESKTOP)); fflush(stdout); }
        if (phase == 2 && t > 8000) { phase = 3; SDL_SetWindowFullscreen(w, 0); }
        if (r) { SDL_SetRenderDrawColor(r, 200, 16, 46, 255); SDL_RenderClear(r); SDL_RenderPresent(r); }
        else if (s) { s = SDL_GetWindowSurface(w); SDL_FillRect(s, NULL, SDL_MapRGB(s->format, 200, 16, 46)); SDL_UpdateWindowSurface(w); }
        else SDL_Delay(16);
        frames++;
        if (t > 15000) { printf("TIMEOUT after %d frames\n", frames); break; }
    }
    SDL_Quit();
    return 0;
}
"""


def client_xwayland(mode):
    """Xwayland of the distribution as a client: `rootful` (one 640x480 window holding the X screen) with an xterm that reads one line and writes it to a file,
    `rootless` (every X window a surface of its own; there is no X window manager here, so nothing gives those surfaces a role) with an xterm, or `glxgears`
    (rootful, glxgears drawing through the X program's own Mesa). PROBE_CENSUS=path of tools/linuxcensus.c's build wraps Xwayland and the X program in it; the
    two censuses are written to build/wayland/census-xwayland-MODE.txt and census-xclient-MODE.txt."""
    num = 20 + os.getpid() % 60
    disp = f":{num}"
    out_dir = os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "build", "wayland")
    census = os.environ.get("PROBE_CENSUS")
    # The listening socket is made here and handed over with -listenfd, as a compositor that starts Xwayland does: an abstract one (Xlib tries
    # @/tmp/.X11-unix/XN first), so no /tmp/.X11-unix is needed (WSLg's has mode 0777, and Xwayland refuses a directory without the sticky bit).
    ls = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    ls.bind(f"\0/tmp/.X11-unix/X{num}")
    ls.listen(16)
    args = ["Xwayland", disp, "-listenfd", str(ls.fileno())] + (["-rootless"] if mode == "rootless" else ["-geometry", "640x480"])
    if mode == "glxgears":
        args.append("-terminate")                                # (it ends with its last client, so a census of it ends normally and prints)
    args += os.environ.get("PROBE_XWAYLAND_ARGS", "").split()   # e.g. "-extension MIT-SHM"
    cx = open(os.path.join(out_dir, f"census-xwayland-{mode}.txt"), "w") if census else subprocess.DEVNULL
    xw = subprocess.Popen(([census] if census else []) + args, stdout=cx, stderr=subprocess.PIPE, pass_fds=(ls.fileno(),))
    ls.close()
    t0 = time.monotonic()
    while time.monotonic() - t0 < 2.5 and xw.poll() is None:     # (the socket listens from the start: X clients that come early wait in its backlog)
        time.sleep(0.1)
    print(f"XWAYLAND {disp} {'running' if xw.poll() is None else 'ENDED'} after {time.monotonic() - t0:.2f} s", flush=True)
    env = dict(os.environ, DISPLAY=disp)
    read_file = f"/tmp/probe-xterm-{os.getpid()}.txt"
    if mode == "glxgears":
        prog = ["timeout", "-s", "INT", "11", "glxgears", "-info"]  # (glxgears has no time limit of its own; ended by a signal it handles, a census still prints)
        prog += os.environ.get("PROBE_X_CLIENT_ARGS", "").split()   # e.g. "-geometry 1200x900": a scene that fills many pixels
    else:
        prog = ["xterm", "-geometry", "70x12+0+0", "-e", "sh", "-c", f"read line; echo \"XTERM-READ $line\" > {read_file}; sleep 30"]
    cc = open(os.path.join(out_dir, f"census-xclient-{mode}.txt"), "w") if census else None
    cl = subprocess.Popen(([census] if census else []) + prog, env=env, stdout=cc or subprocess.PIPE, stderr=subprocess.PIPE if cc else subprocess.STDOUT)
    print("ENTRY-AT 100 50 10 10", flush=True)
    end = time.monotonic() + (16 if mode == "glxgears" else 13)
    while time.monotonic() < end and xw.poll() is None:
        time.sleep(0.2)
    if mode == "glxgears":                                       # let the client end by itself and Xwayland follow it
        try:
            cl.wait(timeout=5)
            xw.wait(timeout=5)
        except subprocess.TimeoutExpired:
            pass
    cl.terminate()
    try:
        cout = cl.communicate(timeout=5)[0]
    except subprocess.TimeoutExpired:
        cl.kill()
        cout = cl.communicate()[0]
    xw.terminate()
    try:
        xerr = xw.communicate(timeout=5)[1]
    except subprocess.TimeoutExpired:
        xw.kill()
        xerr = xw.communicate()[1]
    if cout and not cc:
        for line in cout.decode("utf-8", "replace").splitlines()[-12:]:
            print("CLIENT", line, flush=True)
    if os.path.exists(read_file):
        print(open(read_file).read().strip(), flush=True)
        os.unlink(read_file)
    log = [l for l in (xerr or b"").decode("utf-8", "replace").splitlines() if "Could not resolve keysym" not in l]
    for line in log[-25:]:                                       # (xkbcomp's warnings about XF86 keysyms its table lacks are left out: there are dozens)
        print("XWAYLAND-LOG", line, flush=True)
    print(f"XWAYLAND exit {xw.returncode}", flush=True)
    return 0


def compiled_client(name, source, compiler, pkg):
    """build/wayland/NAME, compiled from `source` with the distribution's compiler and the flags pkg-config gives for `pkg` (rebuilt when the source changes)."""
    out = os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "build", "wayland")
    os.makedirs(out, exist_ok=True)
    src = os.path.join(out, name + (".cpp" if compiler == "g++" else ".c"))
    exe = os.path.join(out, name)
    same = False
    if os.path.exists(exe) and os.path.exists(src):
        with open(src) as f:
            same = f.read() == source
    if not same:
        with open(src, "w") as f:
            f.write(source)
        flags = subprocess.run(["pkg-config", "--cflags", "--libs", pkg], capture_output=True, text=True, check=True).stdout.split()
        extra = ["-std=c++17", "-fPIC"] if compiler == "g++" else []
        subprocess.run([compiler, "-O1", *extra, "-o", exe, src, *flags], check=True)
    return exe


# ---------------------------------------------------------------------------------------------------------------------------- main
def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("--offer", default="all")
    ap.add_argument("--without", default="")
    ap.add_argument("--keymap", default="touhouos", choices=["touhouos", "xkb"])
    ap.add_argument("--script", default=None, choices=["none", "gtk"])
    ap.add_argument("--timeout", type=float, default=20)
    ap.add_argument("--scale", type=int, default=1)
    ap.add_argument("--script-delay", type=float, default=None, help="start the scripted session this many seconds after the first frame (xwayland: 4)")
    ap.add_argument("--json")
    ap.add_argument("--client", choices=["gtk3", "gtk3app", "egl", "gtk4", "qt6", "sdl2", "xwayland", "xwayland-rootless", "xwayland-glxgears"])
    ap.add_argument("--client-arg", help="an argument for the client (sdl2: renderer, software or surface)")
    ap.add_argument("--as-client", choices=["gtk3", "gtk3app", "egl", "gtk4", "xwayland", "xwayland-rootless", "xwayland-glxgears"], help=argparse.SUPPRESS)
    ap.add_argument("--check-keymap", action="store_true")
    ap.add_argument("--keymap-header", metavar="FILE")
    ap.add_argument("--selfcheck", action="store_true")
    ap.add_argument("--table-check", metavar="CENSUS")
    ap.add_argument("program", nargs=argparse.REMAINDER)
    a = ap.parse_args()
    if a.table_check:
        return table_check(a.table_check)
    if a.as_client:
        return {"gtk3": lambda: client_gtk3(False), "gtk3app": lambda: client_gtk3(True), "egl": client_egl, "gtk4": client_gtk4,
                "xwayland": lambda: client_xwayland("rootful"), "xwayland-rootless": lambda: client_xwayland("rootless"),
                "xwayland-glxgears": lambda: client_xwayland("glxgears")}[a.as_client]()
    if a.check_keymap:
        return check_keymap()
    if a.keymap_header:
        return keymap_header(a.keymap_header)
    if a.selfcheck:
        return selfcheck()
    if a.offer == "all":
        offer = GLOBALS_CORE + GLOBALS_EXTRA
    elif a.offer == "core":
        offer = list(GLOBALS_CORE)
    else:
        offer = a.offer.split(",")
    leave = set(filter(None, a.without.split(",")))
    offer = [i for i in offer if i not in leave]
    if a.client == "qt6":
        program = [compiled_client("qt6-client", QT6_SOURCE, "g++", "Qt6Widgets")]
    elif a.client == "sdl2":
        program = [compiled_client("sdl2-client", SDL2_SOURCE, "gcc", "sdl2")] + ([a.client_arg] if a.client_arg else [])
    elif a.client:
        program = [sys.executable, os.path.abspath(__file__), "--as-client", a.client]
    else:
        program = a.program[1:] if a.program[:1] == ["--"] else a.program
    if not program:
        ap.error("no client: give --client or -- PROGRAM")
    script = a.script or ("gtk" if a.client in ("gtk3", "gtk3app", "gtk4", "qt6", "sdl2", "xwayland") else "none")
    p = Probe(offer, a.keymap, script, a.timeout, a.scale)
    p.script_delay = a.script_delay if a.script_delay is not None else (4.0 if a.client == "xwayland" else 0.0)
    rc, out, err = p.run(program, os.environ)
    s = p.summary(rc, out, err)
    print(json.dumps(s, indent=1, ensure_ascii=False))
    if a.json:
        with open(a.json, "w") as f:
            json.dump(s, f, indent=1, ensure_ascii=False)
        with open(a.json + ".out", "w") as f:                   # the client's whole output (a census of its system calls goes there)
            f.write(out)
    return 0


def table_check(census_file):
    """Which of the system calls in a census (tools/linuxcensus.c's "S <nr> <name> <count>" lines) the Linux personality's table lacks:
    kernel/linux/numbers.h gives the numbers, the [LNX_x] = NATIVE(...)/OWN(...) entries of kernel/linux/syscall.c the ones that are answered."""
    import re
    root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    nums = dict(re.findall(r"#define\s+LNX_(\w+)\s+(\d+)", open(os.path.join(root, "kernel/linux/numbers.h")).read()))
    answered = {int(nums[n]) for n in re.findall(r"\[LNX_(\w+)\]\s*=\s*(?:NATIVE|OWN)\(", open(os.path.join(root, "kernel/linux/syscall.c")).read())
                if n in nums}
    rows = [l.split() for l in open(census_file) if l.startswith("S ")]
    calls = sorted(((int(r[1]), r[2], int(r[3])) for r in rows), key=lambda r: -r[2])
    missing = [(nr, name, n) for nr, name, n in calls if nr not in answered]
    print(f"{len(calls)} different system calls, {sum(n for _, _, n in calls)} made; the Linux table answers {len(calls) - len(missing)} of them")
    for nr, name, n in missing:
        print(f"  missing: {name} ({nr}), {n} times")
    return 0


if __name__ == "__main__":
    sys.exit(main())
