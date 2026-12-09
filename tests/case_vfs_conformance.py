"""Answers of the VFS that Linux programs compare with Linux (kernel/fs/vfs.c, docs/COMPAT.md "Paths: the order of the checks, and PATH_MAX"): open(2) with
O_CREAT|O_EXCL never follows a final symbolic link (EEXIST whatever the link names), link(2) looks at the new name before it refuses a directory as the old one,
and getdents of / says what lstat says (/tmp and /home are directories to a Linux process). tests/linux/src/vfs_edges.c and vfs_rootdir.c print the answers;
what a real Linux printed is in tests/linux/golden/ (tools/linux-oracle.py). The native system calls use the same functions (vfs_open_root, vfs_link,
vfs_readdir), so the Linux programs speak for them too, except where the two personalities differ on purpose (a native process sees /tmp as a link).

    python tools/qemu-slot.py --slots 3 -- python tests/run_all.py vfs_conformance
"""
import test_shell
from harness import test, Qemu


@test
def vfs_conformance_open_excl_and_link_order():
    """vfs_edges (Linux, glibc) on the guest's /tmp: O_CREAT|O_EXCL on a file, a directory and on symbolic links that dangle, loop, name a name longer than
    NAME_MAX or lead through a file is EEXIST every time and creates no target; O_CREAT without O_EXCL follows the same links; link(2) of a directory onto names
    that exist, cannot be made or could be made; link(2) of symbolic links: the same lines as on a real Linux"""
    from case_linux import Inputs, build_inputs, compare_with_linux, fetch, run
    build_inputs()
    with Inputs() as srv, Qemu(cmdline="text", name="t-vfs-edges", net="virtio-net-pci") as vm:
        vm.expect(test_shell.PROMPT, timeout=300)
        fetch(vm, srv.port, "vfs_edges")
        for _ in range(2):                                  # twice: the program removes what it made, so a second run starts from nothing again
            out, rc = run(vm, "linux /tmp/vfs_edges", timeout=120)
            compare_with_linux("vfs_edges", out, rc)


@test
def vfs_conformance_long_paths_and_linkat():
    """path_long (Linux, glibc): PATH_MAX is Linux's 4096 (2026-12-08): nineteen directories made by absolute paths up to 3837 bytes, a file at 3989 bytes written
    and read, getcwd with the whole path at every level (Process.cwd_path was 256 bytes) and ERANGE one byte short, a path of 4095 bytes looked up and one of 4096
    ENAMETOOLONG, links with targets of 2832 and 4095 bytes read back whole and followed; linkat without and with AT_SYMLINK_FOLLOW (the flag was ignored),
    a dangling link ENOENT, a link to a directory EPERM, linkat between two directory descriptors (was ENOSYS): the same lines as on a real Linux"""
    from case_linux import Inputs, build_inputs, compare_with_linux, fetch, run
    build_inputs()
    with Inputs() as srv, Qemu(cmdline="text", name="t-vfs-pathlong", net="virtio-net-pci") as vm:
        vm.expect(test_shell.PROMPT, timeout=300)
        fetch(vm, srv.port, "path_long")
        for _ in range(2):                                  # twice: the program removes its tree, so a second run starts from nothing again
            out, rc = run(vm, "linux /tmp/path_long", timeout=300)
            compare_with_linux("path_long", out, rc)


@test
def vfs_conformance_positional_io_and_appends_from_threads():
    """pio_threads (Linux, glibc, five threads on one descriptor): pwrite and pwritev at offsets of their own, each read back at once with pread or preadv, while a
    fifth thread writes records with plain write() from the shared offset; the offset moves only by the plain writes, and a pread of the whole file leaves it
    alone; then two threads append 1500-byte records through descriptors of their own and none is lost or cut: the same lines as on a real Linux (the ext4
    review's F16 and F7)"""
    from case_linux import Inputs, build_inputs, compare_with_linux, fetch, run
    build_inputs()
    with Inputs() as srv, Qemu(cmdline="text", name="t-vfs-pio", net="virtio-net-pci") as vm:
        vm.expect(test_shell.PROMPT, timeout=300)
        fetch(vm, srv.port, "pio_threads")
        out, rc = run(vm, "linux /tmp/pio_threads", timeout=600)
        compare_with_linux("pio_threads", out, rc)


# A native program, compiled on the guest: the open that creates a file with a read-only mode still writes, and only the next open for writing is refused.
NATIVE_CREATE_RO = """/* tests/case_vfs_conformance.py: O_CREAT|O_RDWR with mode 0444 in a native process */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

int main(void) {
    const char *p = "/tmp/native_create_ro";
    unlink(p);
    umask(022);
    int fd = open(p, O_CREAT | O_RDWR | O_EXCL, 0444);
    printf("create with 0444 and O_RDWR: %s\\n", fd >= 0 ? "ok" : strerror(errno));
    if (fd >= 0) { printf("write: %d\\n", (int)write(fd, "data\\n", 5)); close(fd); }
    struct stat st;
    printf("mode: %o\\n", stat(p, &st) == 0 ? (unsigned)(st.st_mode & 07777) : 0u);
    errno = 0;
    fd = open(p, O_WRONLY);
    printf("a second open for writing: %s\\n", fd >= 0 ? "ok" : errno == EACCES ? "EACCES" : strerror(errno));
    if (fd >= 0) close(fd);
    unlink(p);
    return 0;
}
"""


@test
def vfs_conformance_create_with_a_read_only_mode():
    """The native side of vfs_edges' last section (2026-12-08, found through Git under winrun): a native program, compiled on the guest and run as reimu, creates a
    file with O_CREAT|O_RDWR|O_EXCL and mode 0444, writes to it through that descriptor, and is refused (EACCES) only when it opens the file for writing again"""
    from case_linux import INPUTS, Inputs, fetch, run
    INPUTS.mkdir(parents=True, exist_ok=True)
    (INPUTS / "create_ro.c").write_text(NATIVE_CREATE_RO, encoding="utf-8")
    with Inputs() as srv, Qemu(cmdline="text", name="t-vfs-create-ro", net="virtio-net-pci") as vm:
        vm.expect(test_shell.PROMPT, timeout=300)
        fetch(vm, srv.port, "create_ro.c")
        out, rc = run(vm, "cc -o /tmp/create_ro /tmp/create_ro.c && /tmp/create_ro", timeout=180)
        assert rc == 0 and out.splitlines() == ["create with 0444 and O_RDWR: ok", "write: 5", "mode: 444", "a second open for writing: EACCES"], f"status {rc}: {out!r}"


# A native program, compiled on the guest by its own cc: what readdir of / says about tmp and home to a native process.
NATIVE_ROOTDIR = """/* tests/case_vfs_conformance.py: readdir of / in a native process */
#include <dirent.h>
#include <stdio.h>
#include <string.h>

int main(void) {
    DIR *d = opendir("/");
    struct dirent *e;
    while ((e = readdir(d)) != NULL)
        if (!strcmp(e->d_name, "tmp") || !strcmp(e->d_name, "home"))
            printf("native %s: %s\\n", e->d_name, e->d_type == DT_LNK ? "a symbolic link" : e->d_type == DT_DIR ? "a directory" : "something else");
    closedir(d);
    return 0;
}
"""


@test
def vfs_conformance_root_listing_agrees_with_lstat():
    """vfs_rootdir (Linux, glibc): getdents of / and of /tmp/.. says what lstat says about every entry, tmp and home included (directories to a Linux process
    since phase 1B, as on a real Linux); a native program compiled on the guest still reads tmp and home as symbolic links in the same listing (review F14)"""
    from case_linux import INPUTS, Inputs, build_inputs, compare_with_linux, fetch, run
    build_inputs()
    (INPUTS / "rootdir_native.c").write_text(NATIVE_ROOTDIR, encoding="utf-8")
    with Inputs() as srv, Qemu(cmdline="text", name="t-vfs-rootdir", net="virtio-net-pci") as vm:
        vm.expect(test_shell.PROMPT, timeout=300)
        fetch(vm, srv.port, "vfs_rootdir")
        out, rc = run(vm, "linux /tmp/vfs_rootdir", timeout=120)
        compare_with_linux("vfs_rootdir", out, rc)
        fetch(vm, srv.port, "rootdir_native.c")
        out, rc = run(vm, "cc -o /tmp/rootdir_native /tmp/rootdir_native.c && /tmp/rootdir_native", timeout=180)
        assert rc == 0 and set(out.splitlines()) == {"native tmp: a symbolic link", "native home: a symbolic link"}, f"status {rc}: {out!r}"
        out, rc = run(vm, "readlink /tmp /home")
        assert out.splitlines() == ["BambooForest", "HumanVillage"], out
