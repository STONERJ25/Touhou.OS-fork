/* A host check of winrun's C++ exception tables (docs/WINDOWS.md, "C++ exceptions and RTTI"), built with gcc in WSL by tests/case_windows_cxx.py:
 * user/bin/winrun/cxx.c is compiled in (its readers are static) with stubs for the rest of winrun.
 *
 *     cxxcheck NAME.exe NAME4.exe
 *
 * maps both programs (tools/make-wincxx.py: NAME4.exe is NAME.exe with its tables rewritten into version 4 form by tools/fh4conv.py) and, for every
 * function whose handler changed, reads the version 3 tables of NAME.exe and the version 4 tables of NAME4.exe with winrun's own readers: the state must be
 * the same at every address of the function (a catch funclet's renumbered, as version 4 gives it a state space of its own), every state's unwind chain
 * must end at -1, a function's unwind map and try block count must be the version 3 ones, and a funclet must be a catch funclet in both. */
#include "cxx.c"

WinModule *winrun_module_at(uint64_t a) { (void)a; return NULL; }
void seh_guarded(void (*fn)(void *), void *arg, void (*hook)(void *, ExcRecord *), void *hook_arg) { (void)hook; (void)hook_arg; fn(arg); }
void seh_consolidation_hook(void (*hook)(void *, ExcRecord *), void *a) { (void)hook; (void)a; }
void seh_unwind(uint64_t f, uint64_t i, ExcRecord *r, uint64_t v) { (void)f; (void)i; (void)r; (void)v; abort(); }
void seh_raise(uint64_t c, uint64_t f, uint64_t n, const uint64_t *a, WinContext *x) { (void)c; (void)f; (void)n; (void)a; (void)x; abort(); }
static uint64_t g_cxx[8];
void *win32_cxx_thread(void) { return g_cxx; }
void winrun_exit(uint32_t c) { exit((int)c); }
int winrun_verbose = 1;
__asm__(".globl seh_capture_call\nseh_capture_call: ret\n");

/* the image as the loader lays it out: the headers and every section's raw data at its RVA */
static uint8_t *map(const char *path, uint32_t *size, uint32_t *pdata, uint32_t *psize) {
    FILE *f = fopen(path, "rb");
    if (!f) { perror(path); exit(2); }
    static uint8_t file[1 << 23];
    size_t n = fread(file, 1, sizeof file, f);
    fclose(f);
    uint32_t e = *(uint32_t *)(file + 0x3C), opt = e + 24;
    uint16_t nsec = *(uint16_t *)(file + e + 6), optsz = *(uint16_t *)(file + e + 20);
    *size = *(uint32_t *)(file + opt + 56);
    *pdata = *(uint32_t *)(file + opt + 112 + 24);
    *psize = *(uint32_t *)(file + opt + 112 + 28);
    uint8_t *img = calloc(1, *size);
    memcpy(img, file, 4096);
    for (int i = 0; i < nsec; i++) {
        const uint8_t *sh = file + opt + optsz + 40 * i;
        uint32_t va = *(const uint32_t *)(sh + 12), rs = *(const uint32_t *)(sh + 16), rp = *(const uint32_t *)(sh + 20);
        if ((size_t)rp + rs <= n && (uint64_t)va + rs <= *size) memcpy(img + va, file + rp, rs);
    }
    return img;
}

int main(int argc, char **argv) {
    if (argc != 3) { fprintf(stderr, "usage: cxxcheck NAME.exe NAME4.exe\n"); return 2; }
    uint32_t s3, p3, ps3, s4, p4, ps4;
    uint8_t *i3 = map(argv[1], &s3, &p3, &ps3), *i4 = map(argv[2], &s4, &p4, &ps4);
    WinModule m3, m4;
    memset(&m3, 0, sizeof m3);
    memset(&m4, 0, sizeof m4);
    m3.base = (uint64_t)i3; m3.size = s3; m4.base = (uint64_t)i4; m4.size = s4;
    int funcs = 0, catches = 0, bad = 0, ips = 0;
    for (uint32_t k = 0; k < ps4 / 12; k++) {
        const RtFunc *fe = (const RtFunc *)(i4 + p4 + 12 * k);
        const uint8_t *ui = i4 + fe->unwind;
        if (!((ui[0] >> 3) & 3) || ((ui[0] >> 3) & 4)) continue;
        uint32_t hplace = fe->unwind + 4 + 2 * ((ui[2] + 1) & ~1);
        if (*(const uint32_t *)(i4 + hplace) == *(const uint32_t *)(i3 + hplace)) continue;        /* not rewritten: not a C++ function */
        DispatcherContext d3, d4;
        memset(&d3, 0, sizeof d3);
        memset(&d4, 0, sizeof d4);
        d4.function_entry = fe; d4.image_base = m4.base; d4.handler_data = i4 + hplace + 4;
        d3.function_entry = (const RtFunc *)(i3 + p3 + 12 * k); d3.image_base = m3.base; d3.handler_data = i3 + hplace + 4;
        Tables t3, t4;
        if (load_tables(&t4, &m4, &d4, 1)) { printf("0x%x: version 4 tables refused\n", fe->begin); bad++; continue; }
        if (load_tables(&t3, &m3, &d3, 0)) { printf("0x%x: version 3 tables refused\n", fe->begin); bad++; free(t4.mem); continue; }
        funcs++;
        int wlo = -2, whi = 1 << 30;            /* a catch funclet's states in version 3 */
        for (int i = 0; i < t3.ntry; i++)
            for (int j = 0; j < t3.tb[i].nh; j++)
                if (t3.tb[i].h[j].handler == fe->begin) { wlo = t3.tb[i].high; whi = t3.tb[i].catch_high; }
        catches += wlo != -2;
        if ((wlo != -2) != (t4.is_catch != 0)) { printf("0x%x: a catch funclet in version 3 %d, in version 4 %d\n", fe->begin, wlo != -2, t4.is_catch); bad++; }
        for (uint32_t pc = fe->begin; pc < fe->end; pc++, ips++) {
            int v3 = state_at(&t3, m3.base + pc, m3.base), v4 = state_at(&t4, m4.base + pc, m4.base), want = v3;
            if (wlo != -2) {
                want = -1;
                for (int s = wlo + 1, r = 0; s <= whi; s++, r++) if (s == v3) want = r;
            }
            if (want != v4) { if (bad < 20) printf("0x%x: state %d (version 3: %d), version 4: %d\n", pc, want, v3, v4); bad++; }
        }
        for (int s = 0; s < t4.nstates; s++) {
            int c = s, steps = 0;
            while (c >= 0 && steps++ <= t4.nstates) c = t4.uw[c].to;
            if (c != -1) { printf("0x%x: state %d's unwind chain does not end at -1\n", fe->begin, s); bad++; }
        }
        if (wlo == -2) {
            if (t4.nstates != t3.nstates || t4.ntry != t3.ntry) {
                printf("0x%x: %d states and %d try blocks, version 3 %d and %d\n", fe->begin, t4.nstates, t4.ntry, t3.nstates, t3.ntry);
                bad++;
            } else
                for (int s = 0; s < t3.nstates; s++)
                    if (t3.uw[s].to != t4.uw[s].to || t3.uw[s].kind != t4.uw[s].kind || t3.uw[s].action != t4.uw[s].action) {
                        printf("0x%x: state %d differs\n", fe->begin, s);
                        bad++;
                    }
        }
        free(t3.mem);
        free(t4.mem);
    }
    printf("%d functions (%d catch funclets), %d addresses: %d differences\n", funcs, catches, ips, bad);
    return bad || !funcs;
}
