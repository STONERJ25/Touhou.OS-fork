/* The little of user32.dll, ws2_32.dll and crypt32.dll that console programs import (windows-proc, 2026-12-08): Git for Windows and its tools import a
 * message box and a message loop from user32 and the Windows Sockets from ws2_32, OpenSSL's libcrypto the system certificate store from crypt32, and use
 * them only for some commands; to start at all they need the DLLs to be there.
 * Written from Microsoft Learn's reference pages (MessageBox: the text goes to standard error here, the answer is IDOK; WSAStartup and its WSADATA;
 * WSAGetLastError is the thread's last error). Everything else of the two is a stub that says its name when called (imports.c). No windows, no sockets
 * yet. No other implementation was looked at. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "winrun.h"

typedef uint16_t wch;

/* ---------------------------------------------------------------- user32 */

static WINAPI int MessageBoxA(void *wnd, const char *text, const char *caption, unsigned type) {
    fflush(NULL);
    fprintf(stderr, "%s%s%s\n", caption ? caption : "", caption ? ": " : "", text ? text : "");
    return 1;                                   /* IDOK */
}
static WINAPI int MessageBoxW(void *wnd, const wch *text, const wch *caption, unsigned type) {
    char t[1024], c[256];
    size_t i = 0;
    for (; text && text[i] && i < sizeof t - 1; i++) t[i] = text[i] < 0x80 ? (char)text[i] : '?';
    t[i] = 0;
    for (i = 0; caption && caption[i] && i < sizeof c - 1; i++) c[i] = caption[i] < 0x80 ? (char)caption[i] : '?';
    c[i] = 0;
    return MessageBoxA(wnd, t, caption ? c : NULL, type);
}
static WINAPI int GetSystemMetrics(int index) { return 0; }
static WINAPI void *GetDesktopWindow(void) { return NULL; }
static WINAPI void *GetForegroundWindow(void) { return NULL; }

/* ---------------------------------------------------------------- ws2_32 */

/* WSAStartup: version 2.2 is what there is; WSADATA (x64: wVersion, wHighVersion, iMaxSockets, iMaxUdpDg, lpVendorInfo, szDescription[257],
 * szSystemStatus[129]) */
static WINAPI int WSAStartup(uint16_t want, uint8_t *data) {
    if (!data) return 10014;                    /* WSAEFAULT */
    memset(data, 0, 408);
    *(uint16_t *)data = 0x0202;
    *(uint16_t *)(data + 2) = 0x0202;
    strcpy((char *)data + 16, "WinSock 2.0");
    strcpy((char *)data + 16 + 257, "Running");
    return (want & 0xFF) >= 2 ? 0 : 10092;      /* WSAVERNOTSUPPORTED for a version below 2 */
}
static WINAPI int WSACleanup(void) { return 0; }
static WINAPI int WSAGetLastError(void) { return (int)*win32_last_error(); }
static WINAPI void WSASetLastError(int e) { *win32_last_error() = (uint32_t)e; }
static WINAPI int gethostname_(char *buf, int n) {
    char h[256] = "gensokyo";
    FILE *f = fopen("/etc/hostname", "r");
    if (f) { if (fgets(h, sizeof h, f)) h[strcspn(h, "\r\n")] = 0; fclose(f); }
    if (!buf || n <= (int)strlen(h)) { *win32_last_error() = 10014; return -1; }
    strcpy(buf, h);
    return 0;
}
static WINAPI uint16_t htons_(uint16_t v) { return (uint16_t)(v << 8 | v >> 8); }
static WINAPI uint32_t htonl_(uint32_t v) { return __builtin_bswap32(v); }

/* ---------------------------------------------------------------- crypt32 */

/* There is no system certificate store: opening one fails as for a store that does not exist, and the calls on a store answer as for an empty one
 * (CRYPT_E_NOT_FOUND). libcrypto uses them only for its "org.openssl.winstore:" store. */
#define CRYPT_E_NOT_FOUND 0x80092004u
static WINAPI void *CertOpenSystemStoreA(void *prov, const char *name) { *win32_last_error() = 2; return NULL; }     /* ERROR_FILE_NOT_FOUND */
static WINAPI void *CertOpenSystemStoreW(void *prov, const wch *name) { *win32_last_error() = 2; return NULL; }
static WINAPI void *CertOpenStore(const char *provider, uint32_t enc, void *prov, uint32_t flags, const void *para) {
    *win32_last_error() = 2;
    return NULL;
}
static WINAPI int CertCloseStore(void *store, uint32_t flags) { return 1; }
static WINAPI void *CertFindCertificateInStore(void *store, uint32_t enc, uint32_t fflags, uint32_t type, const void *para, const void *prev) {
    *win32_last_error() = CRYPT_E_NOT_FOUND;
    return NULL;
}
static WINAPI void *CertEnumCertificatesInStore(void *store, const void *prev) { *win32_last_error() = CRYPT_E_NOT_FOUND; return NULL; }
static WINAPI int CertFreeCertificateContext(const void *ctx) { return 1; }

#define K(f) { #f, (void *)f }
const Win32Export user32_exports[] = {
    K(MessageBoxA), K(MessageBoxW), K(GetSystemMetrics), K(GetDesktopWindow), K(GetForegroundWindow),
    { NULL, NULL },
};
const Win32Export crypt32_exports[] = {
    K(CertOpenSystemStoreA), K(CertOpenSystemStoreW), K(CertOpenStore), K(CertCloseStore), K(CertFindCertificateInStore), K(CertEnumCertificatesInStore),
    K(CertFreeCertificateContext),
    { NULL, NULL },
};
const Win32Export ws2_32_exports[] = {
    K(WSAStartup), K(WSACleanup), K(WSAGetLastError), K(WSASetLastError), { "gethostname", (void *)gethostname_ },
    { "htons", (void *)htons_ }, { "ntohs", (void *)htons_ }, { "htonl", (void *)htonl_ }, { "ntohl", (void *)htonl_ },
    { NULL, NULL },
};
