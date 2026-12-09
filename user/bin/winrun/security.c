/* advapi32's security identifiers and the owner of a file (windows-proc, 2026-12-08). Git for Windows checks that a repository belongs to the user who runs
 * it (safe.directory) before every command inside one: GetNamedSecurityInfoW for the owner of the directory, the process token's user (OpenProcessToken,
 * GetTokenInformation with TokenUser), EqualSid, IsValidSid, IsWellKnownSid and CheckTokenMembership for the Administrators case, and to say why it refuses
 * ConvertSidToStringSidA and LookupAccountSidA. Written from Microsoft Learn's reference pages for those functions and the SID layout ("SID structure":
 * revision 1, the count of subauthorities, a 48-bit big-endian identifier authority, 32-bit subauthorities). No other implementation was looked at.
 *
 * The native owner becomes a SID: S-1-5-21-1-2-3-(1000 + uid), so the user who runs winrun owns what that user's native processes made, as on Windows; uid
 * 0 is S-1-5-21-1-2-3-1000 like any other. Nothing here writes security information. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>
#include "winrun.h"

typedef int BOOL;
typedef uint32_t DWORD;
typedef uint16_t WCHAR;
typedef void *HANDLE;
#define LAST_ERROR (*win32_last_error())
#define TRUE 1
#define FALSE 0
#define ERROR_INSUFFICIENT_BUFFER 122
#define ERROR_INVALID_PARAMETER 87
#define ERROR_NOT_ENOUGH_MEMORY 8
#define ERROR_NONE_MAPPED 1332

/* a SID of up to 8 subauthorities */
typedef struct { uint8_t rev, count, auth[6]; uint32_t sub[8]; } Sid;
static DWORD sid_len(const Sid *s) { return 8 + 4 * (DWORD)s->count; }
static void sid_make(Sid *s, uint64_t auth, int count, const uint32_t *sub) {
    memset(s, 0, sizeof *s);
    s->rev = 1;
    s->count = (uint8_t)count;
    for (int i = 0; i < 6; i++) s->auth[i] = (uint8_t)(auth >> (8 * (5 - i)));
    for (int i = 0; i < count; i++) s->sub[i] = sub[i];
}
static void user_sid(Sid *s, unsigned uid) { uint32_t sub[5] = { 21, 1, 2, 3, 1000 + uid }; sid_make(s, 5, 5, sub); }
static int sid_valid(const void *p) { const Sid *s = p; return s && s->rev == 1 && s->count <= 15; }

static WINAPI BOOL IsValidSid(void *sid) { return sid_valid(sid); }
static WINAPI DWORD GetLengthSid(void *sid) { return sid_valid(sid) ? sid_len(sid) : 0; }
static WINAPI BOOL EqualSid(void *a, void *b) {
    if (!sid_valid(a) || !sid_valid(b)) { LAST_ERROR = ERROR_INVALID_PARAMETER; return FALSE; }
    LAST_ERROR = 0;
    return sid_len(a) == sid_len(b) && !memcmp(a, b, sid_len(a));
}
static WINAPI BOOL CopySid(DWORD len, void *dst, void *src) {
    if (!sid_valid(src)) { LAST_ERROR = ERROR_INVALID_PARAMETER; return FALSE; }
    if (len < sid_len(src) || !dst) { LAST_ERROR = ERROR_INSUFFICIENT_BUFFER; return FALSE; }
    memcpy(dst, src, sid_len(src));
    return TRUE;
}
static WINAPI BOOL AllocateAndInitializeSid(const uint8_t *auth, uint8_t count, DWORD s0, DWORD s1, DWORD s2, DWORD s3, DWORD s4, DWORD s5, DWORD s6,
                                            DWORD s7, void **out) {
    if (!auth || !out || count > 8) { LAST_ERROR = ERROR_INVALID_PARAMETER; return FALSE; }
    Sid *s = calloc(1, sizeof *s);
    if (!s) { LAST_ERROR = ERROR_NOT_ENOUGH_MEMORY; return FALSE; }
    uint32_t sub[8] = { s0, s1, s2, s3, s4, s5, s6, s7 };
    uint64_t a = 0;
    for (int i = 0; i < 6; i++) a = a << 8 | auth[i];
    sid_make(s, a, count, sub);
    *out = s;
    return TRUE;
}
static WINAPI void *FreeSid(void *sid) { free(sid); return NULL; }

/* IsWellKnownSid: the types a program asks about (WELL_KNOWN_SID_TYPE): WinWorldSid S-1-1-0, WinLocalSystemSid S-1-5-18, WinBuiltinAdministratorsSid
 * S-1-5-32-544, WinBuiltinUsersSid S-1-5-32-545 */
static WINAPI BOOL IsWellKnownSid(void *sid, int type) {
    Sid k;
    uint32_t sub[2];
    switch (type) {
    case 1: sub[0] = 0; sid_make(&k, 1, 1, sub); break;
    case 22: sub[0] = 18; sid_make(&k, 5, 1, sub); break;
    case 26: sub[0] = 32; sub[1] = 544; sid_make(&k, 5, 2, sub); break;
    case 27: sub[0] = 32; sub[1] = 545; sid_make(&k, 5, 2, sub); break;
    default: return FALSE;
    }
    return sid_valid(sid) && sid_len(sid) == sid_len(&k) && !memcmp(sid, &k, sid_len(&k));
}
/* the process's user is a member of its own SID, of Everyone and of Users; not of Administrators (no elevation here) */
static WINAPI BOOL CheckTokenMembership(HANDLE token, void *sid, BOOL *member) {
    if (!member || !sid_valid(sid)) { LAST_ERROR = ERROR_INVALID_PARAMETER; return FALSE; }
    Sid me;
    user_sid(&me, (unsigned)geteuid());
    *member = (sid_len(sid) == sid_len(&me) && !memcmp(sid, &me, sid_len(&me))) || IsWellKnownSid(sid, 1) || IsWellKnownSid(sid, 27);
    return TRUE;
}

/* GetTokenInformation of any token (OpenProcessToken gives a dummy handle): TokenUser (1), TokenGroups (2, none), TokenElevationType (18, the default),
 * TokenElevation (20, not elevated). The SID follows the structure in the caller's buffer. */
static WINAPI BOOL GetTokenInformation(HANDLE token, int cls, void *info, DWORD len, DWORD *ret) {
    uint8_t buf[64];
    DWORD need;
    memset(buf, 0, sizeof buf);
    switch (cls) {
    case 1: {                                   /* TOKEN_USER: SID_AND_ATTRIBUTES { PSID Sid; DWORD Attributes; } (16 bytes on x64), the SID after it */
        Sid me;
        user_sid(&me, (unsigned)geteuid());
        need = 16 + sid_len(&me);
        memcpy(buf + 16, &me, sid_len(&me));
        break;
    }
    case 2: need = 8; break;                    /* TOKEN_GROUPS: GroupCount 0 */
    case 18: need = 4; buf[0] = 1; break;       /* TokenElevationTypeDefault */
    case 20: need = 4; break;                   /* TOKEN_ELEVATION: not elevated */
    default: LAST_ERROR = ERROR_INVALID_PARAMETER; return FALSE;
    }
    if (ret) *ret = need;
    if (!info || len < need) { LAST_ERROR = ERROR_INSUFFICIENT_BUFFER; return FALSE; }
    memcpy(info, buf, need);
    if (cls == 1) *(void **)info = (uint8_t *)info + 16;
    return TRUE;
}

/* GetNamedSecurityInfoW of a file or directory (SE_FILE_OBJECT, 1): the owner and the group as SIDs of the native owner, no DACL (which Windows reads as
 * no restriction), in one LocalAlloc'd self-relative descriptor (LocalFree is free) that the SID pointers point into. A DWORD error comes back. */
static WINAPI DWORD GetNamedSecurityInfoW(const WCHAR *name, int type, DWORD what, void **owner, void **group, void **dacl, void **sacl, void **desc) {
    if (!name || type != 1) return ERROR_INVALID_PARAMETER;
    char u[1024], native[1024];
    size_t i = 0;
    for (; name[i] && i < sizeof u - 4; i++) {
        uint32_t c = name[i];
        if (c < 0x80) u[i] = (char)c;
        else return 2;                          /* (only ASCII names here: Git's repositories in the tests) */
    }
    u[i] = 0;
    int dev = 0;
    DWORD e = win_to_native(u, native, sizeof native, &dev);
    if (e) return e;
    struct stat st;
    if (dev || stat(native, &st) < 0) return 2;     /* ERROR_FILE_NOT_FOUND */
    uint8_t *d = calloc(1, 20 + 2 * sizeof(Sid));
    if (!d) return ERROR_NOT_ENOUGH_MEMORY;
    Sid *o = (Sid *)(d + 20), *g = o + 1;
    user_sid(o, (unsigned)st.st_uid);
    user_sid(g, (unsigned)st.st_gid);
    d[0] = 1;                                   /* SECURITY_DESCRIPTOR_RELATIVE: Revision 1, Control SE_SELF_RELATIVE (0x8000), the owner and group offsets */
    *(uint16_t *)(d + 2) = 0x8000;
    *(uint32_t *)(d + 4) = 20;
    *(uint32_t *)(d + 8) = 20 + (uint32_t)sizeof(Sid);
    if (owner) *owner = (what & 1) ? o : NULL;  /* OWNER_SECURITY_INFORMATION */
    if (group) *group = (what & 2) ? g : NULL;  /* GROUP_SECURITY_INFORMATION */
    if (dacl) *dacl = NULL;
    if (sacl) *sacl = NULL;
    if (desc) *desc = d;
    else free(d);
    return 0;
}

/* ConvertSidToStringSidA: "S-1-5-21-..." in LocalAlloc'd memory */
static WINAPI BOOL ConvertSidToStringSidA(void *sid, char **out) {
    if (!sid_valid(sid) || !out) { LAST_ERROR = ERROR_INVALID_PARAMETER; return FALSE; }
    const Sid *s = sid;
    uint64_t a = 0;
    for (int i = 0; i < 6; i++) a = a << 8 | s->auth[i];
    char *t = malloc(16 + 11 * 15 + 21), *p = t;
    if (!t) { LAST_ERROR = ERROR_NOT_ENOUGH_MEMORY; return FALSE; }
    p += sprintf(p, "S-%u-%llu", s->rev, (unsigned long long)a);
    for (int i = 0; i < s->count; i++) p += sprintf(p, "-%u", (unsigned)s->sub[i]);
    *out = t;
    return TRUE;
}
/* LookupAccountSidA: the process's own user by its name (USERNAME), the domain the host's name; another SID is ERROR_NONE_MAPPED */
static WINAPI BOOL LookupAccountSidA(const char *system, void *sid, char *name, DWORD *nlen, char *domain, DWORD *dlen, int *use) {
    Sid me;
    user_sid(&me, (unsigned)geteuid());
    if (!sid_valid(sid) || !nlen || !dlen) { LAST_ERROR = ERROR_INVALID_PARAMETER; return FALSE; }
    if (sid_len(sid) != sid_len(&me) || memcmp(sid, &me, sid_len(&me))) { LAST_ERROR = ERROR_NONE_MAPPED; return FALSE; }
    const char *n = getenv("USERNAME");
    if (!n) n = "reimu";
    char host[256] = "GENSOKYO";
    const char *c = getenv("COMPUTERNAME");
    if (c) snprintf(host, sizeof host, "%s", c);
    DWORD nn = (DWORD)strlen(n) + 1, dn = (DWORD)strlen(host) + 1;
    if (!name || *nlen < nn || !domain || *dlen < dn) { *nlen = nn; *dlen = dn; LAST_ERROR = ERROR_INSUFFICIENT_BUFFER; return FALSE; }
    memcpy(name, n, nn);
    memcpy(domain, host, dn);
    *nlen = nn - 1;
    *dlen = dn - 1;
    if (use) *use = 1;                          /* SidTypeUser */
    return TRUE;
}

#define K(f) { #f, (void *)f }
const Win32Export security_advapi32[] = {
    K(IsValidSid), K(GetLengthSid), K(EqualSid), K(CopySid), K(AllocateAndInitializeSid), K(FreeSid), K(IsWellKnownSid), K(CheckTokenMembership),
    K(GetTokenInformation), K(GetNamedSecurityInfoW), K(ConvertSidToStringSidA), K(LookupAccountSidA),
    { NULL, NULL },
};
