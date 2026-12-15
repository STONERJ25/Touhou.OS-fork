/* fairyclip: the Fairies clipboard from the command line, for the tests (docs/WAYLAND.md, phase W2; docs/DESKTOP.md).
 *
 *   fairyclip get            prints the whole clipboard (FM_CLIPBOARD_GET_FILE) and then "fairyclip: N bytes"
 *   fairyclip short          prints what FE_CLIPBOARD carries (the old message: its first 1024 bytes, cut at a character) and "fairyclip: N bytes"
 *   fairyclip set TEXT       sets it to TEXT
 *   fairyclip setn N         sets it to N bytes ("0123456789" repeated, a newline every 100): a large clipboard travels in a file
 *   fairyclip watch SECONDS  prints "fairyclip: changed, N bytes, by another client" (or "by me") for every change while it waits
 *
 * A native Fairies client, as a terminal or an editor would be: it is how the tests read what a Wayland client copied and put text where a Wayland
 * client can paste it. Lives in /ScarletDevilMansion/lib/kernel-tests. */
#include <fairy.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <gensokyo.h>

int main(int argc, char **argv) {
    if (argc < 2) { fprintf(stderr, "usage: fairyclip get | short | set TEXT | setn N | watch SECONDS\n"); return 2; }
    FairyDisplay *d = fairy_connect("fairyclip");
    if (!d) { fprintf(stderr, "fairyclip: no window server answers\n"); return 1; }
    int rc = 0;
    if (!strcmp(argv[1], "get")) {
        size_t n = 0;
        char *t = fairy_clipboard_fetch(d, &n);
        if (!t) { fprintf(stderr, "fairyclip: no answer\n"); rc = 1; }
        else { fwrite(t, 1, n, stdout); printf("\nfairyclip: %zu bytes\n", n); free(t); }
    } else if (!strcmp(argv[1], "short")) {
        fairy_clipboard_request(d);
        FairyEvent ev;
        rc = 1;
        for (int i = 0; i < 40; i++) {
            int r = fairy_next_event(d, &ev, 50);
            if (r < 0) break;
            if (r == 1 && ev.type == FEV_CLIPBOARD) {
                fwrite(ev.u.clipboard.data, 1, ev.u.clipboard.len, stdout);
                printf("\nfairyclip: %u bytes\n", ev.u.clipboard.len);
                rc = 0;
                break;
            }
        }
    } else if (!strcmp(argv[1], "set") && argc > 2) {
        fairy_clipboard_set(d, argv[2], strlen(argv[2]));
        size_t n = 0;
        free(fairy_clipboard_fetch(d, &n));                 /* the answer comes after the set: the server has it when this returns */
        printf("fairyclip: set %zu bytes\n", n);
    } else if (!strcmp(argv[1], "setn") && argc > 2) {
        size_t n = (size_t)strtoul(argv[2], NULL, 10);
        char *t = malloc(n + 1);
        if (!t) return 1;
        for (size_t i = 0; i < n; i++) t[i] = (i % 100) == 99 ? '\n' : (char)('0' + i % 10);
        long t0 = gap_time_ms();
        fairy_clipboard_set(d, t, n);
        size_t got = 0;
        char *back = fairy_clipboard_fetch(d, &got);
        long t1 = gap_time_ms();
        printf("fairyclip: set %zu bytes, the server has %zu, %s (set and fetched back in %ld ms)\n", n, got,
               back && got == n && !memcmp(back, t, n) ? "the same" : "DIFFERENT", t1 - t0);
        free(back);
        free(t);
    } else if (!strcmp(argv[1], "watch") && argc > 2) {
        fairy_clipboard_subscribe(d);
        long end = gap_time_ms() + atol(argv[2]) * 1000;
        printf("fairyclip: watching\n");
        fflush(stdout);
        while (gap_time_ms() < end) {
            FairyEvent ev;
            int r = fairy_next_event(d, &ev, 100);
            if (r < 0) break;
            if (r == 1 && ev.type == FEV_CLIPBOARD_CHANGED) {
                printf("fairyclip: changed, %u bytes, by %s\n", ev.u.clipchange.len, ev.u.clipchange.mine ? "me" : "another client");
                fflush(stdout);
            }
        }
    } else {
        fprintf(stderr, "usage: fairyclip get | short | set TEXT | setn N | watch SECONDS\n");
        rc = 2;
    }
    fairy_disconnect(d);
    return rc;
}
