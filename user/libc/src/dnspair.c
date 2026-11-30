/*
 * Two DNS queries at once: the A and the AAAA question for one name, sent together to one server over one UDP socket, and the rule for
 * how long to wait for the second answer once the first has come. RFC 8305 (Happy Eyeballs v2) section 3, RFC 1035 for the messages.
 *
 * Why: getaddrinfo used to ask A, wait for the answer, then ask AAAA. A resolver (or a middlebox) that drops AAAA questions then cost
 * the whole resolver timeout, twice (the retry), before the first connection could start, although the A answer had been there
 * after a few milliseconds. Asked in parallel, the two answers normally arrive together and the lookup takes one round trip, not two.
 *
 * The rule, in the order the answers come:
 *   - the AAAA answer first, with addresses: return at once (IPv6 is preferred; the connection can start; the A answer, if it is
 *     not there yet, is given up: the caller then connects over IPv6 alone, which is what section 3 says to do);
 *   - the A answer first, with addresses: wait `grace_ms` more (the "Resolution Delay", 50 ms recommended) for the AAAA answer, then
 *     return with what there is;
 *   - an answer that says the name does not exist (NXDOMAIN): return at once, it holds for both kinds of record;
 *   - an answer without addresses (no data, SERVFAIL, ...): keep waiting for the other one, up to the timeout.
 * An answer counts as "with addresses" when its code is 0 and its answer section is not empty (a CNAME alone counts too: the caller
 * follows it). A question that is still unanswered when `timeout_ms` has passed is sent once more, like the single query in netdb.c.
 *
 * Only POSIX calls (socket, connect, send, recv, poll, clock_gettime) and no state, so tests/host/test_dnspair.py builds this same file
 * on Linux and plays the name server that never answers one of the two questions.
 */
#include <errno.h>
#include <poll.h>
#include <stddef.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

int gap_dns_query_pair(const struct sockaddr *server, socklen_t slen, const unsigned char *q4, int q4len, const unsigned char *q6, int q6len,
                       unsigned char *ans4, int cap4, int *n4, unsigned char *ans6, int cap6, int *n6, int timeout_ms, int grace_ms);

static long long pair_now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static unsigned msg_id(const unsigned char *m) { return (unsigned)m[0] << 8 | m[1]; }
static int msg_rcode(const unsigned char *m) { return m[3] & 15; }
static int msg_has_answers(const unsigned char *m) { return msg_rcode(m) == 0 && (m[6] | m[7]) != 0; }

/* q4 and q6 are complete query messages with different ids (netdb.c builds them). *n4 and *n6 become the lengths of the answers, -1
 * for a question nobody answered in time. Returns 0 when at least one answer came, -1 when none did (errno ECONNREFUSED when the
 * server's port is closed, else ETIMEDOUT). */
int gap_dns_query_pair(const struct sockaddr *server, socklen_t slen, const unsigned char *q4, int q4len, const unsigned char *q6, int q6len,
                       unsigned char *ans4, int cap4, int *n4, unsigned char *ans6, int cap6, int *n6, int timeout_ms, int grace_ms) {
    *n4 = *n6 = -1;
    if (q4len < 12 || q6len < 12 || msg_id(q4) == msg_id(q6)) { errno = EINVAL; return -1; }
    int fd = socket(server->sa_family, SOCK_DGRAM, 0);
    if (fd < 0) return -1;
    if (connect(fd, server, slen) < 0) { int e = errno; close(fd); errno = e; return -1; }
    unsigned char buf[1500];
    int refused = 0, done = 0;
    for (int attempt = 0; attempt < 2 && !done && !refused; attempt++) {
        if (*n4 < 0 && send(fd, q4, (size_t)q4len, 0) < 0) break;
        if (*n6 < 0 && send(fd, q6, (size_t)q6len, 0) < 0) break;
        long long deadline = pair_now_ms() + timeout_ms;
        while (!done) {
            long long left = deadline - pair_now_ms();
            if (left <= 0) break;
            struct pollfd p = { fd, POLLIN, 0 };
            int r = poll(&p, 1, (int)left);
            if (r < 0 && errno == EINTR) continue;
            if (r <= 0) break;
            ssize_t n = recv(fd, buf, sizeof buf, 0);
            if (n < 0) {
                if (errno == EINTR) continue;
                if (errno == ECONNREFUSED) refused = 1;                 /* port unreachable: nobody is there */
                break;
            }
            if (n < 12 || !(buf[2] & 0x80)) continue;                   /* not an answer */
            int is4 = msg_id(buf) == msg_id(q4), is6 = msg_id(buf) == msg_id(q6);
            if ((!is4 && !is6) || (is4 && *n4 >= 0) || (is6 && *n6 >= 0)) continue;   /* not ours, or the answer to the first sending come late */
            unsigned char *dst = is4 ? ans4 : ans6;
            int cap = is4 ? cap4 : cap6;
            if (n > cap) n = cap;
            for (ssize_t i = 0; i < n; i++) dst[i] = buf[i];
            *(is4 ? n4 : n6) = (int)n;
            if (*n4 >= 0 && *n6 >= 0) done = 1;                         /* both are here */
            else if (msg_rcode(buf) == 3) done = 1;                     /* the name does not exist: true for the other kind too */
            else if (is6 && msg_has_answers(buf)) done = 1;             /* IPv6 addresses: connecting can start */
            else if (is4 && msg_has_answers(buf)) {                     /* IPv4 addresses: a short grace for the AAAA answer */
                long long g = pair_now_ms() + grace_ms;
                if (g < deadline) deadline = g;
                attempt = 2;                                            /* and no second sending of the AAAA question after it */
            }
        }
    }
    close(fd);
    if (*n4 >= 0 || *n6 >= 0) return 0;
    errno = refused ? ECONNREFUSED : ETIMEDOUT;
    return -1;
}
