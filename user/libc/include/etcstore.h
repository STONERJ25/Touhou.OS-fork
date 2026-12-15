#ifndef _ETCSTORE_H
#define _ETCSTORE_H
#include <stddef.h>

/*
 * Keine's records: the system files that survive a restart (docs/PERSISTENT_ETC.md).
 *
 * /etc and /Hakurei/etc live in RAM and are rebuilt from the initrd at every boot. The files named below are also kept on the
 * HUMANVILLAGE volume, in /HumanVillage/.system/etc, and init copies them over the initrd defaults at boot (etc_restore): the
 * shared files (passwd, shadow, group, hostname) to /etc, TouhouOS's own settings (timezone, network.conf, update.conf) to
 * /Hakurei/etc (docs/UNIFIED_ROOT.md, phase 1A). A tool that changes one of them calls etc_commit(): the new text is checked,
 * written to its live path atomically and, when a volume is mounted, to the volume as well (temporary file, sync, rename, sync),
 * so a power cut leaves either the old or the new file.
 */

#define ETC_KEEP_DIR   "/HumanVillage/.system/etc"
#define ETC_MAX_BYTES  65536

/* The kept files, NULL-terminated: passwd shadow group hostname timezone network.conf update.conf. */
extern const char *const etc_kept_names[];

int      etc_is_kept(const char *name);                       /* 1 if NAME is one of the kept files */
unsigned etc_file_mode(const char *name);                     /* 0600 for shadow, 0644 for the rest */
const char *etc_live_path(const char *name);                  /* "/etc/passwd", "/Hakurei/etc/timezone" ...; NULL if NAME is not kept */

/* The volume keeps TouhouOS's own shells as /bin/NAME, the spelling of the systems before its programs moved to /ScarletDevilMansion
 * (etc_commit and etc_save write them so, for a build an update is rolled back to): reads a kept passwd's /bin/NAME and /sbin/NAME as
 * /ScarletDevilMansion/bin/NAME (sbin/NAME) when /bin/NAME does not exist and TouhouOS's program does; any other shell stays as
 * written (/bin/bash, /bin/sh). *DATA (malloc'd) is replaced by the new text when something changed. Returns how many shells were
 * rewritten (0 for any other file, or a passwd that is up to date), -1 with errno when it cannot be done (EFBIG: past ETC_MAX_BYTES). */
int etc_migrate(const char *name, char **data, size_t *len);

/* Checks the text of a kept file. 0 if it is well-formed; -1 and a reason ("line 3: the uid is not a number") otherwise. */
int etc_validate(const char *name, const char *data, size_t len, char *why, size_t whylen);

/* 1 when /HumanVillage is a mounted volume (and so can keep files), 0 when the homes are in RAM. *ro is set for a
 * read-only mount (a volume that was not cleanly unmounted). */
int etc_volume_present(int *ro);

/* Writes PATH atomically: PATH.new is made anew (whatever was there is removed first, then O_CREAT | O_EXCL | O_NOFOLLOW: a link
 * there is never followed, a directory there refuses the write), written with mode MODE from the start, closed, then renamed over
 * PATH. With `durable` the file systems are synced before and after the rename. 0 or -1 with errno. */
int etc_write_atomic(const char *path, const void *data, size_t len, unsigned mode, int durable);

/* Replaces the live file of NAME (etc_live_path) with DATA (checked first) and keeps a copy on the volume.
 *   0  done (kept on the volume, or there is no volume: then the live file is all there is, as it always was)
 *   1  the live file changed, but the volume could not keep it: the change lasts until the next restart; etc_note() says why
 *  -1  nothing changed: errno, and etc_note() says why (EINVAL: the text is not well-formed) */
int etc_commit(const char *name, const void *data, size_t len);

/* Copies the current live file of NAME to the volume (after a hand edit). Same results as etc_commit. */
int etc_save(const char *name);

/* Accounts in RAM only (docs/UNIFIED_ROOT.md, phases 1B and 4). The copies etc_commit and etc_save keep on the volume hold root and the
 * people only: users that are root (uid 0) or have a uid from ETC_KEPT_ID_MIN to ETC_KEPT_ID_MAX, groups that are root's, in that range
 * or TouhouOS's seat group shrine, and the shadow lines of the users kept. Every other account lives in RAM only, wherever it came from:
 * the system accounts `linuxroot` merges from a distribution (daemon, bin, ..., nobody; its manifest lists them as "user NAME UID" and
 * "group NAME GID" for `linuxroot -d`), and the ones a package's maintainer script adds with useradd. The live files keep them all;
 * etc_commit_ram writes the live file only. (Until 2026-12-01 the volume left out the manifest's accounts by name: the lead's rule.) With the
 * root on disk the live files are the OUTSIDEWORLD volume's (/etc is a bind mount of its etc/), so "in RAM only" then means "on that volume". */
#define ETC_LINUXROOT_MANIFEST "/var/lib/touhouos/linuxroot.manifest"
#define ETC_KEPT_ID_MIN 1000
#define ETC_KEPT_ID_MAX 59999

/* passwd, group, shadow with two owners (docs/UNIFIED_ROOT.md, phase 4): the lines of root and the people from PEOPLE (the initrd's text, or the copy kept
 * on HUMANVILLAGE), the lines of every other account from SYSTEM (the live file: on the OUTSIDEWORLD volume it keeps the accounts of the distribution and of its
 * packages from one start to the next); a name PEOPLE has is never taken from SYSTEM. For shadow, PWTEXT (the passwd text the result will sit beside, written
 * first) says whose a line is; a shadow line of PEOPLE without a passwd line stays. A malloc'd, NUL-terminated text (*olen bytes), or NULL (no memory). */
char *etc_merge_accounts(const char *name, const char *people, size_t plen, const char *system, size_t slen, const char *pwtext, size_t *olen);

/* What etc_commit and etc_save keep on the volume for NAME when the live text is DATA: the accounts in RAM only left out (passwd, group,
 * shadow; shadow by the live /etc/passwd) and TouhouOS's shells in the old spelling (passwd: etc_migrate). A malloc'd, NUL-terminated
 * copy of *olen bytes (the text itself for the other files), or NULL with errno. etckeep compares the kept copy with this. */
char *etc_volume_text(const char *name, const void *data, size_t len, size_t *olen);

/* Passwords set outside TouhouOS's passwd (init's watch of /etc/shadow, docs/ACCOUNTS.md "Kept across restarts"): the names of the lines of the shadow text NOW
 * whose password field differs from the line of the same name in BEFORE (a name BEFORE does not have is not counted; with ONLY, a space-separated list, just
 * those names are looked at), separated by spaces in WHO. Returns how many. */
int etc_shadow_changes(const char *now, size_t nlen, const char *before, size_t blen, const char *only, char *who, size_t whocap);

/* Like etc_commit, but the live file only: the text is checked and written atomically; the volume is never touched.
 * 0, or -1 with errno (EINVAL: not well-formed) and etc_note() saying why. */
int etc_commit_ram(const char *name, const void *data, size_t len);

/* Removes the volume's copy of NAME: the initrd default comes back at the next boot. 0, or -1 with errno. */
int etc_forget(const char *name);

/* The reason given by the last etc_commit/etc_save that did not return 0 ("the HUMANVILLAGE volume is read-only"). */
const char *etc_note(void);

/* Boot (init, as root): overlays the live files with the volume's copies. Every copy is checked; a damaged one is skipped (the
 * initrd default stays) with one line through `log`, and a passwd kept before the move of the programs goes through etc_migrate
 * (one line too). Files whose live copy changed since `snap` was taken are left alone (a late USB stick must not undo a change
 * made in the meantime); pass NULL to restore everything. Returns how many files were restored, -1 when there is no volume. */
typedef struct EtcSnapshot { long mtime[8]; long size[8]; } EtcSnapshot;
void etc_snapshot(EtcSnapshot *snap);
int  etc_restore(const EtcSnapshot *snap, void (*log)(const char *line));

/* After /etc/passwd changed: tells the volume on /HumanVillage which resident owns which home (FATIOC_USERS_RELOAD).
 * Root only; quietly does nothing without a volume. Returns the number of residents, or -1. */
int etc_reload_homes(void);

#endif
