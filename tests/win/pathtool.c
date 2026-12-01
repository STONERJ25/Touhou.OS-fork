/* Host driver for winrun's Windows view (user/bin/winrun/paths.c, phase 2 of docs/UNIFIED_ROOT.md), built by tests/host/test_winrun.py with gcc and the address
 * and undefined-behaviour sanitizers.
 *
 *     pathtool full NAME...        GetFullPathName's result for each NAME, one line each ("[RESULT] part [PART]", or "error N"), from the current directory
 *     pathtool native NAME...      the native path of each Windows path ("device NAME" for a device)
 *     pathtool win PATH...         the Windows path of each native path
 *     pathtool names               every byte value (1..255) inside, at the end and alone in a name: the Windows form turned back is the name again
 *     pathtool roundtrip SEED N    N native paths of random names: their Windows form leads back to them
 *     pathtool fuzz SEED N         N random strings through every function: no crash, no sanitizer report; prints "fuzz ok" */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "winrun.h"

static uint64_t rng;
static uint32_t rnd(void) { rng = rng * 6364136223846793005ull + 1442695040888963407ull; return (uint32_t)(rng >> 33); }

/* the counterpart of paths.c's static native_name_of, through the public calls: a Windows name back to native by way of a one-component path under C:\ */
static int back_to_native(const char *wname, char *out, size_t n) {
    char w[2048], nat[2048];
    int dev;
    snprintf(w, sizeof w, "C:\\x\\%s", wname);
    if (win_to_native(w, nat, sizeof nat, &dev) || dev) return -1;
    if (strncmp(nat, "/x/", 3)) return -1;
    snprintf(out, n, "%s", nat + 3);
    return 0;
}

int main(int argc, char **argv) {
    if (argc >= 2 && !strcmp(argv[1], "full")) {
        for (int i = 2; i < argc; i++) {
            char out[1024], *part = NULL;
            int dev;
            uint32_t e = win_full_path(argv[i], out, sizeof out, &part, &dev);
            if (e) printf("error %u\n", e);
            else printf("[%s] part [%s]\n", out, part ? part : "(none)");
        }
        return 0;
    }
    if (argc >= 2 && !strcmp(argv[1], "native")) {
        for (int i = 2; i < argc; i++) {
            char out[1024];
            int dev;
            uint32_t e = win_to_native(argv[i], out, sizeof out, &dev);
            if (e) printf("error %u\n", e);
            else if (dev) printf("device %s\n", out);
            else printf("%s\n", out);
        }
        return 0;
    }
    if (argc >= 2 && !strcmp(argv[1], "win")) {
        for (int i = 2; i < argc; i++) {
            char out[1024];
            native_to_win(argv[i], out, sizeof out);
            printf("%s\n", out);
        }
        return 0;
    }
    if (argc == 2 && !strcmp(argv[1], "names")) {
        int bad = 0;
        for (int c = 1; c < 256; c++) {
            if (c == '/') continue;                                     /* never in a native name */
            char forms[3][8];
            snprintf(forms[0], 8, "a%cb", c);
            snprintf(forms[1], 8, "ab%c", c);
            snprintf(forms[2], 8, "%c", c);
            for (int k = 0; k < 3; k++) {
                if (!strcmp(forms[k], ".") || !strcmp(forms[k], "..")) continue;
                char w[64], back[64];
                win_name_of(forms[k], w, sizeof w);
                for (const char *q = w; *q; q++)                           /* nothing Windows cannot write is left */
                    if (strchr("\"*:<>?\\|", *q) || ((unsigned char)*q < 0x20)) { printf("byte %02x form %d: [%s] still has %02x\n", c, k, w, (unsigned char)*q); bad++; }
                size_t wl = strlen(w);
                if (wl && (w[wl - 1] == '.' || w[wl - 1] == ' ')) { printf("byte %02x form %d: trailing %02x left\n", c, k, (unsigned char)w[wl - 1]); bad++; }
                if (back_to_native(w, back, sizeof back) || strcmp(back, forms[k])) {
                    /* a component of a single period or of trailing periods is Windows' own syntax: only the mapped forms must come back */
                    if (!(k == 2 && c == ' ')) { printf("byte %02x form %d: [%s] came back as [%s]\n", c, k, w, back); bad++; }
                }
            }
        }
        printf(bad ? "names: %d bad\n" : "names ok\n", bad);
        return bad != 0;
    }
    if (argc == 4 && !strcmp(argv[1], "roundtrip")) {
        rng = strtoull(argv[2], NULL, 0);
        long n = strtol(argv[3], NULL, 0), bad = 0;
        const char alphabet[] = "abcXYZ019 .-_:*?\"<>|\\\x01\x7f\xc3\xa9";
        for (long i = 0; i < n; i++) {
            char nat[512] = "", w[1024], back[1024];
            int depth = 1 + (int)(rnd() % 5);
            for (int d = 0; d < depth; d++) {
                char name[32];
                int len = 1 + (int)(rnd() % 8);
                for (int k = 0; k < len; k++) name[k] = alphabet[rnd() % (sizeof alphabet - 1)];
                name[len] = 0;
                if (!strcmp(name, ".") || !strcmp(name, "..")) continue;
                if (d == 0 && rnd() % 4 == 0) snprintf(name, sizeof name, "%s", rnd() % 2 ? "HumanVillage" : "ScarletDevilMansion");
                strcat(nat, "/");
                strcat(nat, name);
            }
            if (!nat[0]) continue;
            native_to_win(nat, w, sizeof w);
            int dev;
            uint32_t e = win_to_native(w, back, sizeof back, &dev);
            if (e || dev || strcmp(back, nat)) { if (bad++ < 10) printf("roundtrip: [%s] -> [%s] -> [%s] (error %u, device %d)\n", nat, w, e ? "" : back, e, dev); }
        }
        printf(bad ? "roundtrip: %ld bad\n" : "roundtrip ok\n", bad);
        return bad != 0;
    }
    if (argc == 4 && !strcmp(argv[1], "fuzz")) {
        rng = strtoull(argv[2], NULL, 0);
        long n = strtol(argv[3], NULL, 0);
        const char pieces[][16] = { "\\", "/", "C:", "c:", "D:", ".", "..", " ", "a", "nul", "CON", "COM1", "\\\\", "\\\\?\\", "\\\\.\\", "\xef\x80\xba", "\xef\x81",
                                   "\xef", ":", "*", "Users", "x.", "Program Files", "~", "\x01" };
        for (long i = 0; i < n; i++) {
            char s[4096];
            size_t o = 0;
            int parts = (int)(rnd() % (rnd() % 16 == 0 ? 900 : 12));
            for (int k = 0; k < parts && o + 16 < sizeof s; k++) {
                const char *p = pieces[rnd() % (sizeof pieces / sizeof pieces[0])];
                size_t l = strlen(p);
                memcpy(s + o, p, l);
                o += l;
            }
            s[o] = 0;
            char out[1024], small[8], *part = NULL;
            int dev;
            win_full_path(s, out, sizeof out, &part, &dev);
            win_full_path(s, small, sizeof small, &part, &dev);
            win_to_native(s, out, sizeof out, &dev);
            win_to_native(s, small, sizeof small, &dev);
            native_to_win(s, out, sizeof out);
            native_to_win(s, small, sizeof small);
            win_name_of(s, out, sizeof out);
            win_name_of(s, small, sizeof small);
        }
        printf("fuzz ok\n");
        return 0;
    }
    fprintf(stderr, "usage: pathtool full|native|win ARGS... | names | roundtrip SEED N | fuzz SEED N\n");
    return 2;
}
