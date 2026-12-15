/* hakurei-session: starts the window server and the desktop shell, and ends when either of them does. In a desktop (not the login screen) it also
 * starts the Wayland bridge, when the installed Linux root has libwayland-client, so the Linux programs started from the desktop find
 * $XDG_RUNTIME_DIR/wayland-0 from the first moment (docs/WAYLAND.md, "State: W1": why at login and not on demand). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <signal.h>
#include <stdbool.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <gensokyo.h>

#define BRIDGE "/ScarletDevilMansion/bin/wayland-bridge"

static pid_t spawn(const char *path) {
    pid_t pid = fork();
    if (pid == 0) {
        execl(path, path, (char *)NULL);
        _exit(127);
    }
    return pid;
}

/* Does the Linux root have what a Wayland program links against? Without it there is nobody to serve, and the bridge is not started. */
static bool wayland_wanted(void) {
    static const char *const libs[] = { "/usr/lib/x86_64-linux-gnu/libwayland-client.so.0", "/usr/lib64/libwayland-client.so.0",
                                        "/usr/lib/libwayland-client.so.0" };
    struct stat st;
    if (stat(BRIDGE, &st) < 0) return false;
    for (unsigned i = 0; i < sizeof libs / sizeof libs[0]; i++) if (stat(libs[i], &st) == 0) return true;
    return false;
}

/* hakurei-session            the desktop: window server + hakurei-shell (+ the Wayland bridge, see above)
 * hakurei-session --greeter  the login screen: window server + hakurei-greeter (run by init as root) */
int main(int argc, char **argv) {
    const char *front = "/ScarletDevilMansion/bin/hakurei-shell";
    if (argc > 1 && !strcmp(argv[1], "--greeter")) front = "/ScarletDevilMansion/bin/hakurei-greeter";
    else gap_session_env((unsigned)getuid(), "wayland");      /* a desktop is a Wayland session for what it starts, also one started by hand from a text console (docs/WAYLAND.md) */
    gap_setname("session");
    pid_t server = spawn("/ScarletDevilMansion/bin/fairyd");
    if (server < 0) { perror("hakurei-session: fork"); return 1; }
    struct stat st;
    int waited = 0;
    /* Up to 5 s for the window server to listen: a socket of this user's at the name, not a link or another user's leftover (a name in the sticky /tmp/fairy
     * that somebody else planted would otherwise start the shell before the server; docs/DESKTOP.md, "Who may talk to fairyd"). */
    while (!(lstat("/tmp/fairy/fairyd.sock", &st) == 0 && (st.st_mode & S_IFMT) == S_IFSOCK && st.st_uid == geteuid()) && waited < 100) {
        int status;
        if (waitpid(server, &status, WNOHANG) == server) { fprintf(stderr, "hakurei-session: the window server did not start\n"); return 2; }
        usleep(50000);
        waited++;
    }
    bool desktop = !(argc > 1 && !strcmp(argv[1], "--greeter"));
    pid_t bridge = desktop && wayland_wanted() ? spawn(BRIDGE) : -1;
    int bridge_restarts = 0;
    pid_t shell = spawn(front);
    int rc = 0;
    for (;;) {
        int status = 0;
        pid_t pid = wait(&status);
        if (pid < 0) break;
        if (pid == shell) { rc = WIFEXITED(status) ? WEXITSTATUS(status) : 1; break; }
        if (pid == server) { rc = 3; break; }
        if (pid == bridge) {                                                    /* a crash: start it again, three times at most */
            bridge = -1;
            if (WIFEXITED(status) && WEXITSTATUS(status) == 0) gap_log("the Wayland bridge ended");   /* by itself: fairyd went away */
            else if (bridge_restarts++ < 3) {
                gap_log("the Wayland bridge ended; starting it again");
                sleep(1);
                bridge = spawn(BRIDGE);
            } else gap_log("the Wayland bridge ended a fourth time; the session goes on without it");
        }
    }
    if (bridge > 0) kill(bridge, SIGTERM);
    if (rc != 3) kill(server, SIGTERM);
    kill(shell, SIGTERM);
    for (int i = 0; i < 40; i++) {                                              /* give them a moment, then insist */
        int status;
        pid_t a = waitpid(server, &status, WNOHANG), b = waitpid(shell, &status, WNOHANG);
        (void)a; (void)b;
        if (kill(server, 0) < 0 && kill(shell, 0) < 0) break;
        usleep(50000);
    }
    kill(server, SIGKILL);
    kill(shell, SIGKILL);
    while (waitpid(-1, NULL, WNOHANG) > 0) { }
    return rc;
}
