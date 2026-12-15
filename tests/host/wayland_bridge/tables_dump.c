/* Prints the bridge's interface tables (user/bin/wayland-bridge/proto.c), one message a line: "INTERFACE VERSION req|ev NAME SIGNATURE TYPE", the signature
 * as libwayland writes it (N, wl_registry.bind's untyped new id, is "sun"), for tests/host/test_wayland_bridge.py to compare with libwayland-client's. */
#include <stdio.h>
#include "bridge.h"

static const Iface *const ALL[] = { &if_wl_display, &if_wl_registry, &if_wl_callback, &if_wl_compositor, &if_wl_surface, &if_wl_region, &if_wl_shm,
                                    &if_wl_shm_pool, &if_wl_buffer, &if_wl_output, &if_wl_seat, &if_wl_pointer, &if_wl_keyboard, &if_wl_touch,
                                    &if_wl_data_device_manager, &if_wl_data_device, &if_wl_data_source, &if_wl_data_offer, &if_xdg_wm_base,
                                    &if_xdg_positioner, &if_xdg_surface, &if_xdg_toplevel, &if_xdg_popup, &if_zxdg_decoration_manager_v1,
                                    &if_zxdg_toplevel_decoration_v1, &if_org_kde_kwin_server_decoration_manager, &if_org_kde_kwin_server_decoration,
                                    &if_wl_subcompositor, &if_wl_subsurface, &if_wp_cursor_shape_manager_v1, &if_wp_cursor_shape_device_v1,
                                    &if_zxdg_output_manager_v1, &if_zxdg_output_v1, &if_xdg_activation_v1, &if_xdg_activation_token_v1 };

static void one(const Iface *i, const char *kind, const WlMsg *m) {
    char sig[64];
    int n = 0;
    for (const char *p = m->sig; *p && n < 60; p++) {
        if (*p == 'N') { sig[n++] = 's'; sig[n++] = 'u'; sig[n++] = 'n'; }
        else sig[n++] = *p;
    }
    sig[n] = 0;
    printf("%s %u %s %s %s %s\n", i->name, i->version, kind, m->name, n ? sig : "-", m->type ? m->type->name : "-");
}

int main(void) {
    for (unsigned k = 0; k < sizeof ALL / sizeof ALL[0]; k++) {
        const Iface *i = ALL[k];
        for (int r = 0; r < i->nreq; r++) one(i, "req", &i->req[r]);
        for (int e = 0; e < i->nev; e++) one(i, "ev", &i->ev[e]);
    }
    return 0;
}
