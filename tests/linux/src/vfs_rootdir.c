/*
 * What a listing of / says about its entries (getdents64, through readdir) against what lstat says about the same names. On a real Linux the two agree for
 * every entry. TouhouOS's /tmp and /home are symbolic links into the thematic places, which a Linux process sees as the directories themselves (lstat says
 * directory, docs/UNIFIED_ROOT.md, phase 1B), so the listing has to say directory too. Only facts that hold on any Linux are printed: the type of tmp, home
 * and bin (a link on a merged-/usr system) both ways, the same for tmp in a listing of /tmp/.., and how many entries disagree (an entry whose d_type is
 * DT_UNKNOWN makes no claim and is not counted). The names come out in a fixed order, not in the directory's. A real Linux prints the same lines
 * (tools/linux-oracle.py); tests/case_vfs_conformance.py compares.
 */
#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

static const char *dtype(int t) {
    return t == DT_DIR ? "a directory" : t == DT_LNK ? "a symbolic link" : t == DT_REG ? "a file" : t == DT_UNKNOWN ? "unknown" : t < 0 ? "nothing" : "something else";
}

static int mode_dtype(mode_t m) {
    return S_ISDIR(m) ? DT_DIR : S_ISLNK(m) ? DT_LNK : S_ISREG(m) ? DT_REG : S_ISCHR(m) ? DT_CHR : S_ISBLK(m) ? DT_BLK : S_ISFIFO(m) ? DT_FIFO : DT_SOCK;
}

/* Lists DIR, prints both answers for each name of SHOW (in SHOW's order), then how many entries of DIR disagree. */
static void list(const char *dir, const char *const *show) {
    int seen[8] = { 0 }, said[8] = { 0 }, found[8] = { 0 }, bad = 0, n = 0;
    while (show[n]) n++;
    DIR *d = opendir(dir);
    if (!d) { printf("opendir %s: errno %d\n", dir, errno); return; }
    struct dirent *e;
    char path[512];
    while ((e = readdir(d)) != NULL) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        snprintf(path, sizeof path, "%s/%s", strcmp(dir, "/") ? dir : "", e->d_name);
        struct stat st;
        int lt = lstat(path, &st) == 0 ? mode_dtype(st.st_mode) : -1;
        if (e->d_type != DT_UNKNOWN && e->d_type != lt) bad++;
        for (int i = 0; i < n; i++)
            if (!strcmp(e->d_name, show[i])) { found[i] = 1; said[i] = e->d_type; seen[i] = lt; }
    }
    closedir(d);
    for (int i = 0; i < n; i++) {
        if (!found[i]) printf("%s is not in a listing of %s\n", show[i], dir);
        else printf("%s in a listing of %s: getdents says %s, lstat says %s\n", show[i], dir, dtype(said[i]), dtype(seen[i]));
    }
    printf("entries of %s where getdents and lstat disagree: %d\n", dir, bad);
}

int main(void) {
    static const char *const names[] = { "bin", "home", "tmp", NULL }, *const tmp[] = { "tmp", NULL };
    list("/", names);
    list("/tmp/..", tmp);
    return 0;
}
