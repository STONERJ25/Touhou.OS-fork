# Accounts, login and privilege

Gensokyo is a multi-user system: every process has an owner, files have owners and permission bits, and some programs
(`su`, `sudo`, `passwd`) borrow root's authority through the setuid bit. This page covers who lives here, how they get
in, and what stops them stepping on each other.

## Who lives here

| name       | uid  | what they are                                                        |
|------------|------|----------------------------------------------------------------------|
| `root`     | 0    | Yukari Yakumo, the boundary itself. Locked: nobody logs in as root.  |
| `reimu`    | 1000 | Reimu Hakurei, the default resident (autologin, no password)         |
| `marisa`   | 1001 | Marisa Kirisame; in `/Hakurei/etc/sudoers`: she borrows everything anyway |
| `sakuya`   | 1002 | Sakuya Izayoi                                                        |
| `sumireko` | 1003 | Sumireko Usami, an outsider: no seat at the shrine (see below)       |

Each resident has a home in `/HumanVillage/<name>` (also reachable as `/home/<name>`) and a group of the same name.
Group `shrine` (gid 100) is the *seat* group: members may use the display and input devices (so they can run the
desktop) and may restart or power off the machine. Everyone except Sumireko is a member.

The default accounts have **empty passwords** so the system boots straight into a usable desktop; set real ones with
`passwd` (see below). `/etc` (and `/Hakurei/etc`, TouhouOS's own settings) live in the in-memory root filesystem and are rebuilt from the initrd on every boot; when a
HUMANVILLAGE volume is mounted, `passwd`, `shadow` and `group` (with the host name, the time zone and the network and update
settings) are also kept on it in `/HumanVillage/.system/etc` and put back by `init` before anyone logs in, so passwords and
accounts survive a restart. Without a volume they last until the next restart, as the homes do. See "Kept across restarts" below
and [PERSISTENT_ETC.md](PERSISTENT_ETC.md).

## The files

* `/etc/passwd` -- `name:x:uid:gid:full name:home:shell`
* `/etc/group` -- `name:x:gid:member,member`
* `/etc/shadow` -- `name:hash:...`, owned by root, mode 0600. Since 2026-12-08 a new hash is SHA-512 crypt, `$6$<salt>$<86 characters>`
  (5000 rounds; `user/libc/src/crypto.c`, written from the public specification "Unix crypt using SHA-256 and SHA-512"), the hash the Linux
  distribution's `su`, `sudo`, `login` and `passwd` read and write through pam_unix, so one password works for both sides
  ([UNIFIED_ROOT.md](UNIFIED_ROOT.md), "State: Linux privileges"). The older `$gap$<salt>$<sha256 hex>` (a salted SHA-256 repeated 3001 times)
  is still accepted until the next `passwd`; `$5$` is read too; yescrypt (`$y$`) is a valid line that TouhouOS's tools cannot check.
  An **empty** hash means "no password needed", `!` means the account is locked.
* `/Hakurei/etc/sudoers` -- one rule per line: `name`, `name NOPASSWD`, `%group`, `%group NOPASSWD`, `ALL`; `#` starts a comment.
  It lives with TouhouOS's own settings, not in `/etc`, because a distribution's `sudo` reads `/etc/sudoers` in another format
  ([UNIFIED_ROOT.md](UNIFIED_ROOT.md), rule 4).

`passwd`, `group` and `shadow` are in `/etc`, in the formats of Linux, because every program reads them (a Linux program through glibc
too). The login shell of the shipped accounts and the default of `adduser` is `/ScarletDevilMansion/bin/gapsh`: since 2026-11-30 TouhouOS's
programs live in `/ScarletDevilMansion/bin` and `/ScarletDevilMansion/sbin`, and `/bin` is a link to `usr/bin`, a distribution's.

## Kept across restarts

`passwd`, `adduser` and `deluser` write through `etc_commit()` (libgap, `<etcstore.h>`): the new text is checked, `/etc/NAME` is
replaced atomically (a sibling `NAME.new`, born with its final mode, renamed over it) and, with a HUMANVILLAGE volume, the same
text goes to `/HumanVillage/.system/etc/NAME` (written, synced, renamed, synced), so a power cut leaves the old or the new file.
`su` and `eiki` write nothing; the Control Panel's *Change password...* runs `passwd`. When the volume cannot keep a change (it is
mounted read-only after an unclean shutdown) the tool says that the change lasts only until the next restart.

**A password set outside TouhouOS's `passwd` is kept too** (since 2026-12-15). The Linux distribution's `passwd` (and `chpasswd`, `usermod -p`: shadow-utils and
pam_unix) writes `/etc/shadow` itself, a new file renamed over the old one, never through `etc_commit`, so until then the next start brought the old password
back. `init` now looks at `/etc/shadow` every two seconds while a HUMANVILLAGE volume is mounted (an alarm wakes its wait; also whenever a session ends): when
root's or a resident's password hash changed since it last looked and the copy on the volume does not have the new one yet (after TouhouOS's own `passwd` it
has), it keeps the file as `passwd` would (`etc_save`: root and the people only, written, synced, renamed) and Keine says whose (`[Keine] a password set outside
TouhouOS's passwd (reimu) is kept on the HUMANVILLAGE volume, as passwd keeps one`). Only a changed password does that: any other hand edit of `shadow` is kept
with `sudo etckeep save shadow` as before, and the first look at boot only notes what is there (a kept copy the restore found damaged is not overwritten by the
defaults the start fell back to). A power cut within those two seconds loses the change; a read-only volume gets a line that says so. Test:
`followups_a_password_set_elsewhere_is_kept` (`tests/case_followups.py`: the hash goes in the way shadow-utils writes it, a new file renamed over `/etc/shadow`;
after a restart the password logs in).

At boot `init` checks every kept file before it replaces the initrd default; a damaged one is skipped with one line in the log
(`[Keine] /HumanVillage/.system/etc/passwd is damaged (line 2: ...): Keine falls back to the initrd default`). Each file falls
back on its own, so a damaged `shadow` brings back the default (empty) passwords of the residents.

The volume keeps TouhouOS's own shells in the spelling of the systems from before the programs moved, `/bin/gapsh` (since 2026-12-01, the
lead's rule after the review's F3 and F4): whatever writes `passwd` to the volume (`adduser`, `deluser`, `sudo etckeep save passwd`) writes
`/ScarletDevilMansion/bin/NAME` as `/bin/NAME` when `/bin/NAME` does not exist, so an update that is rolled back to such a system still lets
everyone log in. `init` reads them back on the way into `/etc/passwd`: `/bin/NAME` or `/sbin/NAME` becomes `/ScarletDevilMansion/bin/NAME`
(`sbin`) when `/bin/NAME` does not exist and TouhouOS's program does (`etc_migrate()` in `user/libc/src/etcstore.c`), with one line
(`[Keine] /HumanVillage/.system/etc/passwd names 4 of TouhouOS's shells as /bin/NAME, the spelling an older build reads: /etc/passwd has them
in /ScarletDevilMansion`). Any other shell stays as written: `adduser -s /bin/bash` gets the distribution's bash (it logs in once a distribution
is installed), and `/bin/sh` stays `/bin/sh` (TouhouOS's fallback to gapsh, or the distribution's dash). A copy kept by such an older system
is read the same way. `shadow` and `group` need nothing: their contents name no programs. Tests: `accounts_persist_before_the_move` in
`tests/case_etc.py`, `review_unify_bin_bash_shell_kept` in `tests/case_review_unify.py`.

The kept `shadow` stays root's although FAT stores no permissions: the FAT driver presents a top-level `.system` directory as
root's with modes 0700/0600 on every mount, so `ls /HumanVillage/.system` and `cat /HumanVillage/.system/etc/shadow` are refused
for residents (`tests/case_etc.py`, `etc_shadow_permissions`); the block devices are 0600 root. A stick taken to another computer is
readable there, `shadow` included. New homes on the volume belong to their resident at once: `adduser`, `deluser` and `init`
hand the volume the residents of `/etc/passwd` (`FATIOC_USERS_RELOAD`).

`etckeep` lists what is kept, `etckeep check` explains a damaged file, `sudo etckeep save FILE` keeps a hand edit and
`sudo etckeep forget FILE` brings the default back at the next boot.

## Credentials in the kernel

Each process carries an effective uid/gid (what permission checks use), a real uid/gid (who really started it), a saved
set-user-ID and set-group-ID (since 2026-12-08: what `exec` gave it, so a set-user-ID program can step down to its user and
back up) and its supplementary groups: TouhouOS's own `setgroups` takes 16, the Linux personality's up to 65536 as Linux does
(since 2026-12-15; a list longer than 16 is sorted and shared on the heap by the processes forked since, so a process grows by
one pointer, `kernel/sys/creds.c`). Who may signal whom: root, or the same user by the real or effective ids on either side for a
native sender; a Linux program goes by kill(2)'s rule (since 2026-12-15), its real or effective uid against the target's real or
saved one, so a daemon of root's that took a resident's effective id is not hers to kill (`kernel/linux/signal.c`). The kernel honours the setuid and setgid bits at `exec`, for native and Linux
programs alike since 2026-12-08, so a program owned by root with mode `4755` runs with root's effective uid whoever
started it (not after `prctl(PR_SET_NO_NEW_PRIVS)`). A native program gets them only from the root tmpfs, where the initrd
puts `su`, `passwd`, `eiki` and `pwcheck`; on a disk or in `/tmp` its bits are ignored (a Linux program's count wherever
it lives, unless the mount is `nosuid`). `setuid`/`setgid` follow the usual rules: root may become anyone
(all three ids), everyone else may only re-assert the ids they already have. The Linux personality's calls follow the
manual pages exactly, as a real Linux's do (`tests/case_linux_privileges.py`); see COMPAT.md.

Directories with the sticky bit (`/BambooForest`, i.e. `/tmp`, and `/Netherworld`, the trash) let everyone create
entries but only the entry's owner, the directory's owner or root remove or rename them.

## Programs

* `login` -- asks for a name and password on the console, drops privileges and becomes the resident's login shell.
* `su [-c command] [user]` -- become another user (root by default). Setuid root. No password for accounts that have
  none, otherwise three tries.
* `eiki` (and `sudo`, a link to it) -- run a command as root or another user, if `/Hakurei/etc/sudoers` allows it. Anyone
  else gets the traditional answer: *"reimu is not in the sudoers file. This incident will be reported to Eiki."*
  and a line in the kernel log (`[Eiki] reimu tried to borrow root's power and was refused`). Setuid root.
* `passwd [user]` -- change a password (asks for the current one first if there is one). Leaving the new password
  empty removes the password. Setuid root; only root may change someone else's.
* `adduser [-c "Full Name"] [-s shell] [-L] [--no-seat] NAME` -- root only (`sudo adduser ...`). Creates the passwd,
  group and shadow entries, the home directory and, unless `--no-seat`, membership in `shrine`. It asks for a password;
  `-L` creates the account locked instead. `deluser [--remove-home] NAME` undoes it.
* `logger [-t TAG] message...` -- one line into the kernel log, handy from scripts and from a desktop terminal.

## The door: how init lets people in

`/ScarletDevilMansion/sbin/init` decides who is at the console and what they get:

1. **Autologin** (the default): `reimu`'s desktop opens straight away, as before.
2. **Ask at the door**, with `login` on the kernel command line (or `autologin=none`): on a machine with a display
   the **login screen** (`hakurei-greeter`) appears; in text mode (`text login`) the classic `gensokyo login:` prompt does.
3. `autologin=NAME` opens NAME's session instead of reimu's; `user=root` is the old spelling for root.

Logging out of the desktop always returns to the door, so switching user is just *Shut down... -> Log out*. When a
resident leaves, any process they left behind is sent home (killed), so nothing lingers on their account.

### The login screen

`init` starts `hakurei-session --greeter` as root: a private window server (`fairyd`) plus `hakurei-greeter`, which
draws the moonlit wallpaper, a card with an avatar for every resident who has a seat, and a password field. A wrong
password makes the card shake its head and shuts the gate for a moment; the attempt is logged. A correct one makes the
greeter write the resident's name to a pipe that `init` handed it (`$GREETER_FD`) and exit; `init` then tears the
window server down and starts that resident's own session. *Tab* and the arrow keys switch resident; accounts
without a password just need *Enter*.

Buttons in the corner: **Text console** (exit status 10: `init` opens the text `login` prompt once, and returns to
the login screen when that shell ends), **Shut down** and **Restart**. If the greeter keeps dying (three times in a
row) `init` falls back to the text prompt for good, so the machine is never left without a way in.

## The screen lock

*Start -> Lock screen*, the desktop menu, or **Super+L** runs `hakurei-lock`: a full-screen window flagged `FW_LOCK`
that the window server treats as the only thing on the machine. While it exists no other window can take the keyboard,
every shortcut (Alt+Tab, Ctrl+Alt+T, the launcher) is switched off, and nothing is drawn in front of it. It shows the
resident's avatar and a password field; the password is checked by `/ScarletDevilMansion/sbin/pwcheck`, a tiny setuid-root helper that
answers only for the user who runs it (so the lock itself never reads `/etc/shadow`). A wrong password shakes the card
and shuts the gate for a moment; an account without a password just needs *Enter*.

The one way past it is the kernel's emergency exit, Ctrl+Alt+Backspace, which kills the window server. `init` does not
reward that with a free shell: it opens the text `login` prompt, and the login screen returns afterwards.

## What the seat group guards

* `/dev/fb0` and `/dev/input/events` are owned by group `shrine` (mode 0660): without the group, no desktop.
* `reboot` / `poweroff` (and the desktop's *Shut down* buttons) work for root and for `shrine` members. An outsider
  gets `poweroff: Operation not permitted` and the machine keeps running.

## Tests

`tests/case_accounts.py` (setuid bits, shadow permissions, sudo/su/passwd flows, adduser/deluser, the sticky bit),
`tests/case_etc.py` (passwords, accounts, time zone and host name across two boots of one disk image; damaged records; the
kept shadow's permissions; `nohumanvillage`; a USB stick),
`tests/case_login.py` (the greeter with a wrong and a right password, switching resident with Tab, text login,
autologin) and `tests/case_power.py` (ACPI poweroff and reset, and the seat check); `tests/case_followups.py` (`followups_a_password_set_elsewhere_is_kept`) and `tests/case_followups_linux.py` (kill's
permission and setgroups beyond 16 groups against a real Linux).
