/*
 * kill_perm: who may send a signal to whom, as kill(2) says: "For a process to have permission to send a signal, it must either be privileged (CAP_KILL), or the
 * real or effective user ID of the sending process must equal the real or saved set-user-ID of the target process." The target's effective id does not count,
 * and the sender's saved one does not either. Run as root: for each pair of credentials a target child takes its ids (setresuid) in a process group of its own,
 * a sender child takes its own, and the sender's kill(pid, 0), tgkill(pid, pid, 0) and kill(-pgid, 0) are printed (0 or the errno's name). Nothing printed
 * differs between machines, so a real Linux's output is the specification (tools/linux-oracle.py runs it as root, tests/case_followups_linux.py on TouhouOS).
 *
 * Signal 0 checks the permission and sends nothing. SIGCONT's own rule (any process of the same session) is not looked at here.
 */
#define _GNU_SOURCE
#pragma GCC diagnostic ignored "-Wunused-result"
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

typedef struct { unsigned r, e, s; } Ids;

/* 0 ok, 1 EPERM, 2 ESRCH, 3 anything else */
static int code(long rc) { return rc == 0 ? 0 : errno == EPERM ? 1 : errno == ESRCH ? 2 : 3; }
static const char *word(int c) { return c == 0 ? "0" : c == 1 ? "EPERM" : c == 2 ? "ESRCH" : "other"; }

static void one(const char *what, Ids t, Ids s) {
    int ready[2], go[2];
    if (pipe(ready) || pipe(go)) { perror("pipe"); exit(1); }
    pid_t target = fork();
    if (target == 0) {
        setpgid(0, 0);
        if (setresuid(t.r, t.e, t.s)) _exit(9);
        char c = 'r';
        write(ready[1], &c, 1);
        read(go[0], &c, 1);                                     /* until the sender has tried */
        _exit(0);
    }
    char c;
    if (read(ready[0], &c, 1) != 1) { printf("%s: the target could not take its ids\n", what); fflush(stdout); }
    pid_t sender = fork();
    if (sender == 0) {
        if (setresuid(s.r, s.e, s.s)) _exit(63);
        int a = code(kill(target, 0));
        int b = code(syscall(SYS_tgkill, target, target, 0));
        int g = code(kill(-target, 0));
        _exit(a | b << 2 | g << 4);
    }
    int st = 0;
    waitpid(sender, &st, 0);
    write(go[1], "g", 1);
    waitpid(target, NULL, 0);
    close(ready[0]); close(ready[1]); close(go[0]); close(go[1]);
    int x = WIFEXITED(st) ? WEXITSTATUS(st) : 63;
    if (x == 63) { printf("%s: the sender could not take its ids\n", what); return; }
    printf("%s: target uid %u %u %u, sender uid %u %u %u: kill %s, tgkill %s, kill(-pgid) %s\n", what, t.r, t.e, t.s, s.r, s.e, s.s,
           word(x & 3), word(x >> 2 & 3), word(x >> 4 & 3));
    fflush(stdout);
}

int main(void) {
    if (geteuid() != 0) { printf("kill_perm: run me as root\n"); return 1; }
    setvbuf(stdout, NULL, _IOLBF, 0);
    const unsigned A = 1000, B = 1001, C = 1002;
    printf("-- kill(2): the sender's real or effective uid against the target's real or saved uid\n");
    one("same user", (Ids){ A, A, A }, (Ids){ A, A, A });
    one("another user", (Ids){ A, A, A }, (Ids){ B, B, B });
    one("the target's effective id only", (Ids){ A, B, A }, (Ids){ B, B, B });
    one("the target's saved id", (Ids){ A, B, C }, (Ids){ C, C, C });
    one("the target's saved id, set-user-ID style", (Ids){ A, B, B }, (Ids){ B, B, B });
    one("the target's effective id, another real and saved", (Ids){ B, A, B }, (Ids){ A, A, A });
    one("the sender's effective id against the target's real", (Ids){ A, A, A }, (Ids){ B, A, B });
    one("the sender's real id against the target's real", (Ids){ A, A, A }, (Ids){ A, B, B });
    one("the sender's real id against the target's saved", (Ids){ B, B, A }, (Ids){ A, C, C });
    one("the sender's saved id only", (Ids){ A, A, A }, (Ids){ B, B, A });
    one("the sender's effective id against the target's effective", (Ids){ B, C, B }, (Ids){ A, C, A });
    one("the sender's real id against the target's effective", (Ids){ B, C, B }, (Ids){ C, A, A });
    printf("-- privileged senders\n");
    one("root", (Ids){ A, B, C }, (Ids){ 0, 0, 0 });
    one("an effective root", (Ids){ A, B, C }, (Ids){ B, 0, B });
    one("a real root that is not effective", (Ids){ A, B, C }, (Ids){ 0, A, 0 });
    one("a saved root only", (Ids){ B, B, B }, (Ids){ A, A, 0 });
    printf("-- targets that are root\n");
    one("a user against root", (Ids){ 0, 0, 0 }, (Ids){ A, A, A });
    one("a user against a set-user-ID-root program it runs", (Ids){ A, 0, 0 }, (Ids){ A, A, A });
    one("a user against a program that dropped root for it", (Ids){ 0, A, 0 }, (Ids){ A, A, A });
    return 0;
}
