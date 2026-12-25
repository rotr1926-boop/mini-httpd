#ifndef MINI_HTTPD_PATH_H
#define MINI_HTTPD_PATH_H

#include <stddef.h>

/* Maximum accepted raw request-target length (excluding query checks). */
#define PATH_MAX_RAW_TARGET 8192

typedef enum {
    PATH_OK = 0,
    PATH_BAD_REQUEST,  /* malformed encoding, NUL, control char, backslash */
    PATH_FORBIDDEN,    /* path escapes the document root */
    PATH_TOO_LONG,     /* does not fit in the output buffer */
} path_status;

/*
 * Percent-decode a URL path into out (NUL-terminated).
 * Rejects:
 *   - malformed "%" escapes
 *   - "%00" (NUL) and any encoded control character
 *   - encoded separators: "%2f"/"%2F" and "%5c"/"%5C"
 *   - raw backslashes, raw control characters and DEL
 * out_cap includes space for the terminating NUL.
 */
path_status url_decode_path(const char *src, size_t src_len, char *out,
                            size_t out_cap, size_t *out_len);

/*
 * Normalize an already-decoded absolute path:
 *   - must start with '/'
 *   - collapses duplicate slashes and resolves "." and ".."
 *   - any ".." that would climb above "/" yields PATH_FORBIDDEN
 *   - output never has a trailing slash except for "/" itself
 * trailing_slash is set to 1 when the input ended in '/', "/." or "/..".
 */
path_status path_normalize(const char *decoded, char *out, size_t out_cap,
                           size_t *out_len, int *trailing_slash);

/*
 * Full pipeline for a raw request-target (origin-form):
 * strip query string, reject '#' fragments, percent-decode, normalize.
 * The raw target (before '?') must not exceed PATH_MAX_RAW_TARGET bytes
 * and must start with '/'.
 */
path_status path_sanitize(const char *target, size_t target_len, char *out,
                          size_t out_cap, size_t *out_len,
                          int *trailing_slash);

#endif /* MINI_HTTPD_PATH_H */
