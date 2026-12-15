/* The interface tables: every request and event of the interfaces the bridge offers, in opcode order, with its signature (bridge.h says how to read
 * one). Written by hand from the protocols' XML specifications; tools/wayland-probe.py has the same tables in Python, and its --selfcheck compares the
 * core ones with the tables libwayland-client exports. The version is the highest the bridge offers. */
#include "bridge.h"

#define R(n, s)    { n, s, NULL }
#define RN(n, s, t) { n, s, &t }
#define LEN(x)     ((int)(sizeof x / sizeof x[0]))
#define IFACE(var, name, ver, req, ev) const Iface var = { name, ver, LEN(req), req, LEN(ev), ev }
#define IFACE_NOREQ(var, name, ver, ev) const Iface var = { name, ver, 0, NULL, LEN(ev), ev }
#define IFACE_NOEV(var, name, ver, req) const Iface var = { name, ver, LEN(req), req, 0, NULL }

static const WlMsg display_req[] = { RN("sync", "n", if_wl_callback), RN("get_registry", "n", if_wl_registry) };
static const WlMsg display_ev[] = { R("error", "ous"), R("delete_id", "u") };
IFACE(if_wl_display, "wl_display", 1, display_req, display_ev);

static const WlMsg registry_req[] = { R("bind", "uN") };
static const WlMsg registry_ev[] = { R("global", "usu"), R("global_remove", "u") };
IFACE(if_wl_registry, "wl_registry", 1, registry_req, registry_ev);

static const WlMsg callback_ev[] = { R("done", "u") };
IFACE_NOREQ(if_wl_callback, "wl_callback", 1, callback_ev);

static const WlMsg compositor_req[] = { RN("create_surface", "n", if_wl_surface), RN("create_region", "n", if_wl_region) };
IFACE_NOEV(if_wl_compositor, "wl_compositor", 6, compositor_req);

static const WlMsg shm_pool_req[] = { RN("create_buffer", "niiiiu", if_wl_buffer), R("destroy", ""), R("resize", "i") };
IFACE_NOEV(if_wl_shm_pool, "wl_shm_pool", 1, shm_pool_req);

static const WlMsg shm_req[] = { RN("create_pool", "nhi", if_wl_shm_pool) };   /* release is version 2, which libwayland 1.22 does not have yet */
static const WlMsg shm_ev[] = { R("format", "u") };
IFACE(if_wl_shm, "wl_shm", 1, shm_req, shm_ev);

static const WlMsg buffer_req[] = { R("destroy", "") };
static const WlMsg buffer_ev[] = { R("release", "") };
IFACE(if_wl_buffer, "wl_buffer", 1, buffer_req, buffer_ev);

static const WlMsg data_offer_req[] = { R("accept", "u?s"), R("receive", "sh"), R("destroy", ""), R("finish", ""), R("set_actions", "uu") };
static const WlMsg data_offer_ev[] = { R("offer", "s"), R("source_actions", "u"), R("action", "u") };
IFACE(if_wl_data_offer, "wl_data_offer", 3, data_offer_req, data_offer_ev);

static const WlMsg data_source_req[] = { R("offer", "s"), R("destroy", ""), R("set_actions", "u") };
static const WlMsg data_source_ev[] = { R("target", "?s"), R("send", "sh"), R("cancelled", ""), R("dnd_drop_performed", ""), R("dnd_finished", ""),
                                        R("action", "u") };
IFACE(if_wl_data_source, "wl_data_source", 3, data_source_req, data_source_ev);

static const WlMsg data_device_req[] = { R("start_drag", "?oo?ou"), R("set_selection", "?ou"), R("release", "") };
static const WlMsg data_device_ev[] = { RN("data_offer", "n", if_wl_data_offer), R("enter", "uoff?o"), R("leave", ""), R("motion", "uff"), R("drop", ""),
                                        R("selection", "?o") };
IFACE(if_wl_data_device, "wl_data_device", 3, data_device_req, data_device_ev);

static const WlMsg data_device_manager_req[] = { RN("create_data_source", "n", if_wl_data_source), RN("get_data_device", "no", if_wl_data_device) };
IFACE_NOEV(if_wl_data_device_manager, "wl_data_device_manager", 3, data_device_manager_req);

static const WlMsg surface_req[] = { R("destroy", ""), R("attach", "?oii"), R("damage", "iiii"), RN("frame", "n", if_wl_callback), R("set_opaque_region", "?o"),
                                     R("set_input_region", "?o"), R("commit", ""), R("set_buffer_transform", "i"), R("set_buffer_scale", "i"),
                                     R("damage_buffer", "iiii"), R("offset", "ii") };
static const WlMsg surface_ev[] = { R("enter", "o"), R("leave", "o"), R("preferred_buffer_scale", "i"), R("preferred_buffer_transform", "u") };
IFACE(if_wl_surface, "wl_surface", 6, surface_req, surface_ev);

static const WlMsg seat_req[] = { RN("get_pointer", "n", if_wl_pointer), RN("get_keyboard", "n", if_wl_keyboard), RN("get_touch", "n", if_wl_touch),
                                  R("release", "") };
static const WlMsg seat_ev[] = { R("capabilities", "u"), R("name", "s") };
IFACE(if_wl_seat, "wl_seat", 9, seat_req, seat_ev);

static const WlMsg pointer_req[] = { R("set_cursor", "u?oii"), R("release", "") };
static const WlMsg pointer_ev[] = { R("enter", "uoff"), R("leave", "uo"), R("motion", "uff"), R("button", "uuuu"), R("axis", "uuf"), R("frame", ""),
                                    R("axis_source", "u"), R("axis_stop", "uu"), R("axis_discrete", "ui"), R("axis_value120", "ui"),
                                    R("axis_relative_direction", "uu") };
IFACE(if_wl_pointer, "wl_pointer", 9, pointer_req, pointer_ev);

static const WlMsg keyboard_req[] = { R("release", "") };
static const WlMsg keyboard_ev[] = { R("keymap", "uhu"), R("enter", "uoa"), R("leave", "uo"), R("key", "uuuu"), R("modifiers", "uuuuu"),
                                     R("repeat_info", "ii") };
IFACE(if_wl_keyboard, "wl_keyboard", 9, keyboard_req, keyboard_ev);

static const WlMsg touch_req[] = { R("release", "") };
static const WlMsg touch_ev[] = { R("down", "uuoiff"), R("up", "uui"), R("motion", "uiff"), R("frame", ""), R("cancel", ""), R("shape", "iff"),
                                  R("orientation", "if") };
IFACE(if_wl_touch, "wl_touch", 9, touch_req, touch_ev);

static const WlMsg output_req[] = { R("release", "") };
static const WlMsg output_ev[] = { R("geometry", "iiiiissi"), R("mode", "uiii"), R("done", ""), R("scale", "i"), R("name", "s"), R("description", "s") };
IFACE(if_wl_output, "wl_output", 4, output_req, output_ev);

static const WlMsg region_req[] = { R("destroy", ""), R("add", "iiii"), R("subtract", "iiii") };
IFACE_NOEV(if_wl_region, "wl_region", 1, region_req);

static const WlMsg wm_base_req[] = { R("destroy", ""), RN("create_positioner", "n", if_xdg_positioner), RN("get_xdg_surface", "no", if_xdg_surface),
                                     R("pong", "u") };
static const WlMsg wm_base_ev[] = { R("ping", "u") };
IFACE(if_xdg_wm_base, "xdg_wm_base", 6, wm_base_req, wm_base_ev);

static const WlMsg positioner_req[] = { R("destroy", ""), R("set_size", "ii"), R("set_anchor_rect", "iiii"), R("set_anchor", "u"), R("set_gravity", "u"),
                                        R("set_constraint_adjustment", "u"), R("set_offset", "ii"), R("set_reactive", ""), R("set_parent_size", "ii"),
                                        R("set_parent_configure", "u") };
IFACE_NOEV(if_xdg_positioner, "xdg_positioner", 6, positioner_req);

static const WlMsg xdg_surface_req[] = { R("destroy", ""), RN("get_toplevel", "n", if_xdg_toplevel), RN("get_popup", "n?oo", if_xdg_popup),
                                         R("set_window_geometry", "iiii"), R("ack_configure", "u") };
static const WlMsg xdg_surface_ev[] = { R("configure", "u") };
IFACE(if_xdg_surface, "xdg_surface", 6, xdg_surface_req, xdg_surface_ev);

static const WlMsg toplevel_req[] = { R("destroy", ""), R("set_parent", "?o"), R("set_title", "s"), R("set_app_id", "s"), R("show_window_menu", "ouii"),
                                      R("move", "ou"), R("resize", "ouu"), R("set_max_size", "ii"), R("set_min_size", "ii"), R("set_maximized", ""),
                                      R("unset_maximized", ""), R("set_fullscreen", "?o"), R("unset_fullscreen", ""), R("set_minimized", "") };
static const WlMsg toplevel_ev[] = { R("configure", "iia"), R("close", ""), R("configure_bounds", "ii"), R("wm_capabilities", "a") };
IFACE(if_xdg_toplevel, "xdg_toplevel", 6, toplevel_req, toplevel_ev);

static const WlMsg popup_req[] = { R("destroy", ""), R("grab", "ou"), R("reposition", "ou") };
static const WlMsg popup_ev[] = { R("configure", "iiii"), R("popup_done", ""), R("repositioned", "u") };
IFACE(if_xdg_popup, "xdg_popup", 6, popup_req, popup_ev);

static const WlMsg deco_mgr_req[] = { R("destroy", ""), RN("get_toplevel_decoration", "no", if_zxdg_toplevel_decoration_v1) };
IFACE_NOEV(if_zxdg_decoration_manager_v1, "zxdg_decoration_manager_v1", 1, deco_mgr_req);

static const WlMsg deco_req[] = { R("destroy", ""), R("set_mode", "u"), R("unset_mode", "") };
static const WlMsg deco_ev[] = { R("configure", "u") };
IFACE(if_zxdg_toplevel_decoration_v1, "zxdg_toplevel_decoration_v1", 1, deco_req, deco_ev);

static const WlMsg kde_mgr_req[] = { RN("create", "no", if_org_kde_kwin_server_decoration) };
static const WlMsg kde_mgr_ev[] = { R("default_mode", "u") };
IFACE(if_org_kde_kwin_server_decoration_manager, "org_kde_kwin_server_decoration_manager", 1, kde_mgr_req, kde_mgr_ev);

static const WlMsg kde_req[] = { R("release", ""), R("request_mode", "u") };
static const WlMsg kde_ev[] = { R("mode", "u") };
IFACE(if_org_kde_kwin_server_decoration, "org_kde_kwin_server_decoration", 1, kde_req, kde_ev);

static const WlMsg subcompositor_req[] = { R("destroy", ""), RN("get_subsurface", "noo", if_wl_subsurface) };
IFACE_NOEV(if_wl_subcompositor, "wl_subcompositor", 1, subcompositor_req);

static const WlMsg subsurface_req[] = { R("destroy", ""), R("set_position", "ii"), R("place_above", "o"), R("place_below", "o"), R("set_sync", ""),
                                        R("set_desync", "") };
IFACE_NOEV(if_wl_subsurface, "wl_subsurface", 1, subsurface_req);

static const WlMsg cursor_shape_mgr_req[] = { R("destroy", ""), RN("get_pointer", "no", if_wp_cursor_shape_device_v1),
                                              RN("get_tablet_tool_v2", "no", if_wp_cursor_shape_device_v1) };
IFACE_NOEV(if_wp_cursor_shape_manager_v1, "wp_cursor_shape_manager_v1", 1, cursor_shape_mgr_req);

static const WlMsg cursor_shape_dev_req[] = { R("destroy", ""), R("set_shape", "uu") };
IFACE_NOEV(if_wp_cursor_shape_device_v1, "wp_cursor_shape_device_v1", 1, cursor_shape_dev_req);

static const WlMsg xdg_output_mgr_req[] = { R("destroy", ""), RN("get_xdg_output", "no", if_zxdg_output_v1) };
IFACE_NOEV(if_zxdg_output_manager_v1, "zxdg_output_manager_v1", 3, xdg_output_mgr_req);

static const WlMsg xdg_output_req[] = { R("destroy", "") };
static const WlMsg xdg_output_ev[] = { R("logical_position", "ii"), R("logical_size", "ii"), R("done", ""), R("name", "s"), R("description", "s") };
IFACE(if_zxdg_output_v1, "zxdg_output_v1", 3, xdg_output_req, xdg_output_ev);

static const WlMsg activation_req[] = { R("destroy", ""), RN("get_activation_token", "n", if_xdg_activation_token_v1), R("activate", "so") };
IFACE_NOEV(if_xdg_activation_v1, "xdg_activation_v1", 1, activation_req);

static const WlMsg activation_token_req[] = { R("set_serial", "uo"), R("set_app_id", "s"), R("set_surface", "o"), R("commit", ""), R("destroy", "") };
static const WlMsg activation_token_ev[] = { R("done", "s") };
IFACE(if_xdg_activation_token_v1, "xdg_activation_token_v1", 1, activation_token_req, activation_token_ev);
