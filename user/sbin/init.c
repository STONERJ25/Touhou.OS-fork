/*
 * init: the shrine maiden. PID 1 sets up the day, lets a resident of the Human Village in, and puts a new one at the
 * door whenever the previous one leaves; it also adopts and reaps every orphan.
 *
 * Kernel command line:   text            no desktop, a text shell on the console
 *                        nogui           same
 *                        login           ask who is at the door (login screen, or "login:" in text mode)
 *                        autologin=NAME  skip the question and open NAME's session (default reimu; "none" = ask)
 *                        user=root       legacy spelling of autologin=root
 *                        utest           run the user-space test suite and power off
 *                        nosshd          do not start the SSH server (docs/SSH.md)
 *                        update.trial=N  (set by the loader) the new kernel is on trial: restart unless `update confirm` runs (docs/UPDATE.md)
 *                        update.watchdog=SECONDS   how long that takes (default 300)
 *                        wdt=SECONDS|off the hardware watchdog (docs/RELIABILITY.md): init's feeder writes to /dev/watchdog once a second
 *                        kerneltest=NAME ktargs=k:v,...   run /ScarletDevilMansion/lib/kernel-tests/NAME (sysfuzz, memhog, ...) as root, power off with its status
 *
 * Before anything else init puts the files of /etc and /Hakurei/etc kept on the HUMANVILLAGE volume over the initrd defaults (Keine's records,
 * docs/PERSISTENT_ETC.md); a stick that is only mounted later is looked at again before the next session starts.
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>
#include <unistd.h>
#include <fcntl.h>
#include <poll.h>
#include <dirent.h>
#include <signal.h>
#include <time.h>
#include <sys/wait.h>
#include <sys/stat.h>
#include <pwd.h>
#include <grp.h>
#include <gensokyo.h>
#include <netabi.h>
#include <etcstore.h>

/* Milliseconds that never step: how long something has been running or has lived must not depend on the wall clock (sntp or date -s can move it by years). */
static long mono_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long)ts.tv_sec * 1000L + ts.tv_nsec / 1000000L;
}

#define TAG "\x1b[1;31m[Hakurei]\x1b[0m"

static char g_cmdline[512];

static void read_cmdline(void) {
    int fd = open("/proc/cmdline", O_RDONLY);
    if (fd < 0) return;
    ssize_t n = read(fd, g_cmdline, sizeof g_cmdline - 1);
    close(fd);
    if (n > 0) g_cmdline[n] = 0;
}

/* The command line is a list of space-separated words; "login" must not match "autologin=reimu". */
static bool cmdline_has(const char *word) {
    size_t len = strlen(word);
    for (const char *p = g_cmdline; *p;) {
        while (*p == ' ' || *p == '\n') p++;
        const char *end = p;
        while (*end && *end != ' ' && *end != '\n') end++;
        if ((size_t)(end - p) == len && !strncmp(p, word, len)) return true;
        p = end;
    }
    return false;
}

static bool cmdline_get(const char *prefix, char *out, size_t n) {
    size_t len = strlen(prefix);
    for (const char *p = g_cmdline; *p;) {
        while (*p == ' ' || *p == '\n') p++;
        const char *end = p;
        while (*end && *end != ' ' && *end != '\n') end++;
        if ((size_t)(end - p) > len && !strncmp(p, prefix, len)) {
            size_t v = (size_t)(end - p) - len;
            if (v >= n) v = n - 1;
            memcpy(out, p + len, v);
            out[v] = 0;
            return true;
        }
        p = end;
    }
    return false;
}

typedef struct { char name[32]; int uid, gid; char home[96], shell[64]; } Account;

static bool find_account(const char *name, Account *a) {
    struct passwd *p = getpwnam(name);
    if (!p) return false;
    snprintf(a->name, sizeof a->name, "%s", p->pw_name);
    a->uid = (int)p->pw_uid;
    a->gid = (int)p->pw_gid;
    snprintf(a->home, sizeof a->home, "%s", p->pw_dir);
    snprintf(a->shell, sizeof a->shell, "%s", p->pw_shell);
    return true;
}

static void base_environment(const char *user, const char *home, const char *shell) {
    chdir(home);
    setenv("HOME", home, 1);
    setenv("USER", user, 1);
    setenv("LOGNAME", user, 1);
    setenv("SHELL", shell, 1);
    setenv("PATH", "/ScarletDevilMansion/bin:/ScarletDevilMansion/sbin:/usr/bin:/usr/sbin", 1);
    char host[64];
    setenv("HOSTNAME", gethostname(host, sizeof host) == 0 ? host : "gensokyo", 1);
    setenv("TERM", "xterm", 1);
}

/* A desktop's window server listens on /tmp/fairy/fairyd.sock. The directory is sticky (docs/DESKTOP.md, "Who may talk to fairyd"), so a resident's server
 * cannot remove a name another user left there: the socket of a login screen whose server was killed, or one a resident planted between sessions, and the
 * next desktop would not start. init, as root, removes it before a session or the login screen starts, and only inside root's own directory (a resident
 * cannot rename root's entry in the sticky /tmp, so the check holds until the unlink). */
static void clear_fairy_socket(void) {
    struct stat st;
    if (lstat("/tmp/fairy", &st) == 0 && S_ISDIR(st.st_mode) && st.st_uid == 0) unlink("/tmp/fairy/fairyd.sock");
}

/* Starts the shell, or the desktop session, as the resident on the console. */
static pid_t spawn_session(const Account *a, bool desktop) {
    if (desktop) clear_fairy_socket();
    pid_t pid = fork();
    if (pid != 0) return pid;
    setpgid(0, 0);
    tcsetpgrp(0, getpid());
    signal(SIGINT, SIG_DFL);
    if (gap_rundir_make((unsigned)a->uid, (unsigned)a->gid, NULL, 0) < 0)          /* /run/user/UID, still as root (docs/WAYLAND.md, phase W0) */
        printf(TAG " cannot make /run/user/%d: %s\n", a->uid, strerror(errno));
    if (a->uid) initgroups(a->name, (gid_t)a->gid);
    if (a->gid) setgid((gid_t)a->gid);
    if (a->uid) setuid((uid_t)a->uid);
    base_environment(a->name, a->home, a->shell);
    gap_session_env((unsigned)a->uid, desktop ? "wayland" : "tty");
    if (desktop) {
        execl("/ScarletDevilMansion/bin/hakurei-session", "hakurei-session", (char *)NULL);
        perror("init: cannot start the desktop");
        _exit(127);
    }
    execl(a->shell, a->shell, "-l", (char *)NULL);
    perror("init: cannot start the shell");
    _exit(127);
}

/* The text-mode door: login asks for a name and a password, then becomes that resident's shell. */
static pid_t spawn_text_login(void) {
    pid_t pid = fork();
    if (pid != 0) return pid;
    setpgid(0, 0);
    tcsetpgrp(0, getpid());
    signal(SIGINT, SIG_DFL);
    base_environment("root", "/root", "/ScarletDevilMansion/bin/gapsh");
    execl("/ScarletDevilMansion/sbin/login", "login", (char *)NULL);
    perror("init: cannot start login");
    _exit(127);
}

/* The graphical door: a private window server and the greeter, as root. The greeter writes the name of whoever it let
 * in to the pipe's write end, which the child sees as fd 3. */
static pid_t spawn_greeter(int *read_end) {
    int fds[2];
    if (pipe(fds) < 0) return -1;
    clear_fairy_socket();
    pid_t pid = fork();
    if (pid == 0) {
        close(fds[0]);
        if (fds[1] != 3) { dup2(fds[1], 3); close(fds[1]); }
        setpgid(0, 0);
        signal(SIGINT, SIG_DFL);
        base_environment("root", "/root", "/ScarletDevilMansion/bin/gapsh");
        setenv("GREETER_FD", "3", 1);
        execl("/ScarletDevilMansion/bin/hakurei-session", "hakurei-session", "--greeter", (char *)NULL);
        perror("init: cannot start the login screen");
        _exit(127);
    }
    close(fds[1]);
    *read_end = fds[0];
    return pid;
}

static bool read_greeted(int fd, char *name, size_t n) {
    struct pollfd p = { .fd = fd, .events = POLLIN };
    if (fd < 0 || poll(&p, 1, 0) <= 0 || !(p.revents & POLLIN)) return false;
    ssize_t got = read(fd, name, n - 1);
    if (got <= 0) return false;
    name[got] = 0;
    name[strcspn(name, "\r\n")] = 0;
    return name[0] != 0;
}

/* Keine's records (docs/PERSISTENT_ETC.md): passwd, shadow, group, hostname, timezone, network.conf and update.conf kept in
 * /HumanVillage/.system/etc replace the initrd defaults in /etc and /Hakurei/etc (a passwd kept before the move of the programs gets its
 * shells moved too: etc_migrate). Lines go to the kernel log (and so into TOUHOU.LOG on the volume)
 * under Keine's name, who keeps the Human Village's history. */
static EtcSnapshot g_etc_snap;
static bool g_etc_done;

static void keine_says(const char *line) {
    gap_setname("Keine");
    gap_log(line);
    gap_setname("init");
}

/* The Outside World (docs/UNIFIED_ROOT.md, phase 4). When the kernel found the Linux distribution's volume, /usr, /var, /opt, /srv and /etc are bind mounts of
 * its directories already, made before the initrd's files arrived: those (the files TouhouOS shares with every program, rule 4) are in the volume's etc/ now. The
 * kernel set the volume's passwd, group and shadow aside first (/etc/.outside-NAME), as the initrd's land on theirs; the two are merged here, before Keine's
 * records are restored: root and the people from the initrd (Keine's records come after, by the same rule: etc_restore), every other account from the volume,
 * which keeps the accounts of the distribution and of its packages from one start to the next. A file that cannot be merged keeps its copy set aside (the next
 * start merges it again: the kernel never sets a second one aside over it), the initrd's is used until then, and the log says so. Nothing here moves /etc: the
 * kernel's DHCP writes resolv.conf into the same directory before and after (it waits for init to exist). The volume never adds an account with an id TouhouOS
 * keeps for itself (0, the shrine's gid, the people's range: etc_merge_accounts, docs/reviews/2026-12-08-phase4.md F3), and its files are read without following
 * a link at their name (the kernel removes one there before init starts; O_NOFOLLOW all the same: a link would have init read any file of the machine as root). */
static char *slurp_small(const char *path, size_t *len) {
    int fd = open(path, O_RDONLY | O_NOFOLLOW);
    if (fd < 0) return NULL;
    size_t cap = ETC_MAX_BYTES + 1, n = 0;
    char *buf = malloc(cap + 1);
    ssize_t r = 0;
    while (buf && n < cap && (r = read(fd, buf + n, cap - n)) > 0) n += (size_t)r;
    close(fd);
    if (!buf || r < 0 || n > ETC_MAX_BYTES) { free(buf); return NULL; }
    buf[n] = 0;
    *len = n;
    return buf;
}

static void outside_world_accounts(void) {
    static const char *const accounts[] = { "passwd", "group", "shadow" };              /* passwd first: shadow is sorted by it */
    char line[240], *pw = NULL;
    bool pw_failed = false;
    int merged_files = 0, failed = 0;
    for (int i = 0; i < 3; i++) {
        char live[64], aside[64], why[120];
        snprintf(live, sizeof live, "/etc/%s", accounts[i]);
        snprintf(aside, sizeof aside, "/etc/.outside-%s", accounts[i]);
        size_t plen = 0, slen = 0, mlen = 0, wlen = 0;
        char *system = slurp_small(aside, &slen);
        if (!system) continue;                                            /* nothing set aside (no volume, or a volume without the file): the initrd's is the file */
        if (i == 2 && pw_failed) {                                        /* shadow is sorted by the merged passwd: without it, it waits for the next start too */
            free(system);
            failed++;
            continue;
        }
        if (i == 2 && !pw) pw = slurp_small("/etc/passwd", &wlen);        /* passwd had nothing set aside: the live one sorts */
        char *people = slurp_small(live, &plen);
        char *merged = people ? etc_merge_accounts(accounts[i], people, plen, system, slen, pw ? pw : "", &mlen) : NULL;
        free(people);
        free(system);
        if (merged && etc_note()[0]) {                                    /* accounts of the volume with TouhouOS's own ids, left out */
            snprintf(line, sizeof line, "the Outside World: %s", etc_note());
            keine_says(line);
        }
        bool ok = merged && etc_validate(accounts[i], merged, mlen, why, sizeof why) == 0;
        if (!merged) snprintf(why, sizeof why, "%s cannot be read", live);
        if (ok && etc_write_atomic(live, merged, mlen, etc_file_mode(accounts[i]), 0) < 0) { snprintf(why, sizeof why, "cannot write %s: %s", live, strerror(errno)); ok = false; }
        if (!ok) {
            snprintf(line, sizeof line, "the Outside World: %s cannot be merged (%s): the initrd's is used until the next start, which merges %s again", accounts[i], why, aside);
            keine_says(line);
            free(merged);
            failed++;
            if (i == 0) pw_failed = true;
            continue;
        }
        unlink(aside);
        merged_files++;
        if (i == 0) pw = merged;
        else free(merged);
    }
    free(pw);
    if (merged_files && !failed) keine_says("the Outside World: /etc is the volume's, its accounts merged with root's and the people's");
}

static void restore_etc(bool late) {
    if (g_etc_done || cmdline_has("nohumanvillage")) return;           /* nohumanvillage: the defaults, exactly as before */
    int n = etc_restore(late ? &g_etc_snap : NULL, keine_says);
    if (n < 0) return;                                                    /* no volume (yet): a stick may still come */
    g_etc_done = true;
    etc_reload_homes();                                                   /* homes on the volume belong to the residents of the kept passwd */
    if (late && n > 0) tzset();
}

/* Passwords set outside TouhouOS's passwd (docs/ACCOUNTS.md, "Kept across restarts"). The Linux distribution's passwd (chpasswd, usermod -p: shadow-utils and
 * pam_unix) writes /etc/shadow itself, a new file renamed over the old one, never through etc_commit, so the HUMANVILLAGE volume did not hear of it and the next
 * start brought the old password back. init looks at /etc/shadow every two seconds while a volume is mounted (an alarm interrupts its wait) and whenever a
 * session ends: when root's or a resident's password hash changed since it last looked and the copy kept on the volume does not have the new one already (which
 * it has after TouhouOS's own passwd), it keeps the file the way TouhouOS's passwd does (etc_save: root and the people, written, synced, renamed) and Keine says
 * whose. Only a changed password triggers it: other hand edits of the file stay a matter for `sudo etckeep save`. The first look, at boot, only notes what is
 * there: a kept copy that the restore found damaged is never overwritten by the defaults the start fell back to. */
#define KEPT_SHADOW ETC_KEEP_DIR "/shadow"

static struct { uint64_t dev, ino; int64_t mtime, size; bool known; } g_shadow_seen;
static char *g_shadow_last;                                               /* root's and the people's lines of /etc/shadow when init last looked */
static size_t g_shadow_last_len;

static void on_shadow_alarm(int sig) { (void)sig; }                      /* (only to interrupt the wait: SIGALRM's default would be dropped for init) */

static void keep_passwords(void) {
    struct stat st;
    if (stat("/etc/shadow", &st) < 0) return;
    if (g_shadow_seen.known && st.st_dev == g_shadow_seen.dev && st.st_ino == g_shadow_seen.ino && st.st_mtime == g_shadow_seen.mtime && st.st_size == g_shadow_seen.size)
        return;                                                           /* (a rename gives a new inode; a write in place a new time or size) */
    size_t len = 0, vlen = 0;
    char *live = slurp_small("/etc/shadow", &len), *now = live ? etc_volume_text("shadow", live, len, &vlen) : NULL;
    free(live);
    if (!now) return;                                                     /* (looked at again at the next tick) */
    bool first = !g_shadow_seen.known;
    g_shadow_seen.dev = st.st_dev;
    g_shadow_seen.ino = st.st_ino;
    g_shadow_seen.mtime = st.st_mtime;
    g_shadow_seen.size = st.st_size;
    g_shadow_seen.known = true;
    char who[120], missing[120], line[300], why[120];
    if (!first && etc_shadow_changes(now, vlen, g_shadow_last, g_shadow_last_len, NULL, who, sizeof who) > 0 && etc_volume_present(NULL)) {
        size_t klen = 0;
        char *kept = slurp_small(KEPT_SHADOW, &klen);
        bool usable = kept && etc_validate("shadow", kept, klen, why, sizeof why) == 0;
        if (!usable || etc_shadow_changes(now, vlen, kept, klen, who, missing, sizeof missing) > 0) {      /* not kept yet (TouhouOS's passwd keeps its own) */
            if (etc_save("shadow") == 0) snprintf(line, sizeof line, "a password set outside TouhouOS's passwd (%s) is kept on the HUMANVILLAGE volume, as passwd "
                                                  "keeps one", who);
            else snprintf(line, sizeof line, "a password set outside TouhouOS's passwd (%s) cannot be kept on the HUMANVILLAGE volume (%s): it lasts until the "
                          "next restart; `sudo etckeep save shadow` keeps it once the volume can", who, etc_note());
            keine_says(line);
        }
        free(kept);
    }
    free(g_shadow_last);
    g_shadow_last = now;
    g_shadow_last_len = vlen;
}

/* The alarm that wakes init's wait for keep_passwords: armed while a volume could keep something (a stick may come later: looked at every time round). */
static void arm_shadow_watch(void) {
    static bool installed;
    if (cmdline_has("nohumanvillage") || !etc_volume_present(NULL)) { alarm(0); return; }
    if (!installed) {
        struct sigaction sa;
        memset(&sa, 0, sizeof sa);
        sa.sa_handler = on_shadow_alarm;                                  /* no SA_RESTART: wait() returns EINTR */
        sigaction(SIGALRM, &sa, NULL);
        installed = true;
    }
    alarm(2);
}

/* Time zone: tz=... on the command line wins over /Hakurei/etc/timezone (which libc reads by itself). If the clock chip keeps local
 * time (rtc=local: a PC that also runs Windows does that) the kernel read it as UTC, so correct the system clock. */
static void setup_clock(void) {
    char tz[96];
    if (cmdline_get("tz=", tz, sizeof tz) && tz[0]) setenv("TZ", tz, 1);
    tzset();
    if (cmdline_has("rtc=local")) {
        time_t raw = time(NULL);
        struct tm tm;
        gmtime_r(&raw, &tm);
        gap_settime((long)mktime(&tm) * 1000, 0);
    }
}

/* The SSH server (docs/SSH.md) runs next to the console session. If it ends it is started again, unless it keeps ending within seconds of its start:
 * a broken server must not turn init into a busy loop, and the console never depends on it. */
static pid_t g_sshd;
static long g_sshd_started_ms;
static int g_sshd_quick_deaths;

static void start_sshd(void) {
    if (cmdline_has("nosshd") || access("/ScarletDevilMansion/sbin/sshd", X_OK) != 0) return;
    pid_t pid = fork();
    if (pid == 0) {
        signal(SIGINT, SIG_DFL);
        setsid();
        execl("/ScarletDevilMansion/sbin/sshd", "sshd", (char *)NULL);
        _exit(127);
    }
    if (pid > 0) { g_sshd = pid; g_sshd_started_ms = mono_ms(); }
}

static void sshd_ended(int status) {
    g_sshd = 0;
    int code = WIFEXITED(status) ? WEXITSTATUS(status) : -WTERMSIG(status);
    g_sshd_quick_deaths = mono_ms() - g_sshd_started_ms < 20000 ? g_sshd_quick_deaths + 1 : 0;
    if (g_sshd_quick_deaths >= 5) {
        printf(TAG " the SSH server keeps ending at once (status %d); it stays off until the next restart\n", code);
        return;
    }
    printf(TAG " the SSH server ended (status %d); starting it again\n", code);
    start_sshd();
}

/* /Hakurei/etc/network.conf (network.conf(5)): a card with a "static" line gets its address before the first session; the others ask DHCP as they always did. When the kept file has
 * a static line the kernel's DHCP client waits to be told here that netconf is done, whatever came of it (missing, crashed, finished), so that a card that is static never asks. */
static void run_netconf(void) {
    if (access("/ScarletDevilMansion/bin/netconf", X_OK) == 0) {
        pid_t pid = fork();
        if (pid == 0) {
            execl("/ScarletDevilMansion/bin/netconf", "netconf", (char *)NULL);
            _exit(127);
        }
        int st;
        if (pid > 0) waitpid(pid, &st, 0);
    }
    struct gnet_if none;
    memset(&none, 0, sizeof none);
    gap_netctl(NETCTL_NETCONF_DONE, &none);                               /* (an older kernel says EINVAL: nothing waited) */
}

/* A start under trial (docs/UPDATE.md): the loader put update.trial=N on the command line because an update is not confirmed yet. Somebody has to
 * run `update confirm`; if nobody does in time the machine restarts, which counts as one failed start, and after the second the loader brings
 * the previous kernel and initrd back (update.fellback says so). update.watchdog=SECONDS changes the five minutes. */
static void start_update_watch(void) {
    char n[16], secs[16] = "300";
    if (cmdline_has("update.fellback"))
        printf(TAG " the last update did not come up in time: the previous kernel and initrd were started instead (update status; update rollback keeps them)\n");
    if (!cmdline_get("update.trial=", n, sizeof n) || access("/ScarletDevilMansion/bin/update", X_OK) != 0) return;
    cmdline_get("update.watchdog=", secs, sizeof secs);
    printf(TAG " the new kernel and initrd are on trial (start %s): the machine restarts in %s seconds unless 'sudo update confirm' is run\n", n, secs);
    pid_t pid = fork();
    if (pid == 0) {
        setsid();
        execl("/ScarletDevilMansion/bin/update", "update", "watchdog", secs, (char *)NULL);
        _exit(127);
    }
}

/* The automatic pull (docs/UPDATE.md, "The automatic mode"): with update.pull=URL, `update auto` runs in the background. It decides the rest itself (nothing
 * on a start that fell back; the self-confirmation on a trial start; otherwise a pull after update.pull.delay seconds), so the desktop and the shell do not wait. */
static void start_update_pull(void) {
    char url[8];
    if (!cmdline_get("update.pull=", url, sizeof url) || access("/ScarletDevilMansion/bin/update", X_OK) != 0) return;
    if (fork() == 0) {
        setsid();
        execl("/ScarletDevilMansion/bin/update", "update", "auto", (char *)NULL);
        _exit(127);
    }
}

/* The hardware watchdog's feeder (docs/RELIABILITY.md). The kernel reloads the TCO timer itself until /dev/watchdog is opened; from then on
 * this process does, once a second, so a user space that can no longer run it (a hung system) lets the timer run out and the machine restarts.
 * SIGTERM ends it with the magic close ('V'), which stops the watchdog on purpose; if it dies of anything else, init starts it again, and the
 * timer, still running, is fed by the new one. No /dev/watchdog (no TCO watchdog, or wdt=off): no feeder. */
static pid_t g_feeder;
static long g_feeder_started_ms;
static int g_feeder_quick_deaths;
static volatile int g_feeder_term;

static void feeder_on_term(int sig) { (void)sig; g_feeder_term = 1; }

static void start_feeder(void) {
    if (access("/dev/watchdog", F_OK) != 0) return;
    pid_t pid = fork();
    if (pid == 0) {
        setsid();
        gap_setname("wdt-feeder");
        signal(SIGINT, SIG_IGN);
        signal(SIGTERM, feeder_on_term);
        int fd = open("/dev/watchdog", O_WRONLY);
        if (fd < 0) _exit(1);
        while (!g_feeder_term) {
            write(fd, ".", 1);
            sleep(1);
        }
        write(fd, "V", 1);
        close(fd);
        _exit(0);
    }
    if (pid > 0) { g_feeder = pid; g_feeder_started_ms = mono_ms(); }
}

static void feeder_ended(int status) {
    g_feeder = 0;
    if (WIFEXITED(status) && WEXITSTATUS(status) == 0) {
        printf(TAG " the watchdog feeder was stopped: the watchdog is off until 'start' is written to /proc/watchdog\n");
        return;
    }
    int code = WIFEXITED(status) ? WEXITSTATUS(status) : -WTERMSIG(status);
    g_feeder_quick_deaths = mono_ms() - g_feeder_started_ms < 10000 ? g_feeder_quick_deaths + 1 : 0;
    if (g_feeder_quick_deaths >= 5) {
        printf(TAG " the watchdog feeder keeps ending at once (status %d): nobody feeds the watchdog now, so it will restart the machine\n", code);
        return;
    }
    printf(TAG " the watchdog feeder ended (status %d); starting it again\n", code);
    start_feeder();
}

/* After a logout nothing of the previous resident should linger on the machine. */
static void send_home(int uid) {
    if (uid == 0) return;
    DIR *d = opendir("/proc");
    if (!d) return;
    struct dirent *e;
    while ((e = readdir(d))) {
        int pid = atoi(e->d_name);
        if (pid <= 1) continue;
        char path[64], buf[256];
        snprintf(path, sizeof path, "/proc/%d/status", pid);
        int fd = open(path, O_RDONLY);
        if (fd < 0) continue;
        ssize_t n = read(fd, buf, sizeof buf - 1);
        close(fd);
        if (n <= 0) continue;
        buf[n] = 0;
        char *u = strstr(buf, "Uid:");
        if (u && atoi(u + 4) == uid) kill(pid, SIGKILL);
    }
    closedir(d);
}

/* After send_home: the resident's /run/user/UID goes once the processes it ended are gone (docs/WAYLAND.md, phase W0). Root's stays: send_home leaves root's
 * processes alone, and init is one of them. */
static void release_rundir(int uid) {
    if (uid == 0) return;
    if (gap_rundir_release((unsigned)uid, 2000) == 0) printf(TAG " /run/user/%d stays: a process of that user is still running\n", uid);
}

int main(void) {
    gap_setname("init");
    signal(SIGINT, SIG_IGN);
    setsid();
    read_cmdline();

    if (cmdline_has("utest")) {
        printf("[Hakurei] running the user-space test suite\n");
        pid_t pid = fork();
        if (pid == 0) { execl("/ScarletDevilMansion/bin/utest", "utest", (char *)NULL); _exit(127); }
        int status = 0;
        waitpid(pid, &status, 0);
        gap_reboot(0x100 | (WIFEXITED(status) ? WEXITSTATUS(status) : 99));
    }

    start_feeder();                                                       /* first: from here on a hung user space restarts the machine */
    outside_world_accounts();                                             /* the distribution's volume: its accounts and the initrd's merged (phase 4) */
    etc_snapshot(&g_etc_snap);                                            /* what the initrd put into /etc and /Hakurei/etc */
    restore_etc(false);                                                   /* before the clock: /Hakurei/etc/timezone may come from the volume */
    run_netconf();
    /* kerneltest=NAME ktargs=k:v,k:v  runs /ScarletDevilMansion/lib/kernel-tests/NAME --config ARGS as root and powers off with its exit status
     * (the fuzzers and stress programs of docs/HARDENING.md; the command line cannot carry spaces, hence the comma list) */
    char ktname[40], ktargs[200];
    if (cmdline_get("kerneltest=", ktname, sizeof ktname)) {
        if (!cmdline_get("ktargs=", ktargs, sizeof ktargs)) ktargs[0] = 0;
        char path[96];
        snprintf(path, sizeof path, "/ScarletDevilMansion/lib/kernel-tests/%s", ktname);
        printf("[Hakurei] running %s %s\n", path, ktargs);
        pid_t pid = fork();
        if (pid == 0) {
            if (ktargs[0]) execl(path, ktname, "--config", ktargs, (char *)NULL);
            else execl(path, ktname, (char *)NULL);
            _exit(127);
        }
        int status = 0;
        pid_t r;
        while ((r = wait(&status)) != pid && r >= 0) { }       /* orphans of the test are adopted by init: collect them as they come */
        fflush(stdout);
        sleep(1);                                               /* the last lines of its report are still on their way through the serial port */
        gap_reboot(0x100 | (WIFEXITED(status) ? WEXITSTATUS(status) : 99));
    }

    setup_clock();
    printf(TAG " the shrine opens for the day (init, pid %d)\n", getpid());
    start_sshd();
    if (cmdline_has("vnc") && access("/ScarletDevilMansion/bin/vncd", X_OK) == 0 && fork() == 0) { signal(SIGINT, SIG_DFL); setsid(); execl("/ScarletDevilMansion/bin/vncd", "vncd", (char *)NULL); _exit(127); }   /* the VNC server, only with "vnc" (docs/VNC.md; it restarts itself) */
    start_update_watch();
    start_update_pull();

    char autologin[32] = "reimu";
    if (cmdline_has("user=root")) snprintf(autologin, sizeof autologin, "root");
    cmdline_get("autologin=", autologin, sizeof autologin);
    bool ask = cmdline_has("login") || !strcmp(autologin, "none");
    Account cur;
    memset(&cur, 0, sizeof cur);
    if (!ask && !find_account(autologin, &cur)) {
        printf(TAG " there is no resident called '%s'; asking at the door instead\n", autologin);
        ask = true;
    }

    /* Boot into the desktop when there is a screen to draw on, unless "text" is on the command line. A desktop that dies
     * (rather than being logged out of) drops back to the text shell so the machine is never left without a console. */
    bool in_desktop = access("/dev/fb0", F_OK) == 0 && access("/ScarletDevilMansion/bin/hakurei-session", X_OK) == 0 && !cmdline_has("text") && !cmdline_has("nogui");
    bool have_greeter = in_desktop && access("/ScarletDevilMansion/bin/hakurei-greeter", X_OK) == 0;
    bool text_login = cmdline_has("login") || !strcmp(autologin, "none");       /* the text door stays open for later arrivals */
    int greeter_failures = 0;
    bool text_door_once = false;                                         /* the login screen's "Text console" button */

    enum { ST_SESSION, ST_GREETER, ST_LOGIN } state = ST_SESSION;
    int greeter_fd = -1;
    pid_t child = 0;
    long spawned_ms = 0;

    for (;;) {
        if (child == 0) {
            restore_etc(true);                                            /* a USB stick that was mounted after boot */
            if (ask) {
                if (in_desktop && have_greeter && greeter_failures < 3 && !text_door_once) {
                    printf(TAG " opening the login screen\n");
                    child = spawn_greeter(&greeter_fd);
                    state = ST_GREETER;
                } else {
                    child = spawn_text_login();
                    state = ST_LOGIN;
                    text_door_once = false;
                }
            } else {
                child = spawn_session(&cur, in_desktop);
                state = ST_SESSION;
                if (in_desktop) printf(TAG " opening the desktop for %s\n", cur.name);
            }
        }
        if (!spawned_ms) spawned_ms = mono_ms();
        int status = 0;
        keep_passwords();                                                /* a password the distribution's passwd set (see keep_passwords) */
        arm_shadow_watch();
        pid_t pid = wait(&status);
        int werr = errno;
        alarm(0);                                                        /* (the alarm wakes this wait only: what follows, rundir's wait among it, runs without it) */
        if (pid < 0) { if (werr != EINTR) sleep(1); continue; }           /* (EINTR: the alarm of the shadow watch) */
        if (pid == g_sshd) { sshd_ended(status); continue; }
        if (pid == g_feeder) { feeder_ended(status); continue; }
        if (pid != child) continue;                                      /* an adopted orphan */
        int code = WIFEXITED(status) ? WEXITSTATUS(status) : -WTERMSIG(status);
        child = 0;
        if (mono_ms() - spawned_ms < 1000) sleep(1);                 /* something that dies at once must not spin the machine */
        spawned_ms = 0;

        if (state == ST_GREETER) {
            char who[32] = "";
            bool let_in = code == 0 && read_greeted(greeter_fd, who, sizeof who) && find_account(who, &cur);
            if (greeter_fd >= 0) close(greeter_fd);
            greeter_fd = -1;
            if (let_in) {
                greeter_failures = 0;
                ask = false;
            } else if (code == 10) {                                     /* "Text console" */
                text_door_once = true;
                printf(TAG " the text door is open; the login screen returns once it closes\n");
            } else {
                greeter_failures++;
                printf(TAG " the login screen ended (status %d)%s\n", code,
                       greeter_failures >= 3 ? "; the text door will do instead" : "; trying again");
            }
        } else if (state == ST_LOGIN) {
            ask = true;                                                  /* whoever it was has left: back to the door */
            gap_rundir_sweep();                                          /* (login became the shell, so who it was is not known here: every user without a process) */
        } else if (in_desktop && code != 0) {
            /* A desktop that dies (or is shot down with Ctrl+Alt+Backspace) must not hand out a shell for free: the screen lock
             * may have been up. The text door asks who is there; when that session ends the login screen tries again. */
            printf(TAG " the desktop ended (status %d): the text door is open, then the login screen returns\n", code);
            send_home(cur.uid);
            release_rundir(cur.uid);
            text_door_once = true;
            ask = true;
        } else if (in_desktop) {
            printf(TAG " %s left the shrine; the gate closes behind them\n", cur.name);
            send_home(cur.uid);
            release_rundir(cur.uid);
            if (have_greeter) ask = true;
        } else {
            printf(TAG " %s left the shrine (status %d); a new maiden steps in\n", cur.name, code);
            send_home(cur.uid);
            release_rundir(cur.uid);
            if (text_login) ask = true;
        }
    }
}
