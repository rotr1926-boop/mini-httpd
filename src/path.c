#include "path.h"

#include <stdint.h>
#include <string.h>

static int hex_value(unsigned char c)
{
    if (c >= '0' && c <= '9') {
        return (int)(c - '0');
    }
    if (c >= 'a' && c <= 'f') {
        return (int)(c - 'a') + 10;
    }
    if (c >= 'A' && c <= 'F') {
        return (int)(c - 'A') + 10;
    }
    return -1;
}

path_status url_decode_path(const char *src, size_t src_len, char *out,
                            size_t out_cap, size_t *out_len)
{
    if (out_cap == 0) {
        return PATH_TOO_LONG;
    }

    size_t j = 0;
    for (size_t i = 0; i < src_len; i++) {
        unsigned char c = (unsigned char)src[i];
        unsigned char decoded;

        if (c == '%') {
            if (i + 2 >= src_len) {
                return PATH_BAD_REQUEST;
            }
            int hi = hex_value((unsigned char)src[i + 1]);
            int lo = hex_value((unsigned char)src[i + 2]);
            if (hi < 0 || lo < 0) {
                return PATH_BAD_REQUEST;
            }
            decoded = (unsigned char)((hi << 4) | lo);
            i += 2;

            /* Encoded separators are never legitimate here. */
            if (decoded == '/' || decoded == '\\' || decoded == 0) {
                return PATH_BAD_REQUEST;
            }
        } else {
            if (c == '\\') {
                return PATH_BAD_REQUEST;
            }
            decoded = c;
        }

        /* Reject control characters and DEL (encoded or raw). */
        if (decoded < 0x20 || decoded == 0x7f) {
            return PATH_BAD_REQUEST;
        }

        if (j + 1 >= out_cap) {
            return PATH_TOO_LONG;
        }
        out[j++] = (char)decoded;
    }

    out[j] = '\0';
    if (out_len != NULL) {
        *out_len = j;
    }
    return PATH_OK;
}

static int segment_is_dotdot(const char *s, size_t len)
{
    return len == 2 && s[0] == '.' && s[1] == '.';
}

static int segment_is_dot(const char *s, size_t len)
{
    return len == 1 && s[0] == '.';
}

path_status path_normalize(const char *decoded, char *out, size_t out_cap,
                           size_t *out_len, int *trailing_slash)
{
    if (out_cap < 2) {
        return PATH_TOO_LONG;
    }
    if (decoded == NULL || decoded[0] != '/') {
        return PATH_BAD_REQUEST;
    }

    size_t dlen = strlen(decoded);
    size_t olen = 1;
    out[0] = '/';

    /* Determine whether the input semantically ends with a directory slash. */
    int trailing = 0;
    if (dlen > 0 && decoded[dlen - 1] == '/') {
        trailing = 1;
    } else {
        /* Find the last non-empty segment. */
        size_t end = dlen;
        while (end > 0 && decoded[end - 1] == '/') {
            end--;
        }
        size_t start = end;
        while (start > 0 && decoded[start - 1] != '/') {
            start--;
        }
        size_t seg_len = end - start;
        if (seg_len == 0 || segment_is_dot(decoded + start, seg_len) ||
            segment_is_dotdot(decoded + start, seg_len)) {
            trailing = 1;
        }
    }

    size_t i = 0;
    while (i < dlen) {
        while (i < dlen && decoded[i] == '/') {
            i++;
        }
        size_t start = i;
        while (i < dlen && decoded[i] != '/') {
            i++;
        }
        size_t seg_len = i - start;
        if (seg_len == 0 || segment_is_dot(decoded + start, seg_len)) {
            continue;
        }
        if (segment_is_dotdot(decoded + start, seg_len)) {
            if (olen == 1) {
                return PATH_FORBIDDEN;
            }
            while (olen > 1 && out[olen - 1] != '/') {
                olen--;
            }
            if (olen > 1) {
                olen--;
            }
            continue;
        }

        size_t need = seg_len + (olen > 1 ? 1 : 0);
        if (olen + need + 1 > out_cap) {
            return PATH_TOO_LONG;
        }
        if (olen > 1) {
            out[olen++] = '/';
        }
        memcpy(out + olen, decoded + start, seg_len);
        olen += seg_len;
    }

    out[olen] = '\0';
    if (out_len != NULL) {
        *out_len = olen;
    }
    if (trailing_slash != NULL) {
        *trailing_slash = trailing;
    }
    return PATH_OK;
}

path_status path_sanitize(const char *target, size_t target_len, char *out,
                          size_t out_cap, size_t *out_len,
                          int *trailing_slash)
{
    if (target == NULL || target_len == 0 || target[0] != '/') {
        return PATH_BAD_REQUEST;
    }

    size_t raw_len = target_len;
    for (size_t i = 0; i < target_len; i++) {
        if (target[i] == '#') {
            return PATH_BAD_REQUEST;
        }
        if (target[i] == '?') {
            raw_len = i;
            break;
        }
    }
    if (raw_len == 0) {
        return PATH_BAD_REQUEST;
    }
    if (raw_len > PATH_MAX_RAW_TARGET) {
        return PATH_TOO_LONG;
    }

    char decoded[PATH_MAX_RAW_TARGET + 1];
    size_t decoded_len = 0;
    path_status st = url_decode_path(target, raw_len, decoded, sizeof(decoded),
                                     &decoded_len);
    if (st != PATH_OK) {
        return st;
    }
    if (decoded_len == 0 || decoded[0] != '/') {
        return PATH_BAD_REQUEST;
    }
    return path_normalize(decoded, out, out_cap, out_len, trailing_slash);
}
