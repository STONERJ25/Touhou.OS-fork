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
