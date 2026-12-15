/*
 * What the files of libhttp share and do not export: the check of a request's header lines (client.c), which the WebSocket
 * handshake (ws.c) applies to the lines its caller adds.
 */
#ifndef LIBHTTP_INT_H
#define LIBHTTP_INT_H

/* every line "name: value\r\n" with a token name and a value without CR, LF or NUL; no empty line */
int http_fields_ok(const char *s);

#endif
