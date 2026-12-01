/* What a Microsoft C runtime asks of kernel32 when it starts and ends, and what the LLVM tools ask of advapi32 (docs/WINDOWS.md, "Programs built by someone
 * else", 2026-12-01): fiber local storage, code pages, the user's locale and the string functions that depend on it, the processor features, interlocked
 * lists, encoded pointers, the version, error messages, the environment, and a few process queries. Written from the reference pages of each function on
 * Microsoft Learn (parameters, return values, the last-error codes, the constants of the "Locale information constants" and "Code page identifiers" pages);
 * the en-US values are what Windows 11 returns on this machine (tests/win/crtsrc/locale.c prints them there and here). No other implementation was looked at.
 *
 * The one locale is en-US (LCID 0x409); the ANSI and OEM code pages are UTF-8 (65001), as winrun's A calls and its console are. Case mapping and character
 * types are exact for ASCII and Latin-1 and approximate above (letters of the Greek, Cyrillic and Latin Extended-A blocks change case; other characters are
 * classified as "defined" only). Comparisons are ordinal, with case folded when asked: Windows' linguistic order (punctuation weights, accents) is not. */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <pthread.h>
#include <unistd.h>
#include <gensokyo.h>
#include "winrun.h"

typedef int BOOL;
typedef uint32_t DWORD;
typedef uint16_t WCHAR;
typedef void *HANDLE;
#define TRUE 1
#define FALSE 0
#define LAST_ERROR (*win32_last_error())

#define ERROR_INVALID_PARAMETER     87
#define ERROR_INSUFFICIENT_BUFFER   122
#define ERROR_NOT_ENOUGH_MEMORY     8
#define ERROR_INVALID_HANDLE        6
#define ERROR_FILE_NOT_FOUND        2
#define ERROR_NO_MORE_ITEMS         259
#define ERROR_NOT_ALL_ASSIGNED      1300
#define ERROR_INVALID_FLAGS         1004
#define ERROR_ENVVAR_NOT_FOUND      203
#define ERROR_MR_MID_NOT_FOUND      317
#define ERROR_ACCESS_DENIED         5

static size_t wlen(const WCHAR *s) { size_t n = 0; while (s[n]) n++; return n; }
/* a UTF-16 string as UTF-8 (malloc'd), or NULL */
static char *utf8(const WCHAR *w, long n) {
    if (n < 0) n = (long)wlen(w);
    char *o = malloc((size_t)n * 3 + 1), *p = o;
    if (!o) return NULL;
    for (long i = 0; i < n; i++) {
        uint32_t c = w[i];
        if (c >= 0xD800 && c < 0xDC00 && i + 1 < n && w[i + 1] >= 0xDC00 && w[i + 1] < 0xE000) { c = 0x10000 + ((c - 0xD800) << 10) + (w[i + 1] - 0xDC00); i++; }
        if (c < 0x80) *p++ = (char)c;
        else if (c < 0x800) { *p++ = (char)(0xC0 | c >> 6); *p++ = (char)(0x80 | (c & 0x3F)); }
        else if (c < 0x10000) { *p++ = (char)(0xE0 | c >> 12); *p++ = (char)(0x80 | (c >> 6 & 0x3F)); *p++ = (char)(0x80 | (c & 0x3F)); }
        else { *p++ = (char)(0xF0 | c >> 18); *p++ = (char)(0x80 | (c >> 12 & 0x3F)); *p++ = (char)(0x80 | (c >> 6 & 0x3F)); *p++ = (char)(0x80 | (c & 0x3F)); }
    }
    *p = 0;
    return o;
}
/* UTF-8 as UTF-16 into out (n units with the NUL); the units written without the NUL */
static size_t utf16(const char *s, WCHAR *out, size_t n) {
    const unsigned char *u = (const unsigned char *)s;
    size_t o = 0;
    while (*u && o + 1 < n) {
        uint32_t c = *u, need = c < 0x80 ? 0 : (c & 0xE0) == 0xC0 ? 1 : (c & 0xF0) == 0xE0 ? 2 : (c & 0xF8) == 0xF0 ? 3 : 9;
        if (need == 9) { out[o++] = 0xFFFD; u++; continue; }
        c &= need ? 0x3F >> need : 0x7F;
        uint32_t k = 1;
        for (; k <= need && (u[k] & 0xC0) == 0x80; k++) c = c << 6 | (u[k] & 0x3F);
        if (k <= need) { out[o++] = 0xFFFD; u++; continue; }
        u += need + 1;
        if (c >= 0x10000) { if (o + 2 >= n) break; c -= 0x10000; out[o++] = (WCHAR)(0xD800 | c >> 10); out[o++] = (WCHAR)(0xDC00 | (c & 0x3FF)); }
        else out[o++] = (WCHAR)c;
    }
    if (n) out[o] = 0;
    return o;
}
/* copies a UTF-16 string into a caller's buffer of n units: Windows' usual rule (n 0: the size needed with the NUL; too small: 0 and
 * ERROR_INSUFFICIENT_BUFFER; else the units written with the NUL) */
static int put_w(const WCHAR *s, WCHAR *buf, int n) {
    int need = (int)wlen(s) + 1;
    if (!n) return need;
    if (!buf || n < need) { LAST_ERROR = ERROR_INSUFFICIENT_BUFFER; return 0; }
    memcpy(buf, s, (size_t)need * 2);
    return need;
}
static int put_a(const char *s, char *buf, int n) {
    int need = (int)strlen(s) + 1;
    if (!n) return need;
    if (!buf || n < need) { LAST_ERROR = ERROR_INSUFFICIENT_BUFFER; return 0; }
    memcpy(buf, s, (size_t)need);
    return need;
}

/* ---------------------------------------------------------------- fiber local storage */

/* No fibers here: FLS is per thread, like TLS, but with a callback that runs on a value when its thread ends or its slot is freed (the C runtime frees its
 * per-thread data that way). 128 slots, the values in the calling thread's own table. */
#define FLS_SLOTS 128
#define FLS_OUT_OF_INDEXES 0xFFFFFFFFu
typedef void (WINAPI *FlsCallback)(void *);
static struct { int used; FlsCallback cb; } g_fls[FLS_SLOTS];
static pthread_mutex_t g_fls_lock = PTHREAD_MUTEX_INITIALIZER;
typedef struct FlsTable { struct FlsTable *next; void *v[FLS_SLOTS]; } FlsTable;
static FlsTable *g_fls_tables;                  /* every thread's table (FlsFree clears a slot everywhere) */
static pthread_key_t g_fls_key;
static pthread_once_t g_fls_once = PTHREAD_ONCE_INIT;
static void fls_key(void) { pthread_key_create(&g_fls_key, NULL); }
static FlsTable *fls_mine(int create) {
    pthread_once(&g_fls_once, fls_key);
    FlsTable *t = pthread_getspecific(g_fls_key);
    if (!t && create) {
        t = calloc(1, sizeof *t);
        if (!t) return NULL;
        pthread_mutex_lock(&g_fls_lock);
        t->next = g_fls_tables;
        g_fls_tables = t;
        pthread_mutex_unlock(&g_fls_lock);
        pthread_setspecific(g_fls_key, t);
    }
    return t;
}
static WINAPI DWORD FlsAlloc(FlsCallback cb) {
    pthread_mutex_lock(&g_fls_lock);
    for (DWORD i = 0; i < FLS_SLOTS; i++)
        if (!g_fls[i].used) {
            g_fls[i].used = 1;
            g_fls[i].cb = cb;
            for (FlsTable *t = g_fls_tables; t; t = t->next) t->v[i] = NULL;
            pthread_mutex_unlock(&g_fls_lock);
            return i;
        }
    pthread_mutex_unlock(&g_fls_lock);
    LAST_ERROR = ERROR_NO_MORE_ITEMS;
    return FLS_OUT_OF_INDEXES;
}
/* Get and Set check the index's range only: Windows 11 lets FlsSetValue store into a slot that was freed (tests/win/crtsrc/console.c) */
static WINAPI void *FlsGetValue(DWORD i) {
    if (i >= FLS_SLOTS) { LAST_ERROR = ERROR_INVALID_PARAMETER; return NULL; }
    FlsTable *t = fls_mine(0);
    LAST_ERROR = 0;
    return t ? t->v[i] : NULL;
}
static WINAPI BOOL FlsSetValue(DWORD i, void *v) {
    if (i >= FLS_SLOTS) { LAST_ERROR = ERROR_INVALID_PARAMETER; return FALSE; }
    FlsTable *t = fls_mine(1);
    if (!t) { LAST_ERROR = ERROR_NOT_ENOUGH_MEMORY; return FALSE; }
    t->v[i] = v;
    return TRUE;
}
/* FlsFree: the callback runs for the calling thread's value (the other threads' values are dropped: their callbacks would have to run on those threads) */
static WINAPI BOOL FlsFree(DWORD i) {
    if (i >= FLS_SLOTS || !g_fls[i].used) { LAST_ERROR = ERROR_INVALID_PARAMETER; return FALSE; }
    FlsTable *me = fls_mine(0);
    void *v = me ? me->v[i] : NULL;
    FlsCallback cb = g_fls[i].cb;
    pthread_mutex_lock(&g_fls_lock);
    g_fls[i].used = 0;
    for (FlsTable *t = g_fls_tables; t; t = t->next) t->v[i] = NULL;
    pthread_mutex_unlock(&g_fls_lock);
    if (cb && v) cb(v);
    return TRUE;
}
void winrun_fls_thread_exit(void) {
    FlsTable *t = fls_mine(0);
    if (!t) return;
    for (int i = 0; i < FLS_SLOTS; i++) {
        void *v = t->v[i];
        t->v[i] = NULL;
        if (v && g_fls[i].used && g_fls[i].cb) g_fls[i].cb(v);
    }
}

/* ---------------------------------------------------------------- code pages */

#define CP_UTF8 65001
static WINAPI DWORD GetACP(void) { return CP_UTF8; }
static WINAPI DWORD GetOEMCP(void) { return CP_UTF8; }
static int cp_known(DWORD cp) { return cp == 0 || cp == 1 || cp == 2 || cp == 3 || cp == CP_UTF8 || cp == 1252 || cp == 437 || cp == 20127 || cp == 28591; }
static WINAPI BOOL IsValidCodePage(DWORD cp) { return cp && cp != 1 && cp != 2 && cp != 3 && cp_known(cp); }
/* CPINFO: MaxCharSize, DefaultChar[2], LeadByte[12] (20 bytes) */
static WINAPI BOOL GetCPInfo(DWORD cp, uint8_t *info) {
    if (!info || !cp_known(cp)) { LAST_ERROR = ERROR_INVALID_PARAMETER; return FALSE; }
    memset(info, 0, 20);
    int utf = cp <= 3 || cp == CP_UTF8;
    *(DWORD *)info = utf ? 4 : 1;
    info[4] = '?';
    return TRUE;
}
/* CPINFOEXW: the CPINFO fields, then UnicodeDefaultChar, CodePage and the name (MAX_PATH WCHARs) */
static WINAPI BOOL GetCPInfoExW(DWORD cp, DWORD flags, uint8_t *info) {
    if (!GetCPInfo(cp, info)) return FALSE;
    *(WCHAR *)(info + 20) = '?';
    DWORD real = cp <= 3 ? CP_UTF8 : cp;
    *(DWORD *)(info + 24) = real;
    char name[64];
    snprintf(name, sizeof name, real == CP_UTF8 ? "65001 (UTF-8)" : real == 1252 ? "1252  (ANSI - Latin I)" : "%u", (unsigned)real);
    utf16(name, (WCHAR *)(info + 28), 260);
    return TRUE;
}

/* ---------------------------------------------------------------- character types and case */

#define C1_UPPER 0x1
#define C1_LOWER 0x2
#define C1_DIGIT 0x4
#define C1_SPACE 0x8
#define C1_PUNCT 0x10
#define C1_CNTRL 0x20
#define C1_BLANK 0x40
#define C1_XDIGIT 0x80
#define C1_ALPHA 0x100
#define C1_DEFINED 0x200

static int is_upper(uint32_t c) {
    return (c >= 'A' && c <= 'Z') || (c >= 0xC0 && c <= 0xDE && c != 0xD7) || (c >= 0x100 && c < 0x178 && !(c & 1) && c != 0x138) ||
           (c >= 0x391 && c <= 0x3AB && c != 0x3A2) || (c >= 0x400 && c <= 0x42F);
}
static int is_lower(uint32_t c) {
    return (c >= 'a' && c <= 'z') || c == 0xB5 || (c >= 0xDF && c <= 0xFF && c != 0xF7) || (c >= 0x100 && c < 0x178 && (c & 1)) ||
           (c >= 0x3B1 && c <= 0x3CB) || (c >= 0x430 && c <= 0x45F);
}
static uint32_t to_upper(uint32_t c) {
    if (c >= 'a' && c <= 'z') return c - 32;
    if (c >= 0xE0 && c <= 0xFE && c != 0xF7) return c - 32;
    if (c == 0xFF) return 0x178;
    if (c >= 0x100 && c < 0x178 && (c & 1) && c != 0x131) return c - 1;
    if (c >= 0x3B1 && c <= 0x3CB && c != 0x3C2) return c - 32;
    if (c >= 0x430 && c <= 0x44F) return c - 32;
    if (c >= 0x450 && c <= 0x45F) return c - 80;
    return c;
}
static uint32_t to_lower(uint32_t c) {
    if (c >= 'A' && c <= 'Z') return c + 32;
    if (c >= 0xC0 && c <= 0xDE && c != 0xD7) return c + 32;
    if (c == 0x178) return 0xFF;
    if (c >= 0x100 && c < 0x178 && !(c & 1) && c != 0x130) return c + 1;
    if (c >= 0x391 && c <= 0x3AB && c != 0x3A2) return c + 32;
    if (c >= 0x410 && c <= 0x42F) return c + 32;
    if (c >= 0x400 && c <= 0x40F) return c + 80;
    return c;
}
static uint16_t ctype1(uint32_t c) {
    uint16_t t = C1_DEFINED;
    if (c < 0x20 || (c >= 0x7F && c < 0xA0)) {
        t |= C1_CNTRL;
        if ((c >= 9 && c <= 13) || (c >= 0x1C && c <= 0x1F)) t |= C1_SPACE;
        if (c == 9) t |= C1_BLANK;
        if (c == 0x85) t |= C1_SPACE;
        return t;
    }
    if (c == ' ' || c == 0xA0 || c == 0x3000 || (c >= 0x2000 && c <= 0x200A)) return t | C1_SPACE | C1_BLANK;
    if (c >= '0' && c <= '9') return t | C1_DIGIT | C1_XDIGIT;
    if (c == 0xB2 || c == 0xB3 || c == 0xB9) return t | C1_DIGIT | C1_PUNCT;
    if ((c >= 'A' && c <= 'F') || (c >= 'a' && c <= 'f')) t |= C1_XDIGIT;
    if (is_upper(c)) return t | C1_UPPER | C1_ALPHA;
    if (is_lower(c)) return t | C1_LOWER | C1_ALPHA;
    if (c == 0xAA || c == 0xBA || (c >= 0x370 && c < 0x530) || (c >= 0x100 && c < 0x250) || (c >= 0x4E00 && c < 0xA000) || (c >= 0x3040 && c < 0x3100) ||
        (c >= 0xAC00 && c < 0xD7A4)) return t | C1_ALPHA;
    if (c < 0x100 || (c >= 0x2010 && c < 0x2070) || (c >= 0x3000 && c < 0x3040)) return t | C1_PUNCT;
    if (c >= 0xD800 && c < 0xE000) return 0;
    return t;
}
/* CT_CTYPE2: the bidirectional class; CT_CTYPE3: the text-processing bits (from the C1 class) */
static uint16_t ctype2(uint32_t c) {
    uint16_t t1 = ctype1(c);
    if (t1 & C1_ALPHA) return 1;                                    /* C2_LEFTTORIGHT */
    if (c >= '0' && c <= '9') return 3;                             /* C2_EUROPENUMBER */
    if (c == '+' || c == '-') return 4;                             /* C2_EUROPESEPARATOR */
    if (c == '#' || c == '$' || c == '%' || c == 0xA2 || c == 0xA3 || c == 0xA5 || c == 0xB0) return 5;    /* C2_EUROPETERMINATOR */
    if (c == ',' || c == '.' || c == ':' || c == '/' || c == 0xA0) return 7;                             /* C2_COMMONSEPARATOR */
    if (c == '\n' || c == '\r' || c == 0x1C || c == 0x1D || c == 0x1E || c == 0x85) return 8;          /* C2_BLOCKSEPARATOR */
    if (c == '\t' || c == 0x0B || c == 0x1F) return 9;              /* C2_SEGMENTSEPARATOR */
    if (c == ' ' || c == '\f') return 10;                           /* C2_WHITESPACE */
    if (t1 & C1_PUNCT) return 11;                                   /* C2_OTHERNEUTRAL */
    return 0;                                                       /* C2_NOTAPPLICABLE */
}
static uint16_t ctype3(uint32_t c) {
    uint16_t t1 = ctype1(c), t = 0;
    if (t1 & C1_ALPHA) t |= 0x8000;                                 /* C3_ALPHA */
    if (t1 & (C1_PUNCT | C1_DIGIT | C1_SPACE)) t |= 0x8 | 0x40;     /* C3_SYMBOL (approximate) | C3_HALFWIDTH */
    else if (c < 0x100) t |= 0x40;
    if (c >= 0x300 && c < 0x370) t |= 0x1;                          /* C3_NONSPACING */
    if (!(t1 & C1_DEFINED)) return 0;
    return t;
}
#define CT_CTYPE1 1
#define CT_CTYPE2 2
#define CT_CTYPE3 4
static WINAPI BOOL GetStringTypeW(DWORD type, const WCHAR *s, int n, uint16_t *out) {
    if (!s || !out || (type != CT_CTYPE1 && type != CT_CTYPE2 && type != CT_CTYPE3)) { LAST_ERROR = ERROR_INVALID_PARAMETER; return FALSE; }
    if (n < 0) n = (int)wlen(s) + 1;
    for (int i = 0; i < n; i++) out[i] = type == CT_CTYPE1 ? ctype1(s[i]) : type == CT_CTYPE2 ? ctype2(s[i]) : ctype3(s[i]);
    return TRUE;
}
static WINAPI BOOL GetStringTypeExW(DWORD lcid, DWORD type, const WCHAR *s, int n, uint16_t *out) { return GetStringTypeW(type, s, n, out); }
/* GetStringTypeA (the old C runtimes' entry: the locale first): the bytes are Latin-1 here, one type per byte */
static WINAPI BOOL GetStringTypeA(DWORD lcid, DWORD type, const char *s, int n, uint16_t *out) {
    if (!s || !out) { LAST_ERROR = ERROR_INVALID_PARAMETER; return FALSE; }
    if (n < 0) n = (int)strlen(s) + 1;
    for (int i = 0; i < n; i++) {
        uint32_t c = (unsigned char)s[i];
        out[i] = type == CT_CTYPE1 ? ctype1(c) : type == CT_CTYPE2 ? ctype2(c) : ctype3(c);
    }
    return TRUE;
}
static WINAPI BOOL GetStringTypeExA(DWORD lcid, DWORD type, const char *s, int n, uint16_t *out) { return GetStringTypeA(lcid, type, s, n, out); }

/* ---------------------------------------------------------------- the locale: en-US */

#define LCID_EN_US 0x409
static const WCHAR EN_US[] = { 'e', 'n', '-', 'U', 'S', 0 };
/* the locale a name or an LCID names: 1 for en-US (and the defaults, the invariant locale, neutral "en"), 0 for an unknown one */
static int lcid_ok(DWORD lcid) {
    lcid &= 0xFFFF;
    return lcid == LCID_EN_US || lcid == 0x400 || lcid == 0x800 || lcid == 0x7F || lcid == 0 || lcid == 0xC00 || lcid == 0x1000 || lcid == 9;
}
static int name_ok(const WCHAR *n) {
    if (!n || !n[0]) return 1;                  /* LOCALE_NAME_USER_DEFAULT, LOCALE_NAME_INVARIANT */
    char *u = utf8(n, -1);
    int ok = u && (!strcasecmp(u, "en-US") || !strcasecmp(u, "en") || !strcmp(u, "!x-sys-default-locale") || !strcasecmp(u, "en_US"));
    free(u);
    return ok;
}
static WINAPI DWORD GetUserDefaultLCID(void) { return LCID_EN_US; }
static WINAPI DWORD GetSystemDefaultLCID(void) { return LCID_EN_US; }
static WINAPI DWORD GetThreadLocale(void) { return LCID_EN_US; }
static WINAPI BOOL SetThreadLocale(DWORD lcid) { return lcid_ok(lcid); }
static WINAPI uint16_t GetUserDefaultLangID(void) { return LCID_EN_US; }
static WINAPI uint16_t GetSystemDefaultLangID(void) { return LCID_EN_US; }
static WINAPI uint16_t GetUserDefaultUILanguage(void) { return LCID_EN_US; }
static WINAPI uint16_t GetSystemDefaultUILanguage(void) { return LCID_EN_US; }
static WINAPI int GetUserDefaultLocaleName(WCHAR *buf, int n) { return put_w(EN_US, buf, n); }
static WINAPI int GetSystemDefaultLocaleName(WCHAR *buf, int n) { return put_w(EN_US, buf, n); }
static WINAPI int LCIDToLocaleName(DWORD lcid, WCHAR *buf, int n, DWORD flags) {
    if (!lcid_ok(lcid)) { LAST_ERROR = ERROR_INVALID_PARAMETER; return 0; }
    static const WCHAR none[] = { 0 };
    return put_w((lcid & 0xFFFF) == 0x7F ? none : EN_US, buf, n);
}
static WINAPI DWORD LocaleNameToLCID(const WCHAR *name, DWORD flags) {
    if (!name_ok(name)) { LAST_ERROR = ERROR_INVALID_PARAMETER; return 0; }
    return name && !name[0] ? 0x7F : LCID_EN_US;
}
static WINAPI BOOL IsValidLocale(DWORD lcid, DWORD flags) { return (lcid & 0xFFFF) == LCID_EN_US || (lcid & 0xFFFF) == 0x7F; }
static WINAPI BOOL IsValidLocaleName(const WCHAR *name) { return name && name_ok(name); }
typedef BOOL (WINAPI *LocaleEnumW)(WCHAR *);
typedef BOOL (WINAPI *LocaleEnumEx)(WCHAR *, DWORD, intptr_t);
static WINAPI BOOL EnumSystemLocalesW(LocaleEnumW fn, DWORD flags) {
    WCHAR id[9];
    utf16("00000409", id, 9);
    if (fn) fn(id);
    return TRUE;
}
static WINAPI BOOL EnumSystemLocalesEx(LocaleEnumEx fn, DWORD flags, intptr_t param, void *reserved) {
    WCHAR id[6];
    memcpy(id, EN_US, sizeof id);
    if (fn) fn(id, 1, param);                   /* LOCALE_ALL: a specific locale is LOCALE_SPECIFICDATA (2)?: en-US is listed as the flags given */
    return TRUE;
}

/* GetLocaleInfo's values for en-US (the LCTYPE constants of winnls.h on Microsoft Learn, the values as Windows 11 gives them) */
static const struct { DWORD type; const char *value; } g_info[] = {
    { 0x01, "0409" }, { 0x02, "English (United States)" }, { 0x03, "ENU" }, { 0x04, "English" }, { 0x05, "1" }, { 0x06, "United States" },
    { 0x07, "USA" }, { 0x08, "United States" }, { 0x09, "0409" }, { 0x0A, "1" }, { 0x0B, "437" }, { 0x0C, "," }, { 0x0D, "1" }, { 0x0E, "." },
    { 0x0F, "," }, { 0x10, "3;0" }, { 0x11, "2" }, { 0x12, "1" }, { 0x13, "0123456789" }, { 0x14, "$" }, { 0x15, "USD" }, { 0x16, "." }, { 0x17, "," },
    { 0x18, "3;0" }, { 0x19, "2" }, { 0x1A, "2" }, { 0x1B, "0" }, { 0x1C, "0" }, { 0x1D, "/" }, { 0x1E, ":" }, { 0x1F, "M/d/yyyy" },
    { 0x20, "dddd, MMMM d, yyyy" }, { 0x21, "0" }, { 0x22, "0" }, { 0x23, "0" }, { 0x24, "1" }, { 0x25, "0" }, { 0x26, "0" }, { 0x27, "0" },
    { 0x28, "AM" }, { 0x29, "PM" },
    { 0x2A, "Monday" }, { 0x2B, "Tuesday" }, { 0x2C, "Wednesday" }, { 0x2D, "Thursday" }, { 0x2E, "Friday" }, { 0x2F, "Saturday" }, { 0x30, "Sunday" },
    { 0x31, "Mon" }, { 0x32, "Tue" }, { 0x33, "Wed" }, { 0x34, "Thu" }, { 0x35, "Fri" }, { 0x36, "Sat" }, { 0x37, "Sun" },
    { 0x38, "January" }, { 0x39, "February" }, { 0x3A, "March" }, { 0x3B, "April" }, { 0x3C, "May" }, { 0x3D, "June" }, { 0x3E, "July" },
    { 0x3F, "August" }, { 0x40, "September" }, { 0x41, "October" }, { 0x42, "November" }, { 0x43, "December" },
    { 0x44, "Jan" }, { 0x45, "Feb" }, { 0x46, "Mar" }, { 0x47, "Apr" }, { 0x48, "May" }, { 0x49, "Jun" }, { 0x4A, "Jul" }, { 0x4B, "Aug" },
    { 0x4C, "Sep" }, { 0x4D, "Oct" }, { 0x4E, "Nov" }, { 0x4F, "Dec" },
    { 0x50, "" }, { 0x51, "-" }, { 0x52, "3" }, { 0x53, "0" }, { 0x54, "1" }, { 0x55, "0" }, { 0x56, "1" }, { 0x57, "0" },
    { 0x59, "en" }, { 0x5A, "US" }, { 0x5C, "en-US" },
    { 0x60, "Mo" }, { 0x61, "Tu" }, { 0x62, "We" }, { 0x63, "Th" }, { 0x64, "Fr" }, { 0x65, "Sa" }, { 0x66, "Su" },
    { 0x67, "eng" }, { 0x68, "USA" }, { 0x69, "NaN" }, { 0x6A, "\xE2\x88\x9E" }, { 0x6B, "-\xE2\x88\x9E" }, { 0x6C, "Latn;" }, { 0x6D, "en" },
    { 0x72, "English (United States)" }, { 0x73, "English (United States)" }, { 0x74, "English" }, { 0x75, "1" }, { 0x76, "%" },
    { 0x77, "\xE2\x80\xB0" }, { 0x79, "h:mm tt" },
    { 0x1001, "English" }, { 0x1002, "United States" }, { 0x1003, "h:mm:ss tt" }, { 0x1004, "1252" }, { 0x1005, "0" }, { 0x1006, "MMMM yyyy" },
    { 0x1007, "US Dollar" }, { 0x1008, "US Dollar" }, { 0x1009, "1" }, { 0x100A, "1" }, { 0x100B, "0" }, { 0x100C, "6" }, { 0x100D, "0" },
    { 0x100E, "" }, { 0x1011, "10000" }, { 0x1012, "037" }, { 0x1014, "1" },
};
#define LOCALE_RETURN_NUMBER 0x20000000u
static const char *info_of(DWORD type) {
    type &= ~(0x80000000u | 0x40000000u | LOCALE_RETURN_NUMBER | 0x10000000u | 0x08000000u);
    for (size_t i = 0; i < sizeof g_info / sizeof g_info[0]; i++) if (g_info[i].type == type) return g_info[i].value;
    return NULL;
}
static int locale_info_w(DWORD type, WCHAR *buf, int n) {
    const char *v = info_of(type);
    if (!v) { LAST_ERROR = ERROR_INVALID_FLAGS; return 0; }
    if (type & LOCALE_RETURN_NUMBER) {                  /* the value as a DWORD in the buffer: 2 WCHARs */
        if (!n) return 2;
        if (!buf || n < 2) { LAST_ERROR = ERROR_INSUFFICIENT_BUFFER; return 0; }
        DWORD x = (DWORD)strtoul(v, NULL, (type & 0xFFFF) == 1 || (type & 0xFFFF) == 9 ? 16 : 10);
        memcpy(buf, &x, 4);
        return 2;
    }
    WCHAR w[64];
    utf16(v, w, 64);
    return put_w(w, buf, n);
}
static WINAPI int GetLocaleInfoW(DWORD lcid, DWORD type, WCHAR *buf, int n) {
    if (!lcid_ok(lcid) || n < 0) { LAST_ERROR = ERROR_INVALID_PARAMETER; return 0; }
    return locale_info_w(type, buf, n);
}
static WINAPI int GetLocaleInfoEx(const WCHAR *name, DWORD type, WCHAR *buf, int n) {
    if (!name_ok(name) || n < 0) { LAST_ERROR = ERROR_INVALID_PARAMETER; return 0; }
    return locale_info_w(type, buf, n);
}
static WINAPI int GetLocaleInfoA(DWORD lcid, DWORD type, char *buf, int n) {
    if (!lcid_ok(lcid) || n < 0) { LAST_ERROR = ERROR_INVALID_PARAMETER; return 0; }
    const char *v = info_of(type);
    if (!v) { LAST_ERROR = ERROR_INVALID_FLAGS; return 0; }
    if (type & LOCALE_RETURN_NUMBER) {
        if (!n) return 4;
        if (!buf || n < 4) { LAST_ERROR = ERROR_INSUFFICIENT_BUFFER; return 0; }
        DWORD x = (DWORD)strtoul(v, NULL, (type & 0xFFFF) == 1 || (type & 0xFFFF) == 9 ? 16 : 10);     /* the language ids are hexadecimal */
        memcpy(buf, &x, 4);
        return 4;
    }
    return put_a(v, buf, n);
}

/* LCMapString: case mapping (LCMAP_LOWERCASE, LCMAP_UPPERCASE), byte reversal, and sort keys (LCMAP_SORTKEY: the characters, case folded when NORM_IGNORECASE,
 * as big-endian pairs, then the separators Windows puts between its levels; the order they give is ordinal, see the top of this file) */
#define LCMAP_LOWERCASE 0x100
#define LCMAP_UPPERCASE 0x200
#define LCMAP_SORTKEY 0x400
#define LCMAP_BYTEREV 0x800
#define NORM_IGNORECASE 0x1
#define LINGUISTIC_IGNORECASE 0x10
static int lcmap(DWORD flags, const WCHAR *s, int n, WCHAR *dst, int dn) {
    if (!s || dn < 0 || (dn && !dst)) { LAST_ERROR = ERROR_INVALID_PARAMETER; return 0; }
    if (n < 0) n = (int)wlen(s) + 1;
    if (flags & LCMAP_SORTKEY) {
        int need = 2 * n + 5;                   /* bytes */
        if (!dn) return need;
        if (dn < need) { LAST_ERROR = ERROR_INSUFFICIENT_BUFFER; return 0; }
        uint8_t *o = (uint8_t *)dst;
        int k = 0;
        for (int i = 0; i < n; i++) {
            if (!s[i] && i == n - 1) break;
            uint32_t c = (flags & (NORM_IGNORECASE | LINGUISTIC_IGNORECASE)) ? to_lower(s[i]) : s[i];
            o[k++] = (uint8_t)(c >> 8); o[k++] = (uint8_t)c;
        }
        o[k++] = 1; o[k++] = 1; o[k++] = 1; o[k++] = 1; o[k++] = 0;
        return k;
    }
    if (!dn) return n;
    if (dn < n) { LAST_ERROR = ERROR_INSUFFICIENT_BUFFER; return 0; }
    for (int i = 0; i < n; i++) {
        uint32_t c = s[i];
        if (flags & LCMAP_LOWERCASE) c = to_lower(c);
        else if (flags & LCMAP_UPPERCASE) c = to_upper(c);
        if (flags & LCMAP_BYTEREV) c = ((c & 0xFF) << 8) | (c >> 8 & 0xFF);
        dst[i] = (WCHAR)c;
    }
    return n;
}
static WINAPI int LCMapStringW(DWORD lcid, DWORD flags, const WCHAR *s, int n, WCHAR *dst, int dn) {
    if (!lcid_ok(lcid)) { LAST_ERROR = ERROR_INVALID_PARAMETER; return 0; }
    return lcmap(flags, s, n, dst, dn);
}
static WINAPI int LCMapStringEx(const WCHAR *name, DWORD flags, const WCHAR *s, int n, WCHAR *dst, int dn, void *ver, void *res, intptr_t handle) {
    if (!name_ok(name)) { LAST_ERROR = ERROR_INVALID_PARAMETER; return 0; }
    return lcmap(flags, s, n, dst, dn);
}
static WINAPI int LCMapStringA(DWORD lcid, DWORD flags, const char *s, int n, char *dst, int dn) {
    if (!s || dn < 0) { LAST_ERROR = ERROR_INVALID_PARAMETER; return 0; }
    if (n < 0) n = (int)strlen(s) + 1;
    if (flags & LCMAP_SORTKEY) {
        int need = n + 5;
        if (!dn) return need;
        if (dn < need) { LAST_ERROR = ERROR_INSUFFICIENT_BUFFER; return 0; }
        int k = 0;
        for (int i = 0; i < n; i++) {
            if (!s[i] && i == n - 1) break;
            dst[k++] = (char)((flags & NORM_IGNORECASE) ? to_lower((unsigned char)s[i]) : (unsigned char)s[i]);
        }
        dst[k++] = 1; dst[k++] = 1; dst[k++] = 1; dst[k++] = 1; dst[k++] = 0;
        return k;
    }
    if (!dn) return n;
    if (dn < n) { LAST_ERROR = ERROR_INSUFFICIENT_BUFFER; return 0; }
    for (int i = 0; i < n; i++) {
        uint32_t c = (unsigned char)s[i];
        if (c < 0x80) c = (flags & LCMAP_LOWERCASE) ? to_lower(c) : (flags & LCMAP_UPPERCASE) ? to_upper(c) : c;   /* bytes above are UTF-8 pieces here */
        dst[i] = (char)c;
    }
    return n;
}

/* CompareString: CSTR_LESS_THAN (1), CSTR_EQUAL (2), CSTR_GREATER_THAN (3). Two levels, as a linguistic comparison starts: the characters without case
 * first ("abc" before "B", as on Windows), then, between strings that differ only in case, lower case first ("abc" before "ABC"); NORM_IGNORECASE stops
 * after the first level. Within the first level the order is that of the code points. */
static int compare(DWORD flags, const WCHAR *a, int na, const WCHAR *b, int nb) {
    if (!a || !b) { LAST_ERROR = ERROR_INVALID_PARAMETER; return 0; }
    if (na < 0) na = (int)wlen(a);
    if (nb < 0) nb = (int)wlen(b);
    for (int i = 0; i < na && i < nb; i++) {
        uint32_t x = to_lower(a[i]), y = to_lower(b[i]);
        if (x != y) return x < y ? 1 : 3;
    }
    if (na != nb) return na < nb ? 1 : 3;
    if (flags & (NORM_IGNORECASE | LINGUISTIC_IGNORECASE)) return 2;
    for (int i = 0; i < na; i++)
        if (a[i] != b[i]) return is_lower(a[i]) ? 1 : 3;
    return 2;
}
static WINAPI int CompareStringW(DWORD lcid, DWORD flags, const WCHAR *a, int na, const WCHAR *b, int nb) { return compare(flags, a, na, b, nb); }
static WINAPI int CompareStringEx(const WCHAR *name, DWORD flags, const WCHAR *a, int na, const WCHAR *b, int nb, void *ver, void *res, intptr_t h) {
    return compare(flags, a, na, b, nb);
}
static WINAPI int CompareStringOrdinal(const WCHAR *a, int na, const WCHAR *b, int nb, BOOL ignore_case) {
    return compare(ignore_case ? NORM_IGNORECASE : 0, a, na, b, nb);
}
static WINAPI int CompareStringA(DWORD lcid, DWORD flags, const char *a, int na, const char *b, int nb) {
    if (!a || !b) { LAST_ERROR = ERROR_INVALID_PARAMETER; return 0; }
    if (na < 0) na = (int)strlen(a);
    if (nb < 0) nb = (int)strlen(b);
    for (int i = 0; i < na && i < nb; i++) {
        uint32_t x = (unsigned char)a[i], y = (unsigned char)b[i];
        if (flags & NORM_IGNORECASE) { x = to_lower(x); y = to_lower(y); }
        if (x != y) return x < y ? 1 : 3;
    }
    return na == nb ? 2 : na < nb ? 1 : 3;
}
static const WCHAR NO_W[1] = { 0 };
static WINAPI int lstrcmpW(const WCHAR *a, const WCHAR *b) { return compare(0, a ? a : NO_W, -1, b ? b : NO_W, -1) - 2; }
static WINAPI int lstrcmpiW(const WCHAR *a, const WCHAR *b) { return compare(1, a ? a : NO_W, -1, b ? b : NO_W, -1) - 2; }
static WINAPI int lstrlenW(const WCHAR *s) { return s ? (int)wlen(s) : 0; }

/* ---------------------------------------------------------------- the processor, interlocked lists, encoded pointers, the version */

/* IsProcessorFeaturePresent's PF_ numbers (winnt.h on Microsoft Learn) from the CPUID bits */
static WINAPI BOOL IsProcessorFeaturePresent(DWORD f) {
    uint32_t a, b, c, d, b7 = 0, c7 = 0, d81 = 0;
    __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(0), "c"(0));
    uint32_t max = a;
    __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(1), "c"(0));
    uint32_t c1 = c, d1 = d;
    if (max >= 7) __asm__ volatile("cpuid" : "=a"(a), "=b"(b7), "=c"(c7), "=d"(d) : "a"(7), "c"(0));
    __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d81) : "a"(0x80000001u), "c"(0));
    switch (f) {
    case 0: case 1: return FALSE;                               /* FLOATING_POINT_PRECISION_ERRATA, FLOATING_POINT_EMULATED */
    case 2: return (d1 >> 8) & 1;                               /* COMPARE_EXCHANGE_DOUBLE: cmpxchg8b */
    case 3: return (d1 >> 23) & 1;                              /* MMX */
    case 6: return (d1 >> 25) & 1;                              /* XMMI: SSE */
    case 7: return FALSE;                                       /* 3DNOW */
    case 8: return (d1 >> 4) & 1;                               /* RDTSC */
    case 9: return TRUE;                                        /* PAE */
    case 10: return (d1 >> 26) & 1;                             /* XMMI64: SSE2 */
    case 11: return (d1 >> 25) & 1;                             /* SSE_DAZ_MODE */
    case 12: return (d81 >> 20) & 1;                            /* NX */
    case 13: return c1 & 1;                                     /* SSE3 */
    case 14: return (c1 >> 13) & 1;                             /* COMPARE_EXCHANGE128 */
    case 15: return FALSE;                                      /* COMPARE64_EXCHANGE128 */
    case 16: return FALSE;                                      /* CHANNELS */
    case 17: return (c1 >> 27) & 1;                             /* XSAVE: OSXSAVE */
    case 20: case 21: return FALSE;                             /* SECOND_LEVEL_ADDRESS_TRANSLATION, VIRT_FIRMWARE */
    case 22: return FALSE;                                      /* RDWRFSGSBASE: the kernel does not enable it for programs */
    case 23: return TRUE;                                       /* FASTFAIL: int 0x29 ends the process (seh.c) */
    case 24: return (c1 >> 30) & 1;                             /* RDRAND */
    case 28: return (c1 >> 30) & 1;                             /* RDRAND_INSTRUCTION_AVAILABLE */
    case 29: return (b7 >> 18) & 1;                             /* RDSEED */
    case 32: return (d81 >> 27) & 1;                            /* RDTSCP */
    case 33: return (c7 >> 22) & 1;                             /* RDPID */
    case 36: return (c1 >> 9) & 1;                              /* SSSE3 */
    case 37: return (c1 >> 19) & 1;                             /* SSE4_1 */
    case 38: return (c1 >> 20) & 1;                             /* SSE4_2 */
    case 39: return ((c1 >> 28) & 1) && ((c1 >> 27) & 1);       /* AVX */
    case 40: return ((b7 >> 5) & 1) && ((c1 >> 27) & 1);        /* AVX2 */
    case 41: return ((b7 >> 16) & 1) && ((c1 >> 27) & 1);       /* AVX512F */
    }
    return FALSE;
}

/* SLIST_HEADER (16 bytes, 16-aligned): here the first entry's address and the depth, guarded by one lock (only these functions touch a header) */
static pthread_mutex_t g_slist = PTHREAD_MUTEX_INITIALIZER;
static WINAPI void InitializeSListHead(uint64_t *h) { h[0] = h[1] = 0; }
static WINAPI void *InterlockedPushEntrySList(uint64_t *h, void **entry) {
    pthread_mutex_lock(&g_slist);
    void *old = (void *)h[0];
    *entry = old;
    h[0] = (uint64_t)entry;
    h[1]++;
    pthread_mutex_unlock(&g_slist);
    return old;
}
static WINAPI void *InterlockedPopEntrySList(uint64_t *h) {
    pthread_mutex_lock(&g_slist);
    void **e = (void **)h[0];
    if (e) { h[0] = (uint64_t)*e; h[1]--; }
    pthread_mutex_unlock(&g_slist);
    return e;
}
static WINAPI void *InterlockedFlushSList(uint64_t *h) {
    pthread_mutex_lock(&g_slist);
    void *e = (void *)h[0];
    h[0] = h[1] = 0;
    pthread_mutex_unlock(&g_slist);
    return e;
}
static WINAPI uint16_t QueryDepthSList(uint64_t *h) { return (uint16_t)h[1]; }

/* EncodePointer: an encoding only DecodePointer undoes (a per-process value XOR'd in, rotated); the null pointer encodes to something else, as on Windows */
static uint64_t g_cookie;
static uint64_t cookie(void) {
    if (!g_cookie) {
        uint64_t c = 0;
        if (gap_getrandom(&c, sizeof c) != (long)sizeof c || !c) c = 0x2B992DDFA232ull ^ (uint64_t)getpid() << 32;
        g_cookie = c | 1;
    }
    return g_cookie;
}
static uint64_t rotr(uint64_t v, unsigned r) { r &= 63; return r ? v >> r | v << (64 - r) : v; }
static WINAPI void *EncodePointer(void *p) { uint64_t c = cookie(); return (void *)rotr((uint64_t)p ^ c, (unsigned)(c & 63)); }
static WINAPI void *DecodePointer(void *p) { uint64_t c = cookie(); return (void *)(rotr((uint64_t)p, 64 - (unsigned)(c & 63)) ^ c); }
static WINAPI void *EncodeSystemPointer(void *p) { return EncodePointer(p); }
static WINAPI void *DecodeSystemPointer(void *p) { return DecodePointer(p); }

/* GetVersionEx: what a program without a compatibility manifest sees on Windows 10 and 11, 6.2 build 9200 (Microsoft Learn: "GetVersionEx may be altered
 * or unavailable for releases after Windows 8.1") */
static void version_into(uint8_t *v, int wide) {
    DWORD size = *(DWORD *)v;
    *(DWORD *)(v + 4) = 6; *(DWORD *)(v + 8) = 2; *(DWORD *)(v + 12) = 9200; *(DWORD *)(v + 16) = 2;   /* VER_PLATFORM_WIN32_NT */
    memset(v + 20, 0, wide ? 256 : 128);
    if ((wide && size >= 284) || (!wide && size >= 156)) {     /* OSVERSIONINFOEX: no service pack, suite 0x100 (single user), a workstation */
        uint8_t *e = v + 20 + (wide ? 256 : 128);
        memset(e, 0, 8);
        *(uint16_t *)(e + 4) = 0x100;
        e[6] = 1;
    }
}
static WINAPI BOOL GetVersionExA(uint8_t *v) {
    if (!v || (*(DWORD *)v != 148 && *(DWORD *)v != 156)) { LAST_ERROR = ERROR_INSUFFICIENT_BUFFER; return FALSE; }
    version_into(v, 0);
    return TRUE;
}
static WINAPI BOOL GetVersionExW(uint8_t *v) {
    if (!v || (*(DWORD *)v != 276 && *(DWORD *)v != 284)) { LAST_ERROR = ERROR_INSUFFICIENT_BUFFER; return FALSE; }
    version_into(v, 1);
    return TRUE;
}
static WINAPI DWORD GetVersion(void) { return 6 | 2 << 8 | 9200u << 16; }

/* ---------------------------------------------------------------- the heap's queries, affinity, debug output, process numbers, time */

static WINAPI BOOL HeapSetInformation(HANDLE heap, int cls, void *info, size_t len) { return TRUE; }
static WINAPI BOOL HeapQueryInformation(HANDLE heap, int cls, void *info, size_t len, size_t *ret) {
    if (cls != 0) { LAST_ERROR = ERROR_INVALID_PARAMETER; return FALSE; }       /* HeapCompatibilityInformation: 2, the low-fragmentation heap */
    if (ret) *ret = 4;
    if (!info || len < 4) { LAST_ERROR = ERROR_INSUFFICIENT_BUFFER; return FALSE; }
    *(DWORD *)info = 2;
    return TRUE;
}
static WINAPI BOOL HeapValidate(HANDLE heap, DWORD flags, const void *mem) { return TRUE; }
static WINAPI BOOL HeapWalk(HANDLE heap, void *entry) { LAST_ERROR = ERROR_NO_MORE_ITEMS; return FALSE; }
static WINAPI size_t HeapCompact(HANDLE heap, DWORD flags) { return 1 << 20; }
static WINAPI DWORD SetHandleCount(DWORD n) { return n; }
static WINAPI BOOL GetProcessAffinityMask(HANDLE p, uint64_t *mine, uint64_t *sys) { if (mine) *mine = 1; if (sys) *sys = 1; return TRUE; }
static WINAPI BOOL SetProcessAffinityMask(HANDLE p, uint64_t mask) { if (!(mask & 1)) { LAST_ERROR = ERROR_INVALID_PARAMETER; return FALSE; } return TRUE; }
static WINAPI uint64_t SetThreadAffinityMask(HANDLE t, uint64_t mask) { if (!(mask & 1)) { LAST_ERROR = ERROR_INVALID_PARAMETER; return 0; } return 1; }
static WINAPI size_t GetLargePageMinimum(void) { return 0; }                    /* no large pages */
static WINAPI void OutputDebugStringA(const char *s) {}                         /* no debugger listens */
static WINAPI void OutputDebugStringW(const WCHAR *s) {}
static WINAPI BOOL IsWow64Process(HANDLE p, BOOL *wow) { if (wow) *wow = FALSE; return TRUE; }
static WINAPI BOOL AreFileApisANSI(void) { return TRUE; }
static WINAPI void SetFileApisToOEM(void) {}
static WINAPI void SetFileApisToANSI(void) {}

static uint64_t filetime_of(const struct timespec *ts) { return (uint64_t)ts->tv_sec * 10000000ull + (uint64_t)ts->tv_nsec / 100 + 116444736000000000ull; }
/* GetProcessTimes: the creation time is when it was first asked (the kernel does not tell a process its start); no CPU times (0) */
static WINAPI BOOL GetProcessTimes(HANDLE p, uint64_t *created, uint64_t *ended, uint64_t *kernel, uint64_t *user) {
    static uint64_t start;
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    if (!start) start = filetime_of(&ts);
    if (created) *created = start;
    if (ended) *ended = 0;
    if (kernel) *kernel = 0;
    if (user) *user = 0;
    return TRUE;
}
/* PROCESS_MEMORY_COUNTERS: cb, then nine sizes; zeros except the cb (the kernel does not tell a process its working set) */
static WINAPI BOOL K32GetProcessMemoryInfo(HANDLE p, uint8_t *pmc, DWORD cb) {
    if (!pmc || cb < 72) { LAST_ERROR = ERROR_INSUFFICIENT_BUFFER; return FALSE; }
    memset(pmc, 0, cb);
    *(DWORD *)pmc = cb;
    return TRUE;
}
/* SYSTEMTIME <-> FILETIME (100 ns since 1601-01-01 UTC) */
static int64_t days_from_civil(int64_t y, unsigned m, unsigned d) {
    y -= m <= 2;
    int64_t era = (y >= 0 ? y : y - 399) / 400;
    unsigned yoe = (unsigned)(y - era * 400), doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1, doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + (int64_t)doe - 719468;
}
static WINAPI BOOL SystemTimeToFileTime(const uint16_t *st, uint64_t *ft) {
    if (!st || !ft || st[1] < 1 || st[1] > 12 || st[3] < 1 || st[3] > 31 || st[4] > 23 || st[5] > 59 || st[6] > 59 || st[7] > 999 || st[0] < 1601) {
        LAST_ERROR = ERROR_INVALID_PARAMETER;
        return FALSE;
    }
    int64_t days = days_from_civil(st[0], st[1], st[3]) - days_from_civil(1601, 1, 1);
    *ft = (uint64_t)(((days * 24 + st[4]) * 60 + st[5]) * 60 + st[6]) * 10000000ull + (uint64_t)st[7] * 10000ull;
    return TRUE;
}
static WINAPI BOOL FileTimeToSystemTime(const uint64_t *ft, uint16_t *st) {
    if (!ft || !st || *ft >> 63) { LAST_ERROR = ERROR_INVALID_PARAMETER; return FALSE; }
    uint64_t t = *ft / 10000;                   /* ms since 1601 */
    st[7] = (uint16_t)(t % 1000); t /= 1000;
    st[6] = (uint16_t)(t % 60); t /= 60;
    st[5] = (uint16_t)(t % 60); t /= 60;
    st[4] = (uint16_t)(t % 24); t /= 24;
    int64_t z = (int64_t)t + days_from_civil(1601, 1, 1) + 719468;
    st[2] = (uint16_t)((z - 719468 + 4) % 7 >= 0 ? (z - 719468 + 4) % 7 : (z - 719468 + 4) % 7 + 7);      /* 1970-01-01 was a Thursday */
    int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    unsigned doe = (unsigned)(z - era * 146097), yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    int64_t y = (int64_t)yoe + era * 400;
    unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100), mp = (5 * doy + 2) / 153, d = doy - (153 * mp + 2) / 5 + 1, m = mp < 10 ? mp + 3 : mp - 9;
    st[0] = (uint16_t)(y + (m <= 2)); st[1] = (uint16_t)m; st[3] = (uint16_t)d;
    return TRUE;
}
/* GetTimeZoneInformation: the kernel keeps UTC; no daylight saving: TIME_ZONE_ID_UNKNOWN (0) with a bias of 0 */
static WINAPI DWORD GetTimeZoneInformation(uint8_t *tzi) {
    if (!tzi) { LAST_ERROR = ERROR_INVALID_PARAMETER; return 0xFFFFFFFFu; }
    memset(tzi, 0, 172);
    utf16("Coordinated Universal Time", (WCHAR *)(tzi + 4), 32);
    utf16("Coordinated Universal Time", (WCHAR *)(tzi + 88), 32);
    return 0;
}

/* ---------------------------------------------------------------- the environment */

/* the name a variable already has, compared without case (Windows' rule; win32.c's env_lookup), or NULL */
static char *env_name(const char *name) {
    size_t n = strlen(name);
    for (char **e = environ; *e; e++)
        if (!strncasecmp(*e, name, n) && (*e)[n] == '=') { char *r = malloc(n + 1); if (r) { memcpy(r, *e, n); r[n] = 0; } return r; }
    return NULL;
}
static WINAPI BOOL SetEnvironmentVariableA(const char *name, const char *value) {
    if (!name || !*name || strchr(name + 1, '=')) { LAST_ERROR = ERROR_INVALID_PARAMETER; return FALSE; }
    char *old = env_name(name);
    if (!value) {                               /* NULL deletes; a variable that is not there is ERROR_ENVVAR_NOT_FOUND */
        if (!old) { LAST_ERROR = ERROR_ENVVAR_NOT_FOUND; return FALSE; }
        unsetenv(old);
        free(old);
        return TRUE;
    }
    int r = setenv(old ? old : name, value, 1);     /* the existing spelling stays, as on Windows */
    free(old);
    if (r) { LAST_ERROR = ERROR_NOT_ENOUGH_MEMORY; return FALSE; }
    return TRUE;
}
static WINAPI BOOL SetEnvironmentVariableW(const WCHAR *name, const WCHAR *value) {
    if (!name) { LAST_ERROR = ERROR_INVALID_PARAMETER; return FALSE; }
    char *n = utf8(name, -1), *v = value ? utf8(value, -1) : NULL;
    BOOL r = n && (!value || v) ? SetEnvironmentVariableA(n, v) : FALSE;
    free(n); free(v);
    return r;
}
/* GetEnvironmentStrings (A): "NAME=value" strings, each with its NUL, and one more NUL */
static WINAPI char *GetEnvironmentStringsA(void) {
    size_t n = 2;
    for (char **e = environ; *e; e++) n += strlen(*e) + 1;
    char *b = malloc(n), *p = b;
    if (!b) { LAST_ERROR = ERROR_NOT_ENOUGH_MEMORY; return NULL; }
    for (char **e = environ; *e; e++) { size_t k = strlen(*e) + 1; memcpy(p, *e, k); p += k; }
    *p++ = 0;
    *p = 0;
    return b;
}
static WINAPI BOOL FreeEnvironmentStringsA(char *b) { free(b); return TRUE; }
/* ExpandEnvironmentStrings: %NAME% becomes the variable's value (names without case); an unknown one stays as written. The result counts the NUL. */
static DWORD expand(const char *src, char *out, size_t n) {
    size_t o = 0;
    for (const char *p = src; *p;) {
        const char *end = *p == '%' ? strchr(p + 1, '%') : NULL;
        if (end && end > p + 1) {
            char name[256];
            size_t k = (size_t)(end - p - 1);
            if (k < sizeof name) {
                memcpy(name, p + 1, k);
                name[k] = 0;
                char *real = env_name(name);
                const char *v = real ? getenv(real) : NULL;
                free(real);
                if (v) {
                    size_t vl = strlen(v);
                    if (o + vl < n) memcpy(out + o, v, vl);
                    o += vl;
                    p = end + 1;
                    continue;
                }
            }
        }
        if (o + 1 < n) out[o] = *p;
        o++;
        p++;
    }
    if (n) out[o < n ? o : n - 1] = 0;
    return (DWORD)(o + 1);
}
static WINAPI DWORD ExpandEnvironmentStringsA(const char *src, char *dst, DWORD n) {
    if (!src) { LAST_ERROR = ERROR_INVALID_PARAMETER; return 0; }
    char tmp[1];
    return expand(src, dst ? dst : tmp, dst ? n : 0);
}
static WINAPI DWORD ExpandEnvironmentStringsW(const WCHAR *src, WCHAR *dst, DWORD n) {
    if (!src) { LAST_ERROR = ERROR_INVALID_PARAMETER; return 0; }
    char *s = utf8(src, -1);
    if (!s) { LAST_ERROR = ERROR_NOT_ENOUGH_MEMORY; return 0; }
    char tmp[1];
    DWORD need = expand(s, tmp, 0);
    char *o = malloc(need + 1);
    if (!o) { free(s); LAST_ERROR = ERROR_NOT_ENOUGH_MEMORY; return 0; }
    expand(s, o, need + 1);
    free(s);
    WCHAR *w = malloc((need + 1) * 2);
    size_t units = w ? utf16(o, w, need + 1) + 1 : 0;
    free(o);
    if (!w) { LAST_ERROR = ERROR_NOT_ENOUGH_MEMORY; return 0; }
    if (dst && n >= units) memcpy(dst, w, units * 2);
    free(w);
    return (DWORD)units;
}

/* ---------------------------------------------------------------- error messages: FormatMessage, LocalAlloc */

#define FORMAT_MESSAGE_ALLOCATE_BUFFER 0x100
#define FORMAT_MESSAGE_IGNORE_INSERTS 0x200
#define FORMAT_MESSAGE_FROM_STRING 0x400
#define FORMAT_MESSAGE_FROM_SYSTEM 0x1000
#define FORMAT_MESSAGE_MAX_WIDTH_MASK 0xFF
/* the system's messages for the errors a console program meets most (Microsoft Learn, "System Error Codes"), with Windows' CR LF at the end */
static const struct { DWORD code; const char *text; } g_msgs[] = {
    { 0, "The operation completed successfully." }, { 1, "Incorrect function." }, { 2, "The system cannot find the file specified." },
    { 3, "The system cannot find the path specified." }, { 4, "The system cannot open the file." }, { 5, "Access is denied." },
    { 6, "The handle is invalid." }, { 8, "Not enough memory resources are available to process this command." },
    { 13, "The data is invalid." }, { 18, "There are no more files." }, { 32, "The process cannot access the file because it is being used by another process." },
    { 50, "The request is not supported." }, { 80, "The file exists." }, { 87, "The parameter is incorrect." },
    { 109, "The pipe has been ended." }, { 112, "There is not enough space on the disk." }, { 122, "The data area passed to a system call is too small." },
    { 123, "The filename, directory name, or volume label syntax is incorrect." }, { 126, "The specified module could not be found." },
    { 127, "The specified procedure could not be found." }, { 145, "The directory is not empty." }, { 183, "Cannot create a file when that file already exists." },
    { 203, "The system could not find the environment option that was entered." }, { 206, "The filename or extension is too long." },
    { 267, "The directory name is invalid." }, { 1113, "No mapping for the Unicode character exists in the target multi-byte code page." },
};
static WINAPI void *LocalAlloc(DWORD flags, size_t n) {
    void *p = (flags & 0x40) ? calloc(1, n ? n : 1) : malloc(n ? n : 1);      /* LMEM_ZEROINIT */
    if (!p) LAST_ERROR = ERROR_NOT_ENOUGH_MEMORY;
    return p;
}
static WINAPI void *LocalFree(void *p) { free(p); return NULL; }
static WINAPI void *GlobalAlloc(DWORD flags, size_t n) { return LocalAlloc(flags, n); }
static WINAPI void *GlobalFree(void *p) { free(p); return NULL; }
/* FormatMessage: messages from the table above (FORMAT_MESSAGE_FROM_SYSTEM) or the caller's string (without the inserts: %1... are left as they are,
 * which is what FORMAT_MESSAGE_IGNORE_INSERTS asks; %n and %% are handled) */
static int format_message(DWORD flags, const char *src, DWORD id, char **text) {
    *text = NULL;
    const char *m = NULL;
    if (flags & FORMAT_MESSAGE_FROM_STRING) m = src;
    else if (flags & FORMAT_MESSAGE_FROM_SYSTEM)
        for (size_t i = 0; i < sizeof g_msgs / sizeof g_msgs[0]; i++) if (g_msgs[i].code == id) { m = g_msgs[i].text; break; }
    if (!m) { LAST_ERROR = ERROR_MR_MID_NOT_FOUND; return 0; }
    size_t n = strlen(m);
    char *o = malloc(n + 3), *p = o;
    if (!o) { LAST_ERROR = ERROR_NOT_ENOUGH_MEMORY; return 0; }
    for (const char *s = m; *s; s++) {
        if (*s == '%' && s[1] == 'n') { *p++ = '\r'; *p++ = '\n'; s++; continue; }       /* (%n is two characters: CR LF fits) */
        if (*s == '%' && s[1] == '%') { *p++ = '%'; s++; continue; }
        *p++ = *s;
    }
    if (!(flags & FORMAT_MESSAGE_FROM_STRING)) {
        if (!(flags & FORMAT_MESSAGE_MAX_WIDTH_MASK)) { *p++ = '\r'; *p++ = '\n'; }
    }
    *p = 0;
    *text = o;
    return (int)(p - o);
}
static WINAPI DWORD FormatMessageA(DWORD flags, const void *src, DWORD id, DWORD lang, char *buf, DWORD n, void *args) {
    char *t;
    int len = format_message(flags, src, id, &t);
    if (!t) return 0;
    if (flags & FORMAT_MESSAGE_ALLOCATE_BUFFER) {
        *(char **)buf = t;                      /* the caller frees it with LocalFree (free) */
        return (DWORD)len;
    }
    if (!buf || (DWORD)len + 1 > n) { free(t); LAST_ERROR = ERROR_INSUFFICIENT_BUFFER; return 0; }
    memcpy(buf, t, (size_t)len + 1);
    free(t);
    return (DWORD)len;
}
static WINAPI DWORD FormatMessageW(DWORD flags, const void *src, DWORD id, DWORD lang, WCHAR *buf, DWORD n, void *args) {
    char *s8 = (flags & FORMAT_MESSAGE_FROM_STRING) && src ? utf8(src, -1) : NULL, *t;
    int len = format_message(flags, s8, id, &t);
    free(s8);
    if (!t) return 0;
    WCHAR *w = malloc(((size_t)len + 1) * 2);
    if (!w) { free(t); LAST_ERROR = ERROR_NOT_ENOUGH_MEMORY; return 0; }
    size_t units = utf16(t, w, (size_t)len + 1);
    free(t);
    if (flags & FORMAT_MESSAGE_ALLOCATE_BUFFER) { *(WCHAR **)buf = w; return (DWORD)units; }
    if (!buf || units + 1 > n) { free(w); LAST_ERROR = ERROR_INSUFFICIENT_BUFFER; return 0; }
    memcpy(buf, w, (units + 1) * 2);
    free(w);
    return (DWORD)units;
}

/* ---------------------------------------------------------------- volumes and long names: one drive, C:, and no 8.3 names */

static WINAPI DWORD GetDriveTypeA(const char *root) {
    if (!root || ((root[0] == 'C' || root[0] == 'c') && root[1] == ':' && (!root[2] || ((root[2] == '\\' || root[2] == '/') && !root[3])))) return 3;  /* FIXED */
    return 1;                                   /* DRIVE_NO_ROOT_DIR */
}
static WINAPI DWORD GetDriveTypeW(const WCHAR *root) {
    char *r = root ? utf8(root, -1) : NULL;
    DWORD t = GetDriveTypeA(r);
    free(r);
    return t;
}
static WINAPI BOOL GetVolumePathNameW(const WCHAR *path, WCHAR *buf, DWORD n) {
    if (!path || !buf || n < 4) { LAST_ERROR = ERROR_INVALID_PARAMETER; return FALSE; }
    utf16("C:\\", buf, n);
    return TRUE;
}
static WINAPI DWORD GetLongPathNameW(const WCHAR *s, WCHAR *buf, DWORD n) {
    if (!s) { LAST_ERROR = ERROR_INVALID_PARAMETER; return 0; }
    DWORD len = (DWORD)wlen(s);
    if (!buf || n <= len) return len + 1;
    memmove(buf, s, ((size_t)len + 1) * 2);
    return len;
}
static WINAPI DWORD GetLongPathNameA(const char *s, char *buf, DWORD n) {
    if (!s) { LAST_ERROR = ERROR_INVALID_PARAMETER; return 0; }
    DWORD len = (DWORD)strlen(s);
    if (!buf || n <= len) return len + 1;
    memmove(buf, s, (size_t)len + 1);
    return len;
}
static WINAPI DWORD GetShortPathNameW(const WCHAR *s, WCHAR *buf, DWORD n) { return GetLongPathNameW(s, buf, n); }

/* ---------------------------------------------------------------- process: TerminateProcess, ntdll's last status */

static WINAPI BOOL TerminateProcess(HANDLE p, DWORD code) {
    if (p != (HANDLE)(intptr_t)-1 && p != (HANDLE)(uintptr_t)(DWORD)getpid()) { LAST_ERROR = ERROR_ACCESS_DENIED; return FALSE; }
    fflush(NULL);
    _exit((int)code);                           /* no DLL_PROCESS_DETACH, as Microsoft documents for TerminateProcess */
}
static WINAPI DWORD RtlGetLastNtStatus(void) { return *(DWORD *)(win32_cur_teb() + 0x1250); }    /* the TEB's LastStatusValue: 0 here */
/* RtlGetVersion: the version as it is, without the compatibility manifest's say (the LLVM tools call it through GetProcAddress without checking):
 * Windows 11's 10.0, the build of this development PC's Windows (26200), as RTL_OSVERSIONINFOW or the EX form */
static WINAPI DWORD RtlGetVersion(uint8_t *v) {
    DWORD size = *(DWORD *)v;
    if (size != 276 && size != 284) return 0xC000000Du;           /* STATUS_INVALID_PARAMETER */
    memset(v + 4, 0, size - 4);
    *(DWORD *)(v + 4) = 10; *(DWORD *)(v + 8) = 0; *(DWORD *)(v + 12) = 26200; *(DWORD *)(v + 16) = 2;
    if (size == 284) { *(uint16_t *)(v + 280) = 0x100; v[282] = 1; }
    return 0;
}
static WINAPI DWORD RtlNtStatusToDosError(DWORD status) {
    switch (status) {
    case 0: return 0;
    case 0xC0000034u: return 2;                 /* STATUS_OBJECT_NAME_NOT_FOUND */
    case 0xC000003Au: return 3;                 /* STATUS_OBJECT_PATH_NOT_FOUND */
    case 0xC0000022u: return 5;                 /* STATUS_ACCESS_DENIED */
    case 0xC0000008u: return 6;                 /* STATUS_INVALID_HANDLE */
    case 0xC0000017u: return 8;                 /* STATUS_NO_MEMORY */
    case 0xC000000Du: return 87;                /* STATUS_INVALID_PARAMETER */
    }
    return 317;                                 /* ERROR_MR_MID_NOT_FOUND */
}

/* ---------------------------------------------------------------- advapi32: tokens, random numbers, the registry */

static WINAPI BOOL OpenProcessToken(HANDLE p, DWORD access, HANDLE *token) {
    if (!token) { LAST_ERROR = ERROR_INVALID_PARAMETER; return FALSE; }
    *token = win32_new_dummy();
    return *token != NULL;
}
static WINAPI BOOL OpenThreadToken(HANDLE t, DWORD access, BOOL self, HANDLE *token) { if (token) *token = NULL; LAST_ERROR = 1008; return FALSE; }  /* ERROR_NO_TOKEN */
/* the privilege names a program asks for get the LUIDs Windows uses for them (winnt.h's SE_*_PRIVILEGE numbers) */
static WINAPI BOOL LookupPrivilegeValueW(const WCHAR *system, const WCHAR *name, uint32_t *luid) {
    static const char *names[] = { NULL, NULL, "SeCreateTokenPrivilege", "SeAssignPrimaryTokenPrivilege", "SeLockMemoryPrivilege", "SeIncreaseQuotaPrivilege",
        "SeMachineAccountPrivilege", "SeTcbPrivilege", "SeSecurityPrivilege", "SeTakeOwnershipPrivilege", "SeLoadDriverPrivilege", "SeSystemProfilePrivilege",
        "SeSystemtimePrivilege", "SeProfileSingleProcessPrivilege", "SeIncreaseBasePriorityPrivilege", "SeCreatePagefilePrivilege", "SeCreatePermanentPrivilege",
        "SeBackupPrivilege", "SeRestorePrivilege", "SeShutdownPrivilege", "SeDebugPrivilege" };
    if (!name || !luid) { LAST_ERROR = ERROR_INVALID_PARAMETER; return FALSE; }
    char *n = utf8(name, -1);
    for (uint32_t i = 2; n && i < sizeof names / sizeof names[0]; i++)
        if (!strcasecmp(n, names[i])) { free(n); luid[0] = i; luid[1] = 0; return TRUE; }
    free(n);
    LAST_ERROR = 1313;                          /* ERROR_NO_SUCH_PRIVILEGE */
    return FALSE;
}
static WINAPI BOOL LookupPrivilegeValueA(const char *system, const char *name, uint32_t *luid) {
    WCHAR w[64];
    if (!name) { LAST_ERROR = ERROR_INVALID_PARAMETER; return FALSE; }
    utf16(name, w, 64);
    return LookupPrivilegeValueW(NULL, w, luid);
}
/* the process holds no privileges: the call succeeds and says ERROR_NOT_ALL_ASSIGNED, as Windows does for a privilege the token lacks */
static WINAPI BOOL AdjustTokenPrivileges(HANDLE token, BOOL none, void *state, DWORD len, void *prev, DWORD *retlen) {
    if (retlen) *retlen = 0;
    LAST_ERROR = ERROR_NOT_ALL_ASSIGNED;
    return TRUE;
}
static WINAPI BOOL CryptAcquireContextW(uintptr_t *prov, const WCHAR *container, const WCHAR *provider, DWORD type, DWORD flags) {
    if (!prov) { LAST_ERROR = ERROR_INVALID_PARAMETER; return FALSE; }
    *prov = 0x5EED;
    return TRUE;
}
static WINAPI BOOL CryptAcquireContextA(uintptr_t *prov, const char *container, const char *provider, DWORD type, DWORD flags) {
    return CryptAcquireContextW(prov, NULL, NULL, type, flags);
}
static WINAPI BOOL CryptReleaseContext(uintptr_t prov, DWORD flags) { return TRUE; }
static WINAPI BOOL CryptGenRandom(uintptr_t prov, DWORD n, uint8_t *buf) {
    if (!buf && n) { LAST_ERROR = ERROR_INVALID_PARAMETER; return FALSE; }
    for (DWORD got = 0; got < n;) {
        long r = gap_getrandom(buf + got, n - got);
        if (r <= 0) { LAST_ERROR = ERROR_INVALID_PARAMETER; return FALSE; }
        got += (DWORD)r;
    }
    return TRUE;
}
static WINAPI uint8_t SystemFunction036(void *buf, DWORD n) { return (uint8_t)CryptGenRandom(0, n, buf); }   /* RtlGenRandom */
/* GetUserName: the account the program runs as (USERNAME, which paths.c sets, or USER); the size counts the NUL */
static WINAPI BOOL GetUserNameA(char *buf, DWORD *n) {
    const char *u = getenv("USERNAME");
    if (!u) u = getenv("USER");
    if (!u) u = "reimu";
    DWORD need = (DWORD)strlen(u) + 1;
    if (!n) { LAST_ERROR = ERROR_INVALID_PARAMETER; return FALSE; }
    if (!buf || *n < need) { *n = need; LAST_ERROR = ERROR_INSUFFICIENT_BUFFER; return FALSE; }
    memcpy(buf, u, need);
    *n = need;
    return TRUE;
}
static WINAPI BOOL GetUserNameW(WCHAR *buf, DWORD *n) {
    char tmp[256];
    DWORD k = sizeof tmp;
    if (!n) { LAST_ERROR = ERROR_INVALID_PARAMETER; return FALSE; }
    if (!GetUserNameA(tmp, &k)) return FALSE;
    WCHAR w[256];
    DWORD need = (DWORD)utf16(tmp, w, 256) + 1;
    if (!buf || *n < need) { *n = need; LAST_ERROR = ERROR_INSUFFICIENT_BUFFER; return FALSE; }
    memcpy(buf, w, need * 2);
    *n = need;
    return TRUE;
}
/* the registry: empty. Opening any key is ERROR_FILE_NOT_FOUND (what Windows answers for a key that is not there), so a program falls back to its defaults. */
static WINAPI long RegOpenKeyExA(uintptr_t key, const char *sub, DWORD opt, DWORD sam, uintptr_t *out) { if (out) *out = 0; return ERROR_FILE_NOT_FOUND; }
static WINAPI long RegOpenKeyExW(uintptr_t key, const WCHAR *sub, DWORD opt, DWORD sam, uintptr_t *out) { if (out) *out = 0; return ERROR_FILE_NOT_FOUND; }
static WINAPI long RegCloseKey(uintptr_t key) { return ERROR_INVALID_HANDLE; }
static WINAPI long RegGetValueW(uintptr_t key, const WCHAR *sub, const WCHAR *name, DWORD flags, DWORD *type, void *data, DWORD *len) { return ERROR_FILE_NOT_FOUND; }
static WINAPI long RegGetValueA(uintptr_t key, const char *sub, const char *name, DWORD flags, DWORD *type, void *data, DWORD *len) { return ERROR_FILE_NOT_FOUND; }
static WINAPI long RegQueryValueExW(uintptr_t key, const WCHAR *name, DWORD *res, DWORD *type, void *data, DWORD *len) { return ERROR_FILE_NOT_FOUND; }
static WINAPI long RegQueryValueExA(uintptr_t key, const char *name, DWORD *res, DWORD *type, void *data, DWORD *len) { return ERROR_FILE_NOT_FOUND; }

#define K(f) { #f, (void *)f }
const Win32Export crt_kernel32[] = {
    K(FlsAlloc), K(FlsFree), K(FlsGetValue), K(FlsSetValue),
    K(GetACP), K(GetOEMCP), K(IsValidCodePage), K(GetCPInfo), K(GetCPInfoExW),
    K(GetStringTypeW), K(GetStringTypeExW), K(GetStringTypeA), K(GetStringTypeExA),
    K(GetUserDefaultLCID), K(GetSystemDefaultLCID), K(GetThreadLocale), K(SetThreadLocale), K(GetUserDefaultLangID), K(GetSystemDefaultLangID),
    K(GetUserDefaultUILanguage), K(GetSystemDefaultUILanguage), K(GetUserDefaultLocaleName), K(GetSystemDefaultLocaleName), K(LCIDToLocaleName),
    K(LocaleNameToLCID), K(IsValidLocale), K(IsValidLocaleName), K(EnumSystemLocalesW), K(EnumSystemLocalesEx),
    K(GetLocaleInfoW), K(GetLocaleInfoEx), K(GetLocaleInfoA), K(LCMapStringW), K(LCMapStringEx), K(LCMapStringA),
    K(CompareStringW), K(CompareStringEx), K(CompareStringOrdinal), K(CompareStringA), K(lstrcmpW), K(lstrcmpiW), K(lstrlenW),
    K(IsProcessorFeaturePresent), K(InitializeSListHead), K(InterlockedPushEntrySList), K(InterlockedPopEntrySList), K(InterlockedFlushSList),
    K(QueryDepthSList), K(EncodePointer), K(DecodePointer), K(EncodeSystemPointer), K(DecodeSystemPointer),
    K(GetVersionExA), K(GetVersionExW), K(GetVersion),
    K(HeapSetInformation), K(HeapQueryInformation), K(HeapValidate), K(HeapWalk), K(HeapCompact), K(SetHandleCount),
    K(GetProcessAffinityMask), K(SetProcessAffinityMask), K(SetThreadAffinityMask), K(GetLargePageMinimum), K(OutputDebugStringA), K(OutputDebugStringW),
    K(IsWow64Process), K(AreFileApisANSI), K(SetFileApisToOEM), K(SetFileApisToANSI),
    K(GetProcessTimes), K(K32GetProcessMemoryInfo), K(SystemTimeToFileTime), K(FileTimeToSystemTime), K(GetTimeZoneInformation),
    K(SetEnvironmentVariableA), K(SetEnvironmentVariableW), K(GetEnvironmentStringsA), { "GetEnvironmentStrings", (void *)GetEnvironmentStringsA },
    K(FreeEnvironmentStringsA), K(ExpandEnvironmentStringsA), K(ExpandEnvironmentStringsW),
    K(LocalAlloc), K(LocalFree), K(GlobalAlloc), K(GlobalFree), K(FormatMessageA), K(FormatMessageW),
    K(GetDriveTypeA), K(GetDriveTypeW), K(GetVolumePathNameW), K(GetLongPathNameW), K(GetLongPathNameA), K(GetShortPathNameW),
    K(TerminateProcess),
    { NULL, NULL },
};
const Win32Export ntdll_more[] = { K(RtlGetLastNtStatus), K(RtlNtStatusToDosError), K(RtlGetVersion), { NULL, NULL } };
const Win32Export advapi32_exports[] = {
    K(OpenProcessToken), K(OpenThreadToken), K(LookupPrivilegeValueW), K(LookupPrivilegeValueA), K(AdjustTokenPrivileges),
    K(CryptAcquireContextW), K(CryptAcquireContextA), K(CryptReleaseContext), K(CryptGenRandom), K(SystemFunction036),
    K(GetUserNameA), K(GetUserNameW), K(RegOpenKeyExA), K(RegOpenKeyExW), K(RegCloseKey), K(RegGetValueW), K(RegGetValueA), K(RegQueryValueExW), K(RegQueryValueExA),
    { NULL, NULL },
};
