#include "http.h"

#include <stdio.h>
#include <string.h>
#include <strings.h>

static int is_tchar(unsigned char c)
{
    if ((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') ||
        (c >= 'A' && c <= 'Z')) {
        return 1;
    }
    switch (c) {
    case '!': case '#': case '$': case '%': case '&': case '\'':
    case '*': case '+': case '-': case '.': case '^': case '_':
    case '`': case '|': case '~':
        return 1;
    default:
        return 0;
    }
}

static int is_ows(unsigned char c)
{
    return c == ' ' || c == '\t';
}

const char *http_status_text(int status)
{
    switch (status) {
    case 200: return "OK";
    case 206: return "Partial Content";
    case 301: return "Moved Permanently";
    case 304: return "Not Modified";
    case 400: return "Bad Request";
    case 403: return "Forbidden";
    case 404: return "Not Found";
    case 405: return "Method Not Allowed";
    case 408: return "Request Timeout";
    case 413: return "Content Too Large";
    case 414: return "URI Too Long";
    case 416: return "Range Not Satisfiable";
    case 431: return "Request Header Fields Too Large";
    case 500: return "Internal Server Error";
    case 501: return "Not Implemented";
    case 503: return "Service Unavailable";
    case 505: return "HTTP Version Not Supported";
    default: return "Unknown";
    }
}

/* ------------------------------------------------------------------------- */
/* Request parsing                                                           */
/* ------------------------------------------------------------------------- */

static int parse_version(const char *s, size_t len, int *minor, int *status)
{
    if (len == 8 && memcmp(s, "HTTP/1.1", 8) == 0) {
        *minor = 1;
        return 0;
    }
    if (len == 8 && memcmp(s, "HTTP/1.0", 8) == 0) {
        *minor = 0;
        return 0;
    }
    /* Recognize syntactically valid but unsupported HTTP/x.y versions. */
    if (len >= 6 && memcmp(s, "HTTP/", 5) == 0) {
        size_t i = 5;
        size_t digits1 = 0;
        while (i < len && s[i] >= '0' && s[i] <= '9') {
            i++;
            digits1++;
        }
        if (digits1 > 0 && i < len && s[i] == '.') {
            i++;
            size_t digits2 = 0;
            while (i < len && s[i] >= '0' && s[i] <= '9') {
                i++;
                digits2++;
            }
            if (digits2 > 0 && i == len) {
                *status = 505;
                return -1;
            }
        }
    }
    *status = 400;
    return -1;
}

static int parse_content_length(const char *s, size_t len, uint64_t *out)
{
    if (len == 0) {
        return -1;
    }
    uint64_t v = 0;
    for (size_t i = 0; i < len; i++) {
        if (s[i] < '0' || s[i] > '9') {
            return -1;
        }
        unsigned d = (unsigned)(s[i] - '0');
        if (v > (UINT64_MAX - d) / 10) {
            return -1;
        }
        v = v * 10 + d;
    }
    *out = v;
    return 0;
}

http_parse_result http_parse_request(const char *buf, size_t len,
                                     http_request *req, size_t *consumed,
                                     int *err_status)
{
    *err_status = 400;
    memset(req, 0, sizeof(*req));

    size_t first_end = SIZE_MAX;
    size_t header_end = SIZE_MAX;
    size_t start = 0;
    size_t header_lines = 0;
    size_t i = 0;

    while (i < len) {
        unsigned char c = (unsigned char)buf[i];
        if (c == '\n') {
            /* LF not preceded by CR. */
            *err_status = 400;
            return HTTP_PARSE_ERROR;
        }
        if (c == '\r') {
            if (i + 1 >= len) {
                break; /* need one more byte to see LF */
            }
            if (buf[i + 1] != '\n') {
                *err_status = 400;
                return HTTP_PARSE_ERROR;
            }
            size_t line_len = i - start;
            if (first_end == SIZE_MAX) {
                if (line_len > HTTP_MAX_REQUEST_LINE) {
                    *err_status = 414;
                    return HTTP_PARSE_ERROR;
                }
                if (line_len == 0) {
                    *err_status = 400;
                    return HTTP_PARSE_ERROR;
                }
                first_end = i;
            } else if (line_len == 0) {
                header_end = i + 2;
                break;
            } else {
                header_lines++;
                if (header_lines > HTTP_MAX_HEADERS) {
                    *err_status = 431;
                    return HTTP_PARSE_ERROR;
                }
            }
            start = i + 2;
            i += 2;
            continue;
        }
        if (c == '\0') {
            *err_status = 400;
            return HTTP_PARSE_ERROR;
        }
        i++;
    }

    if (header_end == SIZE_MAX) {
        if (first_end == SIZE_MAX) {
            if (len > HTTP_MAX_REQUEST_LINE + 2) {
                *err_status = 414;
                return HTTP_PARSE_ERROR;
            }
        } else if (len > HTTP_MAX_HEADER_BYTES) {
            *err_status = 431;
            return HTTP_PARSE_ERROR;
        }
        return HTTP_PARSE_NEED_MORE;
    }
    if (header_end > HTTP_MAX_HEADER_BYTES) {
        *err_status = 431;
        return HTTP_PARSE_ERROR;
    }

    /* ---- Request line ---- */
    size_t line_len = first_end;
    size_t sp1 = SIZE_MAX;
    for (size_t k = 0; k < line_len; k++) {
        if (buf[k] == ' ') {
            sp1 = k;
            break;
        }
    }
    if (sp1 == SIZE_MAX || sp1 == 0 || sp1 > HTTP_MAX_METHOD_LEN) {
        *err_status = 400;
        return HTTP_PARSE_ERROR;
    }
    for (size_t k = 0; k < sp1; k++) {
        if (!is_tchar((unsigned char)buf[k])) {
            *err_status = 400;
            return HTTP_PARSE_ERROR;
        }
    }
    size_t sp2 = SIZE_MAX;
    for (size_t k = sp1 + 1; k < line_len; k++) {
        if (buf[k] == ' ') {
            sp2 = k;
            break;
        }
    }
    if (sp2 == SIZE_MAX || sp2 == sp1 + 1) {
        *err_status = 400;
        return HTTP_PARSE_ERROR;
    }
    size_t target_len = sp2 - (sp1 + 1);
    const char *target = buf + sp1 + 1;
    for (size_t k = 0; k < target_len; k++) {
        unsigned char c = (unsigned char)target[k];
        if (c <= 0x20 || c >= 0x7f) {
            *err_status = 400;
            return HTTP_PARSE_ERROR;
        }
    }
    int ver_status = 400;
    int minor = 0;
    if (parse_version(buf + sp2 + 1, line_len - (sp2 + 1), &minor,
                      &ver_status) != 0) {
        *err_status = ver_status;
        return HTTP_PARSE_ERROR;
    }

    req->method = buf;
    req->method_len = sp1;
    req->target = target;
    req->target_len = target_len;
    req->minor = minor;

    /* ---- Header fields ---- */
    size_t p = first_end + 2;
    while (p < header_end - 2) {
        size_t line_start = p;
        size_t crlf = SIZE_MAX;
        for (size_t k = p; k + 1 < header_end; k++) {
            if (buf[k] == '\r' && buf[k + 1] == '\n') {
                crlf = k;
                break;
            }
        }
        if (crlf == SIZE_MAX) {
            *err_status = 400;
            return HTTP_PARSE_ERROR;
        }
        p = crlf + 2;

        size_t hlen = crlf - line_start;
        const char *line = buf + line_start;
        size_t colon = SIZE_MAX;
        for (size_t k = 0; k < hlen; k++) {
            if (line[k] == ':') {
                colon = k;
                break;
            }
        }
        if (colon == SIZE_MAX || colon == 0) {
            *err_status = 400;
            return HTTP_PARSE_ERROR;
        }
        /* No whitespace allowed between field name and colon. */
        for (size_t k = 0; k < colon; k++) {
            if (!is_tchar((unsigned char)line[k])) {
                *err_status = 400;
                return HTTP_PARSE_ERROR;
            }
        }
        size_t vs = colon + 1;
        size_t ve = hlen;
        while (vs < ve && is_ows((unsigned char)line[vs])) {
            vs++;
        }
        while (ve > vs && is_ows((unsigned char)line[ve - 1])) {
            ve--;
        }
        for (size_t k = vs; k < ve; k++) {
            unsigned char c = (unsigned char)line[k];
            if ((c < 0x20 && c != '\t') || c == 0x7f) {
                *err_status = 400;
                return HTTP_PARSE_ERROR;
            }
        }
        if (req->header_count >= HTTP_MAX_HEADERS) {
            *err_status = 431;
            return HTTP_PARSE_ERROR;
        }

        http_header *h = &req->headers[req->header_count++];
        h->name = line;
        h->name_len = colon;
        h->value = line + vs;
        h->value_len = ve - vs;

        int is_host = (colon == 4 && strncasecmp(line, "Host", 4) == 0);
        int is_cl = (colon == 14 &&
                     strncasecmp(line, "Content-Length", 14) == 0);
        int is_te = (colon == 17 &&
                     strncasecmp(line, "Transfer-Encoding", 17) == 0);

        if (is_host) {
            if (req->has_host) {
                *err_status = 400;
                return HTTP_PARSE_ERROR;
            }
            if (h->value_len == 0 || h->value_len > 255) {
                *err_status = 400;
                return HTTP_PARSE_ERROR;
            }
            for (size_t k = 0; k < h->value_len; k++) {
                unsigned char c = (unsigned char)h->value[k];
                if (c <= 0x20 || c == 0x7f || c == '/' || c == '\\' ||
                    c == '?' || c == '#') {
                    *err_status = 400;
                    return HTTP_PARSE_ERROR;
                }
            }
            req->has_host = 1;
        } else if (is_cl) {
            if (req->has_content_length) {
                *err_status = 400;
                return HTTP_PARSE_ERROR;
            }
            if (parse_content_length(h->value, h->value_len,
                                     &req->content_length) != 0) {
                *err_status = 400;
                return HTTP_PARSE_ERROR;
            }
            req->has_content_length = 1;
        } else if (is_te) {
            req->has_transfer_encoding = 1;
        }
    }

    if (req->minor == 1 && !req->has_host) {
        *err_status = 400;
        return HTTP_PARSE_ERROR;
    }
    if (req->has_transfer_encoding && req->has_content_length) {
        /* Reject ambiguous framing outright. */
        *err_status = 400;
        return HTTP_PARSE_ERROR;
    }

    *consumed = header_end;
    *err_status = 0;
    return HTTP_PARSE_OK;
}

const http_header *http_find_header(const http_request *req, const char *name)
{
    size_t nlen = strlen(name);
    for (size_t i = 0; i < req->header_count; i++) {
        const http_header *h = &req->headers[i];
        if (h->name_len == nlen &&
            strncasecmp(h->name, name, nlen) == 0) {
            return h;
        }
    }
    return NULL;
}

int http_header_contains_token(const http_header *h, const char *token)
{
    if (h == NULL) {
        return 0;
    }
    size_t tlen = strlen(token);
    const char *p = h->value;
    const char *end = h->value + h->value_len;

    while (p < end) {
        while (p < end && (*p == ' ' || *p == '\t' || *p == ',')) {
            p++;
        }
        const char *tok_start = p;
        while (p < end && *p != ',') {
            p++;
        }
        const char *tok_end = p;
        while (tok_end > tok_start &&
               (tok_end[-1] == ' ' || tok_end[-1] == '\t')) {
            tok_end--;
        }
        if ((size_t)(tok_end - tok_start) == tlen &&
            strncasecmp(tok_start, token, tlen) == 0) {
            return 1;
        }
    }
    return 0;
}

int http_request_wants_keepalive(const http_request *req)
{
    int has_close = 0;
    int has_keepalive = 0;
    for (size_t i = 0; i < req->header_count; i++) {
        const http_header *h = &req->headers[i];
        if (h->name_len == 10 && strncasecmp(h->name, "Connection", 10) == 0) {
            if (http_header_contains_token(h, "close")) {
                has_close = 1;
            }
            if (http_header_contains_token(h, "keep-alive")) {
                has_keepalive = 1;
            }
        }
    }
    if (req->minor == 1) {
        return !has_close;
    }
    return has_keepalive && !has_close;
}

/* ------------------------------------------------------------------------- */
/* Dates                                                                     */
/* ------------------------------------------------------------------------- */

static const char *const DAY_NAMES[7] = {
    "Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"
};

static const char *const MONTH_NAMES[12] = {
    "Jan", "Feb", "Mar", "Apr", "May", "Jun",
    "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"
};

void http_format_date(time_t t, char out[30])
{
    struct tm tm;
    if (gmtime_r(&t, &tm) == NULL) {
        snprintf(out, 30, "Thu, 01 Jan 1970 00:00:00 GMT");
        return;
    }
    char tmp[64];
    int n = snprintf(tmp, sizeof(tmp), "%s, %02d %s %04d %02d:%02d:%02d GMT",
                     DAY_NAMES[tm.tm_wday], tm.tm_mday, MONTH_NAMES[tm.tm_mon],
                     tm.tm_year + 1900, tm.tm_hour, tm.tm_min, tm.tm_sec);
    if (n < 0) {
        n = 0;
    }
    if (n > 29) {
        n = 29;
    }
    memcpy(out, tmp, (size_t)n);
    out[n] = '\0';
}

static int month_index(const char *s)
{
    for (int i = 0; i < 12; i++) {
        if (strncasecmp(s, MONTH_NAMES[i], 3) == 0) {
            return i;
        }
    }
    return -1;
}

static int parse_digits(const char *s, size_t n, int *out)
{
    int v = 0;
    for (size_t i = 0; i < n; i++) {
        if (s[i] < '0' || s[i] > '9') {
            return -1;
        }
        v = v * 10 + (s[i] - '0');
    }
    *out = v;
    return 0;
}

static int alpha_n(const char *s, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        char c = s[i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'))) {
            return 0;
        }
    }
    return 1;
}

static int days_in_month(int year, int mon)
{
    static const int dim[12] = { 31, 28, 31, 30, 31, 30,
                                 31, 31, 30, 31, 30, 31 };
    if (mon == 1) {
        int leap = (year % 4 == 0 && year % 100 != 0) || (year % 400 == 0);
        return 28 + leap;
    }
    return dim[mon];
}

static int finish_date(int year, int mon, int day, int hh, int mm, int ss,
                       time_t *out)
{
    if (mon < 0 || mon > 11 || day < 1 || day > days_in_month(year, mon) ||
        hh < 0 || hh > 23 || mm < 0 || mm > 59 || ss < 0 || ss > 60 ||
        year < 1970 || year > 9999) {
        return -1;
    }
    struct tm tm;
    memset(&tm, 0, sizeof(tm));
    tm.tm_year = year - 1900;
    tm.tm_mon = mon;
    tm.tm_mday = day;
    tm.tm_hour = hh;
    tm.tm_min = mm;
    tm.tm_sec = ss;
    tm.tm_isdst = 0;
    time_t t = timegm(&tm);
    if (t == (time_t)-1) {
        return -1;
    }
    *out = t;
    return 0;
}

static int parse_imf(const char *s, size_t len, time_t *out)
{
    /* "Sun, 06 Nov 1994 08:49:37 GMT" */
    if (len != 29) {
        return -1;
    }
    if (!alpha_n(s, 3) || s[3] != ',' || s[4] != ' ' || s[7] != ' ' ||
        s[11] != ' ' || s[16] != ' ' || s[19] != ':' || s[22] != ':' ||
        s[25] != ' ' || memcmp(s + 26, "GMT", 3) != 0) {
        return -1;
    }
    int day, year, hh, mm, ss;
    if (parse_digits(s + 5, 2, &day) != 0 ||
        parse_digits(s + 12, 4, &year) != 0 ||
        parse_digits(s + 17, 2, &hh) != 0 ||
        parse_digits(s + 20, 2, &mm) != 0 ||
        parse_digits(s + 23, 2, &ss) != 0) {
        return -1;
    }
    int mon = month_index(s + 8);
    return finish_date(year, mon, day, hh, mm, ss, out);
}

static int parse_rfc850(const char *s, size_t len, time_t *out)
{
    /* "Sunday, 06-Nov-94 08:49:37 GMT" */
    size_t i = 0;
    while (i < len && s[i] != ',') {
        i++;
    }
    if (i < 3 || i >= len || !alpha_n(s, i)) {
        return -1;
    }
    /* Need ", DD-Mon-YY HH:MM:SS GMT" = 23 bytes after the comma. */
    if (len - i != 24 || s[i + 1] != ' ' || s[i + 4] != '-' ||
        s[i + 8] != '-' || s[i + 11] != ' ' || s[i + 14] != ':' ||
        s[i + 17] != ':' || s[i + 20] != ' ' ||
        memcmp(s + i + 21, "GMT", 3) != 0) {
        return -1;
    }
    int day, yy, hh, mm, ss;
    if (parse_digits(s + i + 2, 2, &day) != 0 ||
        parse_digits(s + i + 9, 2, &yy) != 0 ||
        parse_digits(s + i + 12, 2, &hh) != 0 ||
        parse_digits(s + i + 15, 2, &mm) != 0 ||
        parse_digits(s + i + 18, 2, &ss) != 0) {
        return -1;
    }
    int mon = month_index(s + i + 5);
    int year = (yy < 70) ? 2000 + yy : 1900 + yy;
    return finish_date(year, mon, day, hh, mm, ss, out);
}

static int parse_asctime(const char *s, size_t len, time_t *out)
{
    /* "Sun Nov  6 08:49:37 1994" */
    if (len != 24) {
        return -1;
    }
    if (!alpha_n(s, 3) || s[3] != ' ' || s[7] != ' ' || s[10] != ' ' ||
        s[13] != ':' || s[16] != ':' || s[19] != ' ') {
        return -1;
    }
    int mon = month_index(s + 4);
    int day, hh, mm, ss, year;
    if (s[8] == ' ') {
        if (parse_digits(s + 9, 1, &day) != 0) {
            return -1;
        }
    } else {
        if (parse_digits(s + 8, 2, &day) != 0) {
            return -1;
        }
    }
    if (parse_digits(s + 11, 2, &hh) != 0 ||
        parse_digits(s + 14, 2, &mm) != 0 ||
        parse_digits(s + 17, 2, &ss) != 0 ||
        parse_digits(s + 20, 4, &year) != 0) {
        return -1;
    }
    return finish_date(year, mon, day, hh, mm, ss, out);
}

int http_parse_date(const char *s, size_t len, time_t *out)
{
    if (s == NULL || out == NULL) {
        return -1;
    }
    if (parse_imf(s, len, out) == 0) {
        return 0;
    }
    if (parse_rfc850(s, len, out) == 0) {
        return 0;
    }
    if (parse_asctime(s, len, out) == 0) {
        return 0;
    }
    return -1;
}

/* ------------------------------------------------------------------------- */
/* Entity-tag comparison                                                     */
/* ------------------------------------------------------------------------- */

int http_etag_matches(const char *value, size_t len, const char *etag)
{
    if (value == NULL || etag == NULL) {
        return 0;
    }
    size_t etag_len = strlen(etag);
    const char *p = value;
    const char *end = value + len;

    while (p < end) {
        while (p < end && (*p == ' ' || *p == '\t' || *p == ',')) {
            p++;
        }
        if (p >= end) {
            break;
        }
        if (*p == '*') {
            return 1;
        }
        const char *item_start = p;
        if ((size_t)(end - p) >= 2 && (p[0] == 'W' || p[0] == 'w') &&
            p[1] == '/') {
            p += 2;
        }
        item_start = p;
        if (p < end && *p == '"') {
            p++;
            while (p < end && *p != '"') {
                p++;
            }
            if (p < end) {
                p++; /* include closing quote */
            }
        } else {
            while (p < end && *p != ',') {
                p++;
            }
            while (p > item_start && (p[-1] == ' ' || p[-1] == '\t')) {
                p--;
            }
        }
        size_t item_len = (size_t)(p - item_start);
        if (item_len == etag_len && memcmp(item_start, etag, etag_len) == 0) {
            return 1;
        }
        while (p < end && *p != ',') {
            p++;
        }
    }
    return 0;
}

/* ------------------------------------------------------------------------- */
/* Range parsing                                                             */
/* ------------------------------------------------------------------------- */

static int parse_u64(const char *s, size_t len, uint64_t *out)
{
    if (len == 0) {
        return 0;
    }
    uint64_t v = 0;
    for (size_t i = 0; i < len; i++) {
        if (s[i] < '0' || s[i] > '9') {
            return 0;
        }
        uint64_t d = (uint64_t)(s[i] - '0');
        if (v > (UINT64_MAX - d) / 10) {
            return 0;
        }
        v = v * 10 + d;
    }
    *out = v;
    return 1;
}

range_result http_parse_range(const char *value, size_t len, uint64_t total,
                              uint64_t *start, uint64_t *end)
{
    if (value == NULL || len < 6 || strncasecmp(value, "bytes=", 6) != 0) {
        return RANGE_IGNORE;
    }
    const char *p = value + 6;
    const char *e = value + len;
    while (p < e && (*p == ' ' || *p == '\t')) {
        p++;
    }
    while (e > p && (e[-1] == ' ' || e[-1] == '\t')) {
        e--;
    }
    if (p >= e) {
        return RANGE_IGNORE;
    }
    /* Multi-range or malformed list: ignore Range entirely. */
    if (memchr(p, ',', (size_t)(e - p)) != NULL) {
        return RANGE_IGNORE;
    }

    if (*p == '-') {
        uint64_t suffix = 0;
        if (!parse_u64(p + 1, (size_t)(e - (p + 1)), &suffix)) {
            return RANGE_IGNORE;
        }
        if (suffix == 0 || total == 0) {
            return RANGE_UNSATISFIABLE;
        }
        uint64_t s = (suffix >= total) ? 0 : total - suffix;
        *start = s;
        *end = total - 1;
        return RANGE_OK;
    }

    const char *dash = memchr(p, '-', (size_t)(e - p));
    if (dash == NULL) {
        return RANGE_IGNORE;
    }
    uint64_t s = 0;
    if (!parse_u64(p, (size_t)(dash - p), &s)) {
        return RANGE_IGNORE;
    }
    if (dash + 1 == e) {
        if (total == 0 || s >= total) {
            return RANGE_UNSATISFIABLE;
        }
        *start = s;
        *end = total - 1;
        return RANGE_OK;
    }
    uint64_t last = 0;
    if (!parse_u64(dash + 1, (size_t)(e - (dash + 1)), &last)) {
        return RANGE_IGNORE;
    }
    if (last < s) {
        return RANGE_IGNORE;
    }
    if (total == 0 || s >= total) {
        return RANGE_UNSATISFIABLE;
    }
    *start = s;
    *end = (last >= total) ? total - 1 : last;
    return RANGE_OK;
}
