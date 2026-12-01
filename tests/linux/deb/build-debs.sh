#!/bin/sh
# Builds the test packages of tests/case_linux_apt.py with the dpkg-deb of the machine it runs on (WSL's Ubuntu), and a flat apt repository of them:
#   OUT/hello-gensokyo_1.0_all.deb                   installed with dpkg -i (a script, a configuration file, maintainer scripts, an alternative)
#   OUT/suid-probe_1.0_amd64.deb                     installed with dpkg -i: this machine's /usr/bin/id as /usr/bin/suid-probe, setuid and setgid root (the
#                                                    program is copied in here, never committed; the default Linux root has its libraries)
#   OUT/kappa-daemon_1.0_all.deb                     installed with dpkg -i: its postinst adds the system user kappad with useradd
#   OUT/repo/hello-gensokyo_1.0_all.deb, OUT/repo/shrine-bell_1.0_all.deb, OUT/repo/Packages, OUT/repo/Packages.gz
#                                                    a `deb [trusted=yes] file:/... ./` repository; shrine-bell depends on hello-gensokyo and has an init script
# The sources are the directories next to this script. They are copied to a directory of WSL's own first: dpkg-deb wants the modes of a Linux file system
# (a file under /mnt/c has the modes of the Windows mount), and the packages are built with --root-owner-group so that no owner of this machine gets in.
set -eu
SRC=$(cd "$(dirname "$0")" && pwd)
OUT=$1
WORK=$(mktemp -d /tmp/touhou-debs-XXXXXX)
trap 'rm -rf "$WORK"' EXIT
mkdir -p "$OUT/repo"
rm -f "$OUT"/*.deb "$OUT"/repo/*
for pkg in hello-gensokyo shrine-bell suid-probe kappa-daemon; do
    cp -r "$SRC/$pkg" "$WORK/$pkg"
    find "$WORK/$pkg" -type d -exec chmod 0755 {} +
    find "$WORK/$pkg" -type f -exec chmod 0644 {} +
    for x in "$WORK/$pkg"/DEBIAN/preinst "$WORK/$pkg"/DEBIAN/postinst "$WORK/$pkg"/DEBIAN/prerm "$WORK/$pkg"/DEBIAN/postrm "$WORK/$pkg"/usr/bin/* "$WORK/$pkg"/etc/init.d/*; do
        [ -f "$x" ] && chmod 0755 "$x"
    done
    arch=all
    if [ "$pkg" = suid-probe ]; then
        mkdir -p "$WORK/$pkg/usr/bin"
        cp /usr/bin/id "$WORK/$pkg/usr/bin/suid-probe"
        chmod 6755 "$WORK/$pkg/usr/bin/suid-probe"
        arch=amd64
    fi
    SOURCE_DATE_EPOCH=1767225600 dpkg-deb --root-owner-group -Zgzip --build "$WORK/$pkg" "$OUT/repo/${pkg}_1.0_${arch}.deb" >/dev/null
done
cp "$OUT/repo/hello-gensokyo_1.0_all.deb" "$OUT/hello-gensokyo_1.0_all.deb"
mv "$OUT/repo/suid-probe_1.0_amd64.deb" "$OUT/suid-probe_1.0_amd64.deb"      # not in the repository: dpkg -i only
mv "$OUT/repo/kappa-daemon_1.0_all.deb" "$OUT/kappa-daemon_1.0_all.deb"
cd "$OUT/repo"
dpkg-scanpackages --multiversion . /dev/null 2>/dev/null > Packages
gzip -9nkf Packages
ls -l "$OUT" "$OUT/repo"
