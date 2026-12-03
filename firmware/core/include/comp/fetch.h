/* Fetching documents by URL for the browser and the feed reader: gemini://, gopher://, http:// and
 * https://. Non-blocking: fetch_start(), then fetch_poll() until it is no longer FETCH_BUSY. The body
 * lands in the caller's buffer; Gopher menus are converted to gemtext, so everything that reaches the
 * screen is gemtext or plain text. */
#ifndef COMP_FETCH_H
#define COMP_FETCH_H

#include <stdbool.h>
#include <stddef.h>

#include "comp/stream.h"

#define URL_MAX 1024

typedef struct {
    char scheme[8];
    char host[96];
    int port;
    char path[URL_MAX];        /* from the first '/', including any query; gopher: type + selector */
} url_t;

bool url_parse(const char *s, url_t *u);
/* resolves a link found on page base (absolute, //host, /path, relative, ?query) */
void url_resolve(const char *base, const char *link, char *out, size_t n);
void url_encode(const char *s, char *out, size_t n);   /* percent-encodes for a Gemini query */

typedef enum {
    FETCH_IDLE, FETCH_BUSY, FETCH_DONE, FETCH_INPUT, FETCH_REDIRECT, FETCH_ERROR
} fetch_status_t;

typedef struct {
    stream_t *s;               /* the caller's stream slot (TLS-capable for gemini:/https:) */
    char *body;                /* caller's buffer */
    size_t cap, len;
    bool truncated;
    fetch_status_t st;
    char url[URL_MAX];
    char mime[64];             /* "text/gemini", "text/plain", "text/html", ... */
    char meta[URL_MAX];        /* the redirect target, the input prompt, or the error text */
    bool sensitive;            /* gemini 11: the input is a password */
    /* internal */
    int phase, gopher_type;
    int http_status;
    long content_len, chunk_left;
    bool chunked, header_done;
    char line[URL_MAX + 64];
    int line_len;
} fetch_t;

void fetch_start(fetch_t *f, const char *url);
fetch_status_t fetch_poll(fetch_t *f);
void fetch_cancel(fetch_t *f);

/* converts HTML to gemtext in place: headings, paragraphs, list items and links survive */
size_t html_to_gemtext(char *buf, size_t len, size_t cap, const char *base_url);

#endif
