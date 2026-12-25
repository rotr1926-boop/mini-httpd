#ifndef MINI_HTTPD_HTTP_H
#define MINI_HTTPD_HTTP_H

#include <stddef.h>
#include <stdint.h>
#include <time.h>

/* Parser limits. */
#define HTTP_MAX_REQUEST_LINE 8192
#define HTTP_MAX_HEADER_BYTES 16384
#define HTTP_MAX_HEADERS 100
#define HTTP_MAX_METHOD_LEN 32

typedef struct {
    const char *name;
    size_t name_len;
    const char *value;
    size_t value_len;
} http_header;

typedef struct {
    const char *method;
    size_t method_len;
    const char *target;
    size_t target_len;
    int minor; /* 0 = HTTP/1.0, 1 = HTTP/1.1 */
    http_header headers[HTTP_MAX_HEADERS];
    size_t header_count;
    int has_host;
    int has_content_length;
    int has_transfer_encoding;
    uint64_t content_length;
} http_request;

typedef enum {
    HTTP_PARSE_NEED_MORE = 0,
    HTTP_PARSE_OK,
    HTTP_PARSE_ERROR,
} http_parse_result;

/*
 * Parse one request head from buf[0..len). The buffer is not modified and the
 * resulting http_request points into it, so it stays valid only while buf is
 * unchanged. On HTTP_PARSE_OK, *consumed is the header block length (the
 * request body, if any, starts right after it). On HTTP_PARSE_ERROR,
 * *err_status holds the HTTP status code to send (400, 414, 431, 505).
 * The request target must be origin-form ("/..."). Header names are stored
 * with their original case; use http_find_header() for case-insensitive
 * lookup.
 */
http_parse_result http_parse_request(const char *buf, size_t len,
                                     http_request *req, size_t *consumed,
                                     int *err_status);

/* Case-insensitive header lookup (name must be lowercase). */
const http_header *http_find_header(const http_request *req, const char *name);

/* Comma-separated token list helpers (case-insensitive). */
int http_header_contains_token(const http_header *h, const char *token);

/* Keep-alive decision based on request version and Connection header. */
int http_request_wants_keepalive(const http_request *req);

/* Reason phrase for a status code ("OK", "Not Found", ...). */
const char *http_status_text(int status);

/* IMF-fixdate formatting; out must hold at least 30 bytes. */
void http_format_date(time_t t, char out[30]);

/*
 * Parse an HTTP-date in IMF-fixdate, obsolete RFC 850 or asctime format.
 * Returns 0 on success, -1 on failure.
 */
int http_parse_date(const char *s, size_t len, time_t *out);

/*
 * Evaluate If-None-Match against an entity-tag (etag must be the quoted form,
 * e.g. "\"abc\""). Uses weak comparison as required for public cache
 * validation. Supports "*" and comma-separated lists.
 */
int http_etag_matches(const char *value, size_t len, const char *etag);

typedef enum {
    RANGE_IGNORE = 0,      /* no usable single range: serve full 200 */
    RANGE_OK,              /* satisfiable single range */
    RANGE_UNSATISFIABLE,   /* valid unit, unsatisfiable: 416 */
} range_result;

/*
 * Parse a Range header for a representation of total bytes.
 * Only a single byte range is supported; multi-range requests are ignored
 * (RANGE_IGNORE -> 200). Syntactically invalid specs are ignored per RFC 9110.
 * Satisfiable ranges set *start and *end inclusive.
 */
range_result http_parse_range(const char *value, size_t len, uint64_t total,
                              uint64_t *start, uint64_t *end);

#endif /* MINI_HTTPD_HTTP_H */
