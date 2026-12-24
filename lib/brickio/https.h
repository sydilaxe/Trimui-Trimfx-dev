/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef BRICKIO_HTTPS_H
#define BRICKIO_HTTPS_H
/* HTTP/1.1 and HTTPS (Mbed TLS, tools/app/mbedtls.mk), blocking: redirects, chunked bodies, connections kept open, reads
 * that can be called off. For appupdate.c's releases and for RadioScan's streams.
 *
 * The server's certificate is always checked, and nothing goes from https to http, unless the connection is opened as
 * `lenient`: that is for a radio station, never for anything that is run or trusted. */
#include <stddef.h>

struct TlsSession;

/* what the caller wants of a connection, set before http_open: all 0 is the usual */
typedef struct {
    int lenient;             /* HTTPS without certificates to check it by, redirects away from it, a URL with no http:// */
    int icy;                 /* ask for Shoutcast / Icecast's titles in the stream */
    volatile int *abort_flag; /* reads give up (-1) once *abort_flag isn't abort_value */
    int abort_value;
} HttpOpt;

typedef struct {
    HttpOpt opt;
    int fd;
    struct TlsSession *tls;  /* NULL: plain HTTP */
    int status;
    long content_length;     /* -1: the server didn't say */
    char content_type[128], location[4096]; /* (GitHub's signed links run to ~1000 characters) */
    int icy_metaint, icy_br;
    char icy_name[128];
    /* its own */
    int chunked, eof, cut, keep, reusable;
    long chunk_left;         /* bytes left in the chunk, -1: its header comes next */
    long body_left;          /* the body's bytes still to come, -1: to the end of the connection */
    char buf[8192];
    int buf_len, buf_pos;
} HttpConn;

/* a connection kept open between requests to the same server, so HTTPS doesn't shake hands for each */
typedef struct {
    int fd;
    struct TlsSession *tls;
    char host[256];
    int port, secure, lenient;
} HttpKeep;

/* Once, before the first https://. agent: the User-Agent, "HI5/0.9.0 (TrimUI Brick)" (kept, not copied).
 * The certificates come from a PEM file, or from memory (pem_len counts its closing 0). 0, or -1: no HTTPS. */
int https_init(const char *agent, const char *ca_file);
int https_init_mem(const char *agent, const unsigned char *pem, size_t pem_len);
int https_ca_count(void);

/* c: all 0 but for c->opt. Up to 5 redirects. 0: a 2xx answer, then http_read and http_close; -1: err says why */
int http_open(HttpConn *c, const char *url, char *err, size_t errlen);
/* up to n bytes of the body: how many, 0 at its end, -1 on an error, 15 s of silence, the abort, or a body that ends before
 * the server said it would (lenient: 0) */
int http_read(HttpConn *c, void *dst, int n);
/* the rest of the body, malloc'd, with a 0 after it: its length, or -1. *broken: it was cut short */
long http_read_all(HttpConn *c, char **out, long max_bytes, int *broken);
void http_close(HttpConn *c);

/* the same through k: on its open connection if that is to the same server (and once more on a new one if the server had
 * closed it). http_done, in place of http_close, gives the connection back */
void http_keep_init(HttpKeep *k);
int http_open_keep(HttpConn *c, HttpKeep *k, const char *url, char *err, size_t errlen);
void http_done(HttpConn *c, HttpKeep *k);
void http_keep_close(HttpKeep *k);

/* a whole small body (opt NULL: the usual), as http_read_all, but one cut short is an error unless it is lenient */
long http_fetch(const char *url, const HttpOpt *opt, char **out, long max_bytes, char *err, size_t errlen);
void url_encode(const char *s, char *dst, size_t n);

#endif
