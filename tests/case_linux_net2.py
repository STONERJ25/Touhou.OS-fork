"""Sockets and signals for the Linux personality, second round (docs/COMPAT.md, "Sockets, poll and event descriptors" and "Signals"): UNIX-domain SOCK_SEQPACKET
sockets, control messages of Internet sockets, and which blocking calls a handler installed with SA_RESTART restarts. Ordinary C programs, linked statically with
glibc, run under TouhouOS and print what the same program prints on a real Linux.

The programs are tests/linux/src/net2_*.c; what a real Linux prints for them is stored in tests/linux/golden/ by tools/linux-oracle.py (in WSL) and compared here
line by line with the helpers of case_linux.py (the guest downloads the binaries from a server on the host over QEMU's user networking). They talk over the
loopback interface only.

    python tools/qemu-slot.py --slots 3 -- python tests/run_all.py linux_net2_

NET2_ONLY=net2_restart runs only that program; NET_LIMIT=600 sets the time limit of every program (seconds); LINUX_TRACE=1 logs every call to the serial console.
"""
import os
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import test_shell
from harness import test, Qemu
import case_linux as base

# name -> (the command line in the guest, its time limit in seconds)
PROGRAMS = {
    "net2_seqpacket": ("linux /tmp/net2_seqpacket", 300),
    "net2_cmsg": ("linux /tmp/net2_cmsg", 300),
    "net2_restart": ("linux /tmp/net2_restart", 400),
}


_built = False


def run_programs(names, vm_name):
    """Downloads the programs into a guest with a network card, runs each and compares its output with the stored output of a real Linux; every difference is
    collected and reported together. The programs are built (in WSL) once for the three tests of this file: a build of every input takes minutes on a busy PC."""
    global _built
    only = os.environ.get("NET2_ONLY")
    names = [n for n in names if not only or n in only.split(",")]
    if not names:
        return
    if not _built:
        base.build_inputs()
        _built = True
    failures = []
    with base.Inputs() as srv, Qemu(cmdline="text" + base.TRACE, name=vm_name, net="virtio-net-pci") as vm:
        vm.expect(test_shell.PROMPT, timeout=300)
        for n in names:
            base.fetch(vm, srv.port, n)
        for n in names:
            cmd, limit = PROGRAMS[n]
            limit = int(os.environ.get("NET_LIMIT", limit))
            out, rc = base.run(vm, cmd, timeout=limit)
            try:
                base.compare_with_linux(n, out, rc)
            except AssertionError as e:
                failures.append(str(e))
    assert not failures, "\n\n".join(failures)


@test
def linux_net2_seqpacket_matches_linux():
    """UNIX-domain SOCK_SEQPACKET sockets through glibc: socketpair, a bound listener with accept4 and connect, record boundaries (also through read and write,
    and a record of no bytes), a record cut to a short buffer (MSG_TRUNC in msg_flags, the full length with MSG_TRUNC given), MSG_PEEK, MSG_WAITALL that does
    not join records, FIONREAD, a 50000-byte record and EMSGSIZE, MSG_OOB, SCM_RIGHTS and SCM_CREDENTIALS with a record, the sender's name for recvfrom, an
    ignored destination, poll in every state, shutdown and end of file, EPIPE without SIGPIPE, ECONNRESET after the peer (or the listener) closed with records
    unread, ENOTCONN before connect, EPROTOTYPE between socket types: the same output as on a real Linux"""
    run_programs(["net2_seqpacket"], "t-linux-net2-seq")


@test
def linux_net2_cmsg_matches_linux():
    """Control messages through glibc: IP_PKTINFO, IP_RECVTTL and IP_RECVTOS on UDP over 127.0.0.1 (alone and together, in Linux's order), the TTL and TOS of
    the sender's socket and of one datagram (IP_TTL, IP_TOS in sendmsg) and their errors, a source address named by IP_PKTINFO, short control buffers
    (MSG_CTRUNC, a message cut to the room, no buffer); IPV6_RECVPKTINFO, IPV6_RECVHOPLIMIT, IPV6_RECVTCLASS over ::1 with IPV6_HOPLIMIT, IPV6_TCLASS and
    IPV6_PKTINFO in sendmsg and their errors; the control messages an Internet socket ignores; SCM_CREDENTIALS sent explicitly and cut short on a UNIX socket,
    and the levels it ignores: the same output as on a real Linux"""
    run_programs(["net2_cmsg"], "t-linux-net2-cmsg")


@test
def linux_net2_sa_restart_matches_linux():
    """Signal handlers with and without SA_RESTART interrupting blocking calls (signal(7)): read and write of pipes, UNIX sockets of the three types and UDP,
    recvfrom, recvmsg, recvmmsg (also with a timeout argument), send to a full socket, accept of TCP and UNIX listeners, waitpid, futex FUTEX_WAIT, eventfd,
    opening a FIFO are restarted with SA_RESTART; poll, select, epoll_wait, nanosleep, pause, sigsuspend, sigtimedwait, a futex wait with a time limit and the
    socket calls of a socket with SO_RCVTIMEO or SO_SNDTIMEO fail with EINTR either way; a transfer interrupted after some bytes returns their count; the time
    limits of a UNIX socket run out with EAGAIN: the same output as on a real Linux"""
    run_programs(["net2_restart"], "t-linux-net2-restart")
