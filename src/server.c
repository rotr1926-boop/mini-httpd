#include "server.h"

#include "http.h"
#include "mime.h"
#include "path.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/sendfile.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#define READ_CHUNK 16384u
#define READ_PAUSE 65536u       /* stop reading while this much is buffered */
#define MAX_IN_BUF 262144u
#define MAX_BODY 1048576u       /* request bodies are drained, up to this size */
#define WRITE_TIMEOUT_MS 30000
#define BODY_TIMEOUT_MS 30000
#define DRAIN_TIMEOUT_MS 5000
#define MAX_EPOLL_EVENTS 128
#define MAX_PATH_COMPONENT 255

/* ------------------------------------------------------------------------- */
/* Small helpers                                                             */
/* ------------------------------------------------------------------------- */

static int64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + (int64_t)(ts.tv_nsec / 1000000);
}

static int64_t secs_to_ms(double s)
{
    return (int64_t)(s * 1000.0 + 0.5);
}

static int name_equals(const http_header *h, const char *lower_name)
{
    size_t n = strlen(lower_name);
    return h->name_len == n && strncasecmp(h->name, lower_name, n) == 0;
}

/* ------------------------------------------------------------------------- */
/* Data structures                                                           */
/* ------------------------------------------------------------------------- */

enum io_kind {
    IO_LISTENER = 1,
    IO_CONN,
    IO_WAKE,
};

typedef struct {
    int kind;
} io_tag;

enum conn_state {
    CS_HEADER = 0,      /* waiting for / parsing a request head */
    CS_BODY_DISCARD,    /* draining a declared request body */
    CS_WRITING,         /* sending a response */
};

typedef struct conn {
    io_tag tag; /* must remain first */
    int fd;
    struct worker *w;
    int state;

    char *in;
    size_t in_len;
    size_t in_cap;

    char *out;
    size_t out_len;
    size_t out_sent;
    size_t out_cap;

    int file_fd;
    off_t file_off;
    size_t file_rem;

    int req_keepalive;
    int req_is_head;
    int skip_body;
    int keep_alive;   /* persist connection after current response? */
    int read_eof;
    int header_started;
    int want_write;
    int oom;
    uint32_t epoll_events;

    int64_t header_deadline;
    int64_t write_deadline;
    int64_t body_deadline;
    int64_t last_ms;
    int64_t drain_deadline;

    size_t body_rem;

    int log_status;
    size_t log_bytes;
    int log_minor;
    char log_method[HTTP_MAX_METHOD_LEN + 1];
    char log_target[256];
    char peer[80];

    struct conn *next;
    struct conn *prev;
} conn;

typedef struct worker {
    struct server *srv;
    int idx;
    io_tag tag_listener;
    io_tag tag_wake;
    int epfd;
    int listen_fd;
    int wake_fd;
    conn *conns;
    size_t conn_count;
    pthread_t thread;
    int thread_started;
    int64_t next_timeout_ms;
} worker;

struct server {
    server_config cfg;
    char *bind_host;
    char *root;
    char *index_name;
    int docroot_fd;
    int64_t keepalive_ms;
    int64_t header_ms;
    int64_t write_timeout_ms;
    atomic_bool stop;
    atomic_int total_conns;
    pthread_mutex_t log_mutex;
    worker *workers;
    int nworkers;
};

static void log_verbose(server *srv, const char *fmt, ...)
{
    if (!srv->cfg.verbose) {
        return;
    }
    char msg[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    pthread_mutex_lock(&srv->log_mutex);
    fputs(msg, stderr);
    fflush(stderr);
    pthread_mutex_unlock(&srv->log_mutex);
}

/* ------------------------------------------------------------------------- */
/* Connection list and lifetime                                              */
/* ------------------------------------------------------------------------- */

static void response_reset_fields(conn *c)
{
    if (c->file_fd >= 0) {
        close(c->file_fd);
        c->file_fd = -1;
    }
    c->out_len = 0;
    c->out_sent = 0;
    c->file_off = 0;
    c->file_rem = 0;
    c->keep_alive = 0;
    c->log_status = 0;
    c->log_bytes = 0;
}

static int64_t conn_deadline(const conn *c, const worker *w)
{
    int64_t d;
    switch (c->state) {
    case CS_HEADER:
        d = c->header_started ? c->header_deadline
                              : c->last_ms + w->srv->keepalive_ms;
        break;
    case CS_BODY_DISCARD:
        d = c->body_deadline;
        break;
    default:
        d = c->write_deadline;
        break;
    }
    if (c->drain_deadline > 0 && c->drain_deadline < d) {
        d = c->drain_deadline;
    }
    return d;
}

static void note_deadline(worker *w, int64_t d)
{
    if (d < w->next_timeout_ms) {
        w->next_timeout_ms = d;
    }
}

static void close_conn(worker *w, conn *c)
{
    if (c->fd >= 0) {
        epoll_ctl(w->epfd, EPOLL_CTL_DEL, c->fd, NULL);
        close(c->fd);
        c->fd = -1;
    }
    if (c->file_fd >= 0) {
        close(c->file_fd);
        c->file_fd = -1;
    }
    free(c->in);
    free(c->out);
    if (c->prev != NULL) {
        c->prev->next = c->next;
    } else {
        w->conns = c->next;
    }
    if (c->next != NULL) {
        c->next->prev = c->prev;
    }
    if (w->conn_count > 0) {
        w->conn_count--;
    }
    atomic_fetch_sub(&w->srv->total_conns, 1);
    free(c);
}

/* ------------------------------------------------------------------------- */
/* Output buffer helpers                                                     */
/* ------------------------------------------------------------------------- */

static int out_reserve(conn *c, size_t extra)
{
    if (c->oom) {
        return -1;
    }
    if (extra > SIZE_MAX - c->out_len) {
        c->oom = 1;
        return -1;
    }
    size_t need = c->out_len + extra;
    if (need <= c->out_cap) {
        return 0;
    }
    size_t ncap = c->out_cap ? c->out_cap : 1024;
    while (ncap < need) {
        if (ncap > SIZE_MAX / 2) {
            ncap = need;
            break;
        }
        ncap *= 2;
    }
    char *nb = realloc(c->out, ncap);
    if (nb == NULL) {
        c->oom = 1;
        return -1;
    }
    c->out = nb;
    c->out_cap = ncap;
    return 0;
}

static void out_append(conn *c, const char *s, size_t n)
{
    if (n == 0 || out_reserve(c, n) != 0) {
        return;
    }
    memcpy(c->out + c->out_len, s, n);
    c->out_len += n;
}

static void out_printf(conn *c, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    va_list ap2;
    va_copy(ap2, ap);
    int n = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (n < 0) {
        va_end(ap2);
        c->oom = 1;
        return;
    }
    if (out_reserve(c, (size_t)n) != 0) {
        va_end(ap2);
        return;
    }
    vsnprintf(c->out + c->out_len, (size_t)n + 1, fmt, ap2);
    va_end(ap2);
    c->out_len += (size_t)n;
}

/* ------------------------------------------------------------------------- */
/* Event registration                                                        */
/* ------------------------------------------------------------------------- */

static int conn_update_events(worker *w, conn *c)
{
    uint32_t want = EPOLLRDHUP;
    if (!c->read_eof && c->in_len < READ_PAUSE) {
        want |= EPOLLIN;
    }
    if (c->want_write) {
        want |= EPOLLOUT;
    }
    if (want == c->epoll_events) {
        return 0;
    }
    struct epoll_event ev;
    memset(&ev, 0, sizeof(ev));
    ev.events = want;
    ev.data.ptr = &c->tag;
    if (epoll_ctl(w->epfd, EPOLL_CTL_MOD, c->fd, &ev) != 0) {
        return -1;
    }
    c->epoll_events = want;
    return 0;
}

/* ------------------------------------------------------------------------- */
/* Response construction                                                     */
/* ------------------------------------------------------------------------- */

static void conn_send_error(worker *w, conn *c, int status, int force_close,
                            const char *extra_headers)
{
    server *srv = w->srv;
    response_reset_fields(c);
    if (c->log_method[0] == '\0') {
        snprintf(c->log_method, sizeof(c->log_method), "-");
        snprintf(c->log_target, sizeof(c->log_target), "-");
    }

    char body[160];
    int blen = snprintf(body, sizeof(body), "%d %s\n", status,
                        http_status_text(status));
    if (blen < 0) {
        blen = 0;
    }

    int keep = !force_close && c->req_keepalive && !c->skip_body &&
               !atomic_load(&srv->stop);
    c->keep_alive = keep;

    char date[30];
    http_format_date(time(NULL), date);

    out_printf(c, "HTTP/1.1 %d %s\r\n", status, http_status_text(status));
    out_printf(c, "Server: mini-httpd/%s\r\n", MINI_HTTPD_VERSION);
    out_printf(c, "Date: %s\r\n", date);
    out_printf(c, "Content-Type: text/plain; charset=utf-8\r\n");
    out_printf(c, "Content-Length: %d\r\n", blen);
    if (extra_headers != NULL) {
        out_append(c, extra_headers, strlen(extra_headers));
    }
    out_printf(c, "Connection: %s\r\n\r\n", keep ? "keep-alive" : "close");
    if (!c->req_is_head) {
        out_append(c, body, (size_t)blen);
    }
    c->log_status = status;
    c->log_bytes = (size_t)blen;
}

static void conn_send_redirect(worker *w, conn *c, const char *raw_path,
                               size_t raw_len, const char *query,
                               size_t query_len)
{
    server *srv = w->srv;
    response_reset_fields(c);
    static const char body[] = "301 Moved Permanently\n";
    size_t blen = sizeof(body) - 1;
    int keep = c->req_keepalive && !c->skip_body &&
               !atomic_load(&srv->stop);
    c->keep_alive = keep;
    char date[30];
    http_format_date(time(NULL), date);

    out_printf(c, "HTTP/1.1 301 Moved Permanently\r\n");
    out_printf(c, "Server: mini-httpd/%s\r\n", MINI_HTTPD_VERSION);
    out_printf(c, "Date: %s\r\n", date);
    out_append(c, "Location: ", 10);
    out_append(c, raw_path, raw_len);
    out_append(c, "/", 1);
    if (query_len > 0) {
        out_append(c, "?", 1);
        out_append(c, query, query_len);
    }
    out_append(c, "\r\n", 2);
    out_printf(c, "Content-Type: text/plain; charset=utf-8\r\n");
    out_printf(c, "Content-Length: %zu\r\n", blen);
    out_printf(c, "Connection: %s\r\n\r\n", keep ? "keep-alive" : "close");
    if (!c->req_is_head) {
        out_append(c, body, blen);
    }
    c->log_status = 301;
    c->log_bytes = blen;
}

/* ------------------------------------------------------------------------- */
/* File access under the document root                                       */
/* ------------------------------------------------------------------------- */

typedef enum {
    OPEN_OK = 0,
    OPEN_NOT_FOUND,
    OPEN_FORBIDDEN,
    OPEN_INTERNAL,
} open_result;

static open_result classify_open_error(int e, open_result not_found_kind)
{
    if (e == ENOENT || e == ENOTDIR || e == ENAMETOOLONG) {
        return not_found_kind;
    }
    if (e == ELOOP || e == EACCES || e == EPERM) {
        return OPEN_FORBIDDEN;
    }
    if (e == EMFILE || e == ENFILE || e == ENOMEM || e == ENOSPC) {
        return OPEN_INTERNAL;
    }
    return not_found_kind;
}

/*
 * Resolve a normalized path below rootfd, walking each component with
 * openat(..., O_NOFOLLOW). Returns the final file or directory fd together
 * with its fstat data (for regular files) or is_dir set.
 */
static open_result open_under_root(int rootfd, const char *norm, int *out_fd,
                                   int *out_is_dir, struct stat *out_st)
{
    *out_fd = -1;
    *out_is_dir = 0;

    if (strcmp(norm, "/") == 0) {
        int dfd = openat(rootfd, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (dfd < 0) {
            return classify_open_error(errno, OPEN_NOT_FOUND);
        }
        *out_fd = dfd;
        *out_is_dir = 1;
        return OPEN_OK;
    }

    int cur = fcntl(rootfd, F_DUPFD_CLOEXEC, 0);
    if (cur < 0) {
        return OPEN_INTERNAL;
    }

    const char *p = norm + 1;
    for (;;) {
        const char *slash = strchr(p, '/');
        int last = (slash == NULL);
        size_t clen = last ? strlen(p) : (size_t)(slash - p);
        if (clen == 0 || clen > MAX_PATH_COMPONENT) {
            close(cur);
            return OPEN_NOT_FOUND;
        }
        char comp[MAX_PATH_COMPONENT + 1];
        memcpy(comp, p, clen);
        comp[clen] = '\0';

        if (!last) {
            int nfd = openat(cur, comp,
                             O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC |
                                 O_NONBLOCK);
            int e = errno;
            if (nfd < 0 && (e == ENOTDIR || e == ELOOP)) {
                /* Linux may report ENOTDIR for a symlinked intermediate
                 * component when O_DIRECTORY is combined with O_NOFOLLOW;
                 * report it as a refused symlink (403) rather than 404. */
                struct stat lst;
                if (fstatat(cur, comp, &lst, AT_SYMLINK_NOFOLLOW) == 0 &&
                    S_ISLNK(lst.st_mode)) {
                    e = ELOOP;
                }
            }
            close(cur);
            if (nfd < 0) {
                return classify_open_error(e, OPEN_NOT_FOUND);
            }
            cur = nfd;
            p = slash + 1;
            continue;
        }

        int fd = openat(cur, comp,
                        O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
        int e = errno;
        close(cur);
        if (fd < 0) {
            return classify_open_error(e, OPEN_NOT_FOUND);
        }
        struct stat st;
        if (fstat(fd, &st) != 0) {
            close(fd);
            return OPEN_INTERNAL;
        }
        if (S_ISDIR(st.st_mode)) {
            *out_fd = fd;
            *out_is_dir = 1;
            return OPEN_OK;
        }
        if (S_ISREG(st.st_mode)) {
            *out_fd = fd;
            *out_is_dir = 0;
            *out_st = st;
            return OPEN_OK;
        }
        close(fd);
        return OPEN_FORBIDDEN;
    }
}

static open_result open_index_in_dir(int dir_fd, const char *index_name,
                                     int *out_fd, struct stat *out_st)
{
    int fd = openat(dir_fd, index_name,
                    O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0) {
        int e = errno;
        if (e == EMFILE || e == ENFILE || e == ENOMEM || e == ENOSPC) {
            return OPEN_INTERNAL;
        }
        /* Missing index, symlinked index, or unreadable index: forbidden. */
        return OPEN_FORBIDDEN;
    }
    struct stat st;
    if (fstat(fd, &st) != 0) {
        close(fd);
        return OPEN_INTERNAL;
    }
    if (!S_ISREG(st.st_mode)) {
        close(fd);
        return OPEN_FORBIDDEN;
    }
    *out_fd = fd;
    *out_st = st;
    return OPEN_OK;
}

/* ------------------------------------------------------------------------- */
/* Request handling                                                          */
/* ------------------------------------------------------------------------- */

static void log_method_target(conn *c, const http_request *req)
{
    size_t mlen = req->method_len;
    if (mlen > HTTP_MAX_METHOD_LEN) {
        mlen = HTTP_MAX_METHOD_LEN;
    }
    memcpy(c->log_method, req->method, mlen);
    c->log_method[mlen] = '\0';

    size_t tlen = req->target_len;
    if (tlen > sizeof(c->log_target) - 1) {
        tlen = sizeof(c->log_target) - 1;
    }
    for (size_t i = 0; i < tlen; i++) {
        unsigned char ch = (unsigned char)req->target[i];
        c->log_target[i] = (ch >= 0x20 && ch < 0x7f) ? (char)ch : '?';
    }
    c->log_target[tlen] = '\0';
    c->log_minor = req->minor;
}

static void build_file_response(worker *w, conn *c, const http_request *req,
                                const char *norm, const char *mime_path, int fd,
                                const struct stat *st)
{
    server *srv = w->srv;
    uint64_t total = (uint64_t)st->st_size;

    uint64_t mtime_ns = (uint64_t)st->st_mtim.tv_sec * 1000000000ULL +
                        (uint64_t)st->st_mtim.tv_nsec;
    char etag[96];
    snprintf(etag, sizeof(etag), "\"%" PRIx64 "-%" PRIx64 "-%" PRIx64 "\"",
             (uint64_t)st->st_size, mtime_ns, (uint64_t)st->st_ino);

    /* Conditional requests: If-None-Match takes precedence. */
    const http_header *inm = http_find_header(req, "if-none-match");
    int not_modified = 0;
    if (inm != NULL) {
        if (http_etag_matches(inm->value, inm->value_len, etag)) {
            not_modified = 1;
        }
    } else {
        const http_header *ims = http_find_header(req, "if-modified-since");
        if (ims != NULL && ims->value_len <= 64) {
            char dbuf[65];
            memcpy(dbuf, ims->value, ims->value_len);
            dbuf[ims->value_len] = '\0';
            time_t t;
            if (http_parse_date(dbuf, ims->value_len, &t) == 0 &&
                (int64_t)st->st_mtime <= (int64_t)t) {
                not_modified = 1;
            }
        }
    }

    char date[30];
    char lastmod[30];
    http_format_date(time(NULL), date);
    http_format_date(st->st_mtime, lastmod);

    if (not_modified) {
        close(fd);
        int keep = c->req_keepalive && !c->skip_body &&
                   !atomic_load(&srv->stop);
        c->keep_alive = keep;
        out_printf(c, "HTTP/1.1 304 Not Modified\r\n");
        out_printf(c, "Server: mini-httpd/%s\r\n", MINI_HTTPD_VERSION);
        out_printf(c, "Date: %s\r\n", date);
        out_printf(c, "ETag: %s\r\n", etag);
        out_printf(c, "Last-Modified: %s\r\n", lastmod);
        out_printf(c, "Connection: %s\r\n\r\n", keep ? "keep-alive" : "close");
        c->log_status = 304;
        c->log_bytes = 0;
        return;
    }

    /* Range handling: only a single Range header with a single range. */
    range_result rr = RANGE_IGNORE;
    uint64_t start = 0;
    uint64_t end = 0;
    const http_header *range_h = http_find_header(req, "range");
    if (range_h != NULL) {
        int range_count = 0;
        for (size_t i = 0; i < req->header_count; i++) {
            if (name_equals(&req->headers[i], "range")) {
                range_count++;
            }
        }
        if (range_count == 1) {
            rr = http_parse_range(range_h->value, range_h->value_len, total,
                                  &start, &end);
        }
    }

    if (rr == RANGE_UNSATISFIABLE) {
        close(fd);
        char extra[160];
        snprintf(extra, sizeof(extra),
                 "Content-Range: bytes */%" PRIu64 "\r\n"
                 "Accept-Ranges: bytes\r\n",
                 total);
        conn_send_error(w, c, 416, 0, extra);
        return;
    }

    int partial = (rr == RANGE_OK);
    uint64_t body64;
    uint64_t off64;
    if (partial) {
        body64 = end - start + 1;
        off64 = start;
    } else {
        body64 = total;
        off64 = 0;
    }
    size_t body_len = (size_t)body64;
    int status = partial ? 206 : 200;
    const char *ctype = mime_type_for_path(mime_path);
    int keep = c->req_keepalive && !c->skip_body &&
               !atomic_load(&srv->stop);
    c->keep_alive = keep;

    out_printf(c, "HTTP/1.1 %d %s\r\n", status, http_status_text(status));
    out_printf(c, "Server: mini-httpd/%s\r\n", MINI_HTTPD_VERSION);
    out_printf(c, "Date: %s\r\n", date);
    out_printf(c, "Content-Type: %s\r\n", ctype);
    out_printf(c, "Content-Length: %zu\r\n", body_len);
    if (partial) {
        out_printf(c, "Content-Range: bytes %" PRIu64 "-%" PRIu64 "/%" PRIu64
                      "\r\n",
                   start, end, total);
    }
    out_printf(c, "Last-Modified: %s\r\n", lastmod);
    out_printf(c, "ETag: %s\r\n", etag);
    out_printf(c, "Accept-Ranges: bytes\r\n");
    out_printf(c, "Connection: %s\r\n\r\n", keep ? "keep-alive" : "close");
    c->log_status = status;
    c->log_bytes = body_len;

    if (c->req_is_head) {
        close(fd);
    } else {
        c->file_fd = fd;
        c->file_off = (off_t)off64;
        c->file_rem = body_len;
    }
}

/*
 * Build the response for a parsed request. Request body handling (draining)
 * is done by the caller after this returns. Always sets up output headers
 * (or an error response) in c->out.
 */
static void handle_request(worker *w, conn *c, const http_request *req)
{
    server *srv = w->srv;
    int is_head = (req->method_len == 4 && memcmp(req->method, "HEAD", 4) == 0);
    int is_get = (req->method_len == 3 && memcmp(req->method, "GET", 3) == 0);
    c->req_is_head = is_head;
    c->req_keepalive = http_request_wants_keepalive(req);
    response_reset_fields(c);
    log_method_target(c, req);

    if (req->has_transfer_encoding) {
        conn_send_error(w, c, 501, 1, NULL);
        return;
    }
    if (req->has_content_length && req->content_length > MAX_BODY) {
        conn_send_error(w, c, 413, 1, NULL);
        return;
    }
    if (!is_get && !is_head) {
        conn_send_error(w, c, 405, 0, "Allow: GET, HEAD\r\n");
        return;
    }

    /*
     * Determine the origin-form target. Origin-form is used as-is; an
     * absolute-form request-target (http:// or https://, mandatory for
     * HTTP/1.1 servers to accept) has its scheme and authority stripped. Any
     * other form (authority-form for CONNECT, asterisk-form for OPTIONS) can
     * only belong to a non-GET/HEAD method, which was answered with 405 above.
     */
    char origin[PATH_MAX_RAW_TARGET + 2];
    const char *target = req->target;
    size_t target_len = req->target_len;
    if (memchr(req->target, '#', req->target_len) != NULL) {
        conn_send_error(w, c, 400, 1, NULL);
        return;
    }
    if (target[0] != '/') {
        const char *after_scheme = NULL;
        if (target_len >= 7 && strncasecmp(target, "http://", 7) == 0) {
            after_scheme = target + 7;
        } else if (target_len >= 8 &&
                   strncasecmp(target, "https://", 8) == 0) {
            after_scheme = target + 8;
        }
        if (after_scheme == NULL) {
            conn_send_error(w, c, 400, 1, NULL);
            return;
        }
        size_t rest_len = req->target_len - (size_t)(after_scheme - target);
        const char *slash = memchr(after_scheme, '/', rest_len);
        const char *qm = memchr(after_scheme, '?', rest_len);
        const char *cut;
        if (slash != NULL && qm != NULL) {
            cut = slash < qm ? slash : qm;
        } else if (slash != NULL) {
            cut = slash;
        } else if (qm != NULL) {
            cut = qm;
        } else {
            cut = target + target_len;
        }
        if (cut == after_scheme) {
            /* Empty authority, e.g. "http:///index.html". */
            conn_send_error(w, c, 400, 1, NULL);
            return;
        }
        size_t tail_len = req->target_len - (size_t)(cut - target);
        if (*cut == '/') {
            if (tail_len > PATH_MAX_RAW_TARGET) {
                conn_send_error(w, c, 414, 1, NULL);
                return;
            }
            memcpy(origin, cut, tail_len);
            origin[tail_len] = '\0';
            target = origin;
            target_len = tail_len;
        } else {
            /* Authority followed directly by '?' (or nothing): path is "/". */
            if (tail_len + 1 > PATH_MAX_RAW_TARGET) {
                conn_send_error(w, c, 414, 1, NULL);
                return;
            }
            origin[0] = '/';
            if (tail_len > 0) {
                memcpy(origin + 1, cut, tail_len);
            }
            origin[tail_len + 1] = '\0';
            target = origin;
            target_len = tail_len + 1;
        }
    }

    char norm[PATH_MAX_RAW_TARGET + 2];
    size_t norm_len = 0;
    int trailing = 0;
    path_status ps = path_sanitize(target, target_len, norm,
                                   sizeof(norm), &norm_len, &trailing);
    if (ps == PATH_FORBIDDEN) {
        conn_send_error(w, c, 403, 0, NULL);
        return;
    }
    if (ps == PATH_TOO_LONG) {
        conn_send_error(w, c, 414, 1, NULL);
        return;
    }
    if (ps != PATH_OK) {
        conn_send_error(w, c, 400, 1, NULL);
        return;
    }

    int fd = -1;
    int is_dir = 0;
    const char *mime_path = norm;
    struct stat st;
    memset(&st, 0, sizeof(st));
    open_result or = open_under_root(srv->docroot_fd, norm, &fd, &is_dir, &st);
    if (or == OPEN_NOT_FOUND) {
        conn_send_error(w, c, 404, 0, NULL);
        return;
    }
    if (or == OPEN_FORBIDDEN) {
        conn_send_error(w, c, 403, 0, NULL);
        return;
    }
    if (or == OPEN_INTERNAL) {
        conn_send_error(w, c, 500, 0, NULL);
        return;
    }

    if (is_dir) {
        if (!trailing) {
            /* Redirect directory requests to the canonical trailing-slash form. */
            const char *raw_path = target;
            size_t raw_len = target_len;
            const char *query = NULL;
            size_t query_len = 0;
            for (size_t i = 0; i < target_len; i++) {
                if (target[i] == '?') {
                    raw_len = i;
                    query = target + i + 1;
                    query_len = target_len - i - 1;
                    break;
                }
            }
            close(fd);
            conn_send_redirect(w, c, raw_path, raw_len, query, query_len);
            return;
        }
        int ifd = -1;
        open_result ir = open_index_in_dir(fd, srv->index_name, &ifd, &st);
        close(fd);
        if (ir == OPEN_INTERNAL) {
            conn_send_error(w, c, 500, 0, NULL);
            return;
        }
        if (ir != OPEN_OK) {
            /* Directory without a readable regular index file. */
            conn_send_error(w, c, 403, 0, NULL);
            return;
        }
        fd = ifd;
        /* Directory requests are served the index file; use its name so the
         * Content-Type is derived from the index (e.g. index.html -> text/html). */
        mime_path = srv->index_name;
    } else if (trailing) {
        /* A regular file addressed with a trailing slash does not exist. */
        close(fd);
        conn_send_error(w, c, 404, 0, NULL);
        return;
    }

    build_file_response(w, c, req, norm, mime_path, fd, &st);
}

/* ------------------------------------------------------------------------- */
/* Sending and connection state machine                                      */
/* ------------------------------------------------------------------------- */

/* Returns 1 when complete, 0 when it would block, -1 on error. */
static int conn_flush(worker *w, conn *c)
{
    (void)w;
    for (;;) {
        if (c->out_sent < c->out_len) {
            ssize_t n = send(c->fd, c->out + c->out_sent,
                             c->out_len - c->out_sent, MSG_NOSIGNAL);
            if (n > 0) {
                c->out_sent += (size_t)n;
                continue;
            }
            if (n < 0 && errno == EINTR) {
                continue;
            }
            if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                c->want_write = 1;
                return 0;
            }
            return -1;
        }
        if (c->file_rem > 0) {
            ssize_t n = sendfile(c->fd, c->file_fd, &c->file_off, c->file_rem);
            if (n > 0) {
                c->file_rem -= (size_t)n;
                continue;
            }
            if (n < 0 && errno == EINTR) {
                continue;
            }
            if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                c->want_write = 1;
                return 0;
            }
            return -1;
        }
        c->want_write = 0;
        return 1;
    }
}

/* Returns 1 if the connection remains open for the next request, 0 if closed. */
static int finish_response(worker *w, conn *c)
{
    server *srv = w->srv;
    if (srv->cfg.verbose) {
        char date[30];
        http_format_date(time(NULL), date);
        log_verbose(srv, "[%s] %s \"%s %s HTTP/1.%d\" %d %zu\n", date, c->peer,
                    c->log_method, c->log_target, c->log_minor,
                    c->log_status, c->log_bytes);
    }

    int keep = c->keep_alive && !atomic_load(&srv->stop);
    response_reset_fields(c);
    if (keep && (!c->read_eof || c->in_len > 0)) {
        c->state = CS_HEADER;
        c->header_started = 0;
        c->want_write = 0;
        c->last_ms = now_ms();
        return 1;
    }
    close_conn(w, c);
    return 0;
}

/*
 * Drive a connection as far as possible without blocking. May close and free
 * c. Callers must not touch c after this returns.
 */
static void conn_drive(worker *w, conn *c)
{
    server *srv = w->srv;

    for (;;) {
        if (c->oom) {
            close_conn(w, c);
            return;
        }

        if (c->state == CS_BODY_DISCARD) {
            if (c->body_rem > 0 && c->in_len > 0) {
                size_t take = c->body_rem < c->in_len ? c->body_rem : c->in_len;
                memmove(c->in, c->in + take, c->in_len - take);
                c->in_len -= take;
                c->body_rem -= take;
            }
            if (c->body_rem > 0) {
                if (c->read_eof) {
                    close_conn(w, c);
                    return;
                }
                if (conn_update_events(w, c) != 0) {
                    close_conn(w, c);
                    return;
                }
                return;
            }
            /* Request body fully drained; now send the prepared response. */
            c->state = CS_WRITING;
            c->write_deadline = now_ms() + srv->write_timeout_ms;
            note_deadline(w, c->write_deadline);
            if (conn_update_events(w, c) != 0) {
                close_conn(w, c);
                return;
            }
        }

        if (c->state == CS_HEADER) {
            if (c->in_len == 0) {
                if (c->read_eof) {
                    close_conn(w, c);
                    return;
                }
                if (conn_update_events(w, c) != 0) {
                    close_conn(w, c);
                    return;
                }
                return;
            }
            if (!c->header_started) {
                c->header_started = 1;
                c->header_deadline = now_ms() + srv->header_ms;
                note_deadline(w, c->header_deadline);
            }

            http_request req;
            size_t consumed = 0;
            int err_status = 0;
            http_parse_result pr = http_parse_request(c->in, c->in_len, &req,
                                                      &consumed, &err_status);
            if (pr == HTTP_PARSE_NEED_MORE) {
                if (c->read_eof) {
                    /* Truncated request head at EOF. */
                    response_reset_fields(c);
                    snprintf(c->log_method, sizeof(c->log_method), "-");
                    snprintf(c->log_target, sizeof(c->log_target), "-");
                    c->req_keepalive = 0;
                    c->req_is_head = 0;
                    conn_send_error(w, c, 400, 1, NULL);
                    c->state = CS_WRITING;
                    c->write_deadline = now_ms() + srv->write_timeout_ms;
                    note_deadline(w, c->write_deadline);
                    continue;
                }
                if (conn_update_events(w, c) != 0) {
                    close_conn(w, c);
                    return;
                }
                return;
            }
            if (pr == HTTP_PARSE_ERROR) {
                response_reset_fields(c);
                snprintf(c->log_method, sizeof(c->log_method), "-");
                snprintf(c->log_target, sizeof(c->log_target), "-");
                c->req_keepalive = 0;
                c->req_is_head = 0;
                c->read_eof = 1; /* stop reading; close after error response */
                conn_send_error(w, c, err_status, 1, NULL);
                c->state = CS_WRITING;
                c->write_deadline = now_ms() + srv->write_timeout_ms;
                note_deadline(w, c->write_deadline);
                continue;
            }

            /* Parsed a complete request head. */
            size_t body_len = 0;
            if (req.has_content_length) {
                body_len = (size_t)req.content_length;
            }
            /*
             * We do not implement 100-continue: if a client asks for it on a
             * request with a body, answer immediately with Connection: close
             * instead of waiting for a body the client may never send.
             */
            c->skip_body = 0;
            if (body_len > 0) {
                const http_header *exp = http_find_header(&req, "expect");
                if (exp != NULL &&
                    http_header_contains_token(exp, "100-continue")) {
                    c->skip_body = 1;
                }
            }
            handle_request(w, c, &req);
            int skip_body = c->skip_body;
            if (skip_body) {
                c->keep_alive = 0;
                c->read_eof = 1;
            }

            /* Consume the request head from the input buffer. */
            memmove(c->in, c->in + consumed, c->in_len - consumed);
            c->in_len -= consumed;

            if (body_len > 0 && c->log_status != 413 && !skip_body) {
                if (body_len <= c->in_len) {
                    memmove(c->in, c->in + body_len, c->in_len - body_len);
                    c->in_len -= body_len;
                } else {
                    size_t avail = c->in_len;
                    c->in_len = 0;
                    c->body_rem = body_len - avail;
                    c->state = CS_BODY_DISCARD;
                    c->body_deadline = now_ms() + BODY_TIMEOUT_MS;
                    note_deadline(w, c->body_deadline);
                    if (c->read_eof) {
                        /* Cannot complete the declared body; drop connection. */
                        close_conn(w, c);
                        return;
                    }
                    if (conn_update_events(w, c) != 0) {
                        close_conn(w, c);
                        return;
                    }
                    continue;
                }
            }
            c->state = CS_WRITING;
            c->want_write = 0;
            c->write_deadline = now_ms() + srv->write_timeout_ms;
            note_deadline(w, c->write_deadline);
            if (conn_update_events(w, c) != 0) {
                close_conn(w, c);
                return;
            }
            continue;
        }

        /* CS_WRITING */
        int fr = conn_flush(w, c);
        if (fr < 0) {
            close_conn(w, c);
            return;
        }
        if (fr == 0) {
            if (conn_update_events(w, c) != 0) {
                close_conn(w, c);
                return;
            }
            return;
        }
        if (!finish_response(w, c)) {
            return;
        }
        /* Continue with any pipelined request already buffered. */
    }
}

static int conn_read(worker *w, conn *c)
{
    (void)w;
    size_t total = 0;
    while (c->in_len < READ_PAUSE && total < READ_CHUNK) {
        if (c->in_cap == c->in_len) {
            size_t ncap = c->in_cap ? c->in_cap * 2 : 4096;
            if (ncap > MAX_IN_BUF) {
                ncap = MAX_IN_BUF;
            }
            if (ncap <= c->in_len) {
                break;
            }
            char *nb = realloc(c->in, ncap);
            if (nb == NULL) {
                return -1;
            }
            c->in = nb;
            c->in_cap = ncap;
        }
        size_t room = c->in_cap - c->in_len;
        if (room > READ_CHUNK - total) {
            room = READ_CHUNK - total;
        }
        ssize_t n = recv(c->fd, c->in + c->in_len, room, 0);
        if (n > 0) {
            c->in_len += (size_t)n;
            total += (size_t)n;
            continue;
        }
        if (n == 0) {
            c->read_eof = 1;
            break;
        }
        if (errno == EINTR) {
            continue;
        }
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            break;
        }
        return -1;
    }
    return 0;
}

/* ------------------------------------------------------------------------- */
/* Accepting connections                                                     */
/* ------------------------------------------------------------------------- */

static void format_peer(const struct sockaddr_storage *ss, socklen_t slen,
                        char *out, size_t out_cap)
{
    (void)slen;
    char host[INET6_ADDRSTRLEN];
    host[0] = '\0';
    unsigned port = 0;

    if (ss->ss_family == AF_INET) {
        const struct sockaddr_in *a = (const struct sockaddr_in *)ss;
        if (inet_ntop(AF_INET, &a->sin_addr, host, sizeof(host)) == NULL) {
            snprintf(host, sizeof(host), "?");
        }
        port = ntohs(a->sin_port);
        snprintf(out, out_cap, "%s:%u", host, port);
    } else if (ss->ss_family == AF_INET6) {
        const struct sockaddr_in6 *a6 = (const struct sockaddr_in6 *)ss;
        if (inet_ntop(AF_INET6, &a6->sin6_addr, host, sizeof(host)) == NULL) {
            snprintf(host, sizeof(host), "?");
        }
        port = ntohs(a6->sin6_port);
        snprintf(out, out_cap, "[%s]:%u", host, port);
    } else {
        snprintf(out, out_cap, "?");
    }
}

static void reject_over_limit(server *srv, int fd)
{
    (void)srv;
    static const char resp[] =
        "HTTP/1.1 503 Service Unavailable\r\n"
        "Server: mini-httpd/" MINI_HTTPD_VERSION "\r\n"
        "Content-Length: 0\r\n"
        "Connection: close\r\n\r\n";
    (void)send(fd, resp, sizeof(resp) - 1, MSG_NOSIGNAL | MSG_DONTWAIT);
    close(fd);
}

static void accept_new_conns(worker *w)
{
    server *srv = w->srv;
    for (;;) {
        struct sockaddr_storage ss;
        socklen_t slen = sizeof(ss);
        int fd = accept4(w->listen_fd, (struct sockaddr *)&ss, &slen,
                         SOCK_NONBLOCK | SOCK_CLOEXEC);
        if (fd < 0) {
            if (errno == EINTR) {
                continue;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                break;
            }
            if (errno == ECONNABORTED) {
                continue;
            }
            if (errno == EMFILE || errno == ENFILE || errno == ENOMEM ||
                errno == ENOBUFS) {
                /* Avoid a busy loop while file descriptors are exhausted. */
                struct timespec backoff = { .tv_sec = 0,
                                            .tv_nsec = 10 * 1000 * 1000 };
                nanosleep(&backoff, NULL);
            }
            break;
        }
        if (atomic_load(&srv->stop)) {
            close(fd);
            break;
        }
        int old = atomic_fetch_add(&srv->total_conns, 1);
        if (old >= srv->cfg.max_conns) {
            atomic_fetch_sub(&srv->total_conns, 1);
            reject_over_limit(srv, fd);
            continue;
        }
        int one = 1;
        (void)setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));

        conn *c = calloc(1, sizeof(*c));
        if (c == NULL) {
            atomic_fetch_sub(&srv->total_conns, 1);
            close(fd);
            continue;
        }
        c->tag.kind = IO_CONN;
        c->fd = fd;
        c->w = w;
        c->file_fd = -1;
        c->state = CS_HEADER;
        c->last_ms = now_ms();
        format_peer(&ss, slen, c->peer, sizeof(c->peer));
        c->next = w->conns;
        c->prev = NULL;
        if (w->conns != NULL) {
            w->conns->prev = c;
        }
        w->conns = c;
        w->conn_count++;

        c->epoll_events = EPOLLIN | EPOLLRDHUP;
        struct epoll_event ev;
        memset(&ev, 0, sizeof(ev));
        ev.events = c->epoll_events;
        ev.data.ptr = &c->tag;
        if (epoll_ctl(w->epfd, EPOLL_CTL_ADD, fd, &ev) != 0) {
            close_conn(w, c);
            continue;
        }
        note_deadline(w, c->last_ms + srv->keepalive_ms);
    }
}

/* ------------------------------------------------------------------------- */
/* Timeouts and shutdown drain                                               */
/* ------------------------------------------------------------------------- */

static void scan_timeouts(worker *w, int64_t now)
{
    conn *c = w->conns;
    w->next_timeout_ms = INT64_MAX;
    while (c != NULL) {
        conn *next = c->next;

        if (c->drain_deadline > 0 && now >= c->drain_deadline) {
            close_conn(w, c);
            c = next;
            continue;
        }

        int64_t d = conn_deadline(c, w);
        if (now >= d) {
            if (c->state == CS_HEADER && c->header_started) {
                /* Slow or partial request head: answer 408 and close. */
                c->req_keepalive = 0;
                c->req_is_head = 0;
                c->read_eof = 1;
                response_reset_fields(c);
                if (c->log_method[0] == '\0') {
                    snprintf(c->log_method, sizeof(c->log_method), "-");
                    snprintf(c->log_target, sizeof(c->log_target), "-");
                }
                conn_send_error(w, c, 408, 1, NULL);
                c->state = CS_WRITING;
                c->write_deadline = now + w->srv->write_timeout_ms;
                c->want_write = 0;
                if (c->oom) {
                    close_conn(w, c);
                    c = next;
                    continue;
                }
                int fr = conn_flush(w, c);
                if (fr < 0) {
                    close_conn(w, c);
                    c = next;
                    continue;
                }
                if (fr == 1) {
                    finish_response(w, c);
                    c = next;
                    continue;
                }
                if (conn_update_events(w, c) != 0) {
                    close_conn(w, c);
                    c = next;
                    continue;
                }
                if (c->write_deadline < w->next_timeout_ms) {
                    w->next_timeout_ms = c->write_deadline;
                }
                c = next;
                continue;
            }
            /* Idle keep-alive expiry, body drain timeout or write timeout. */
            close_conn(w, c);
            c = next;
            continue;
        }
        if (d < w->next_timeout_ms) {
            w->next_timeout_ms = d;
        }
        c = next;
    }
}

static void worker_begin_shutdown(worker *w)
{
    server *srv = w->srv;
    if (w->listen_fd >= 0) {
        epoll_ctl(w->epfd, EPOLL_CTL_DEL, w->listen_fd, NULL);
        close(w->listen_fd);
        w->listen_fd = -1;
    }
    int64_t now = now_ms();
    int64_t drain = now + DRAIN_TIMEOUT_MS;
    conn *c = w->conns;
    while (c != NULL) {
        conn *next = c->next;
        c->drain_deadline = drain;
        if (c->state == CS_HEADER && !c->header_started && c->in_len == 0) {
            /* Idle keep-alive connection: close immediately. */
            close_conn(w, c);
        } else if (drain < w->next_timeout_ms) {
            w->next_timeout_ms = drain;
        }
        c = next;
    }
    (void)srv;
}

/* ------------------------------------------------------------------------- */
/* Worker loop                                                               */
/* ------------------------------------------------------------------------- */

static void handle_conn_event(worker *w, conn *c, uint32_t events)
{
    if (events & EPOLLERR) {
        close_conn(w, c);
        return;
    }
    int need_drive = 0;
    if (events & EPOLLOUT) {
        c->want_write = 0;
        need_drive = 1;
    }
    if (events & (EPOLLIN | EPOLLRDHUP)) {
        if (conn_read(w, c) != 0) {
            close_conn(w, c);
            return;
        }
        need_drive = 1;
    }
    if (events & EPOLLHUP) {
        c->read_eof = 1;
        need_drive = 1;
    }
    if (need_drive) {
        conn_drive(w, c);
    }
}

static void *worker_main(void *arg)
{
    worker *w = arg;
    server *srv = w->srv;
    struct epoll_event events[MAX_EPOLL_EVENTS];

    w->next_timeout_ms = INT64_MAX;
    note_deadline(w, now_ms() + srv->keepalive_ms);

    for (;;) {
        if (atomic_load(&srv->stop) && w->conns == NULL && w->listen_fd < 0) {
            break;
        }
        int timeout = -1;
        if (w->next_timeout_ms != INT64_MAX) {
            int64_t diff = w->next_timeout_ms - now_ms();
            if (diff < 0) {
                diff = 0;
            }
            if (diff > 1000) {
                diff = 1000;
            }
            timeout = (int)diff;
        }
        int n = epoll_wait(w->epfd, events, MAX_EPOLL_EVENTS, timeout);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        for (int i = 0; i < n; i++) {
            io_tag *tag = events[i].data.ptr;
            uint32_t ev = events[i].events;
            if (tag->kind == IO_LISTENER) {
                if (!atomic_load(&srv->stop)) {
                    accept_new_conns(w);
                }
            } else if (tag->kind == IO_WAKE) {
                uint64_t v;
                while (read(w->wake_fd, &v, sizeof(v)) > 0) {
                    /* drain */
                }
                if (atomic_load(&srv->stop)) {
                    worker_begin_shutdown(w);
                }
            } else if (tag->kind == IO_CONN) {
                handle_conn_event(w, (conn *)tag, ev);
            }
        }
        if (atomic_load(&srv->stop) && w->listen_fd >= 0) {
            worker_begin_shutdown(w);
        }
        int64_t now = now_ms();
        if (w->next_timeout_ms == INT64_MAX || now >= w->next_timeout_ms) {
            scan_timeouts(w, now);
        }
    }

    /* All connections are gone at this point. */
    if (w->listen_fd >= 0) {
        close(w->listen_fd);
        w->listen_fd = -1;
    }
    return NULL;
}

/* ------------------------------------------------------------------------- */
/* Server lifecycle                                                          */
/* ------------------------------------------------------------------------- */

static char *dup_string(const char *s)
{
    size_t n = strlen(s);
    char *p = malloc(n + 1);
    if (p != NULL) {
        memcpy(p, s, n + 1);
    }
    return p;
}

static void free_workers_partial(server *srv)
{
    if (srv->workers == NULL) {
        free(srv->workers);
        return;
    }
    /* Stop and join any worker threads that were started. */
    atomic_store(&srv->stop, true);
    for (int i = 0; i < srv->nworkers; i++) {
        worker *w = &srv->workers[i];
        if (w->thread_started && w->wake_fd >= 0) {
            uint64_t one = 1;
            ssize_t r = write(w->wake_fd, &one, sizeof(one));
            (void)r;
        }
    }
    for (int i = 0; i < srv->nworkers; i++) {
        worker *w = &srv->workers[i];
        if (w->thread_started) {
            pthread_join(w->thread, NULL);
        }
        if (w->epfd >= 0) {
            close(w->epfd);
        }
        if (w->wake_fd >= 0) {
            close(w->wake_fd);
        }
        if (w->listen_fd >= 0) {
            close(w->listen_fd);
            w->listen_fd = -1;
        }
    }
    free(srv->workers);
    srv->workers = NULL;
}

server *server_start(const server_config *cfg, const int *listen_fds,
                     int nlisteners, char *err, size_t errcap)
{
    if (cfg->threads != nlisteners || nlisteners <= 0) {
        snprintf(err, errcap, "listener count does not match thread count");
        return NULL;
    }
    server *srv = calloc(1, sizeof(*srv));
    if (srv == NULL) {
        snprintf(err, errcap, "out of memory");
        return NULL;
    }
    srv->cfg = *cfg;
    srv->cfg.bind_host = NULL;
    srv->cfg.root = NULL;
    srv->cfg.index_name = NULL;
    srv->bind_host = dup_string(cfg->bind_host);
    srv->root = dup_string(cfg->root);
    srv->index_name = dup_string(cfg->index_name);
    srv->docroot_fd = -1;
    atomic_init(&srv->stop, false);
    atomic_init(&srv->total_conns, 0);
    pthread_mutex_init(&srv->log_mutex, NULL);
    srv->keepalive_ms = secs_to_ms(cfg->keepalive_timeout);
    srv->header_ms = secs_to_ms(cfg->header_timeout);
    srv->write_timeout_ms = WRITE_TIMEOUT_MS;
    srv->nworkers = cfg->threads;

    if (srv->bind_host == NULL || srv->root == NULL ||
        srv->index_name == NULL) {
        snprintf(err, errcap, "out of memory");
        goto fail;
    }

    srv->docroot_fd = open(srv->root,
                           O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (srv->docroot_fd < 0) {
        snprintf(err, errcap, "cannot open document root '%s': %s", srv->root,
                 strerror(errno));
        goto fail;
    }

    srv->workers = calloc((size_t)srv->nworkers, sizeof(worker));
    if (srv->workers == NULL) {
        snprintf(err, errcap, "out of memory");
        goto fail;
    }
    for (int i = 0; i < srv->nworkers; i++) {
        worker *w = &srv->workers[i];
        w->srv = srv;
        w->idx = i;
        w->epfd = -1;
        w->listen_fd = -1;
        w->wake_fd = -1;
        w->tag_listener.kind = IO_LISTENER;
        w->tag_wake.kind = IO_WAKE;
        w->next_timeout_ms = INT64_MAX;
    }

    for (int i = 0; i < srv->nworkers; i++) {
        worker *w = &srv->workers[i];
        w->epfd = epoll_create1(EPOLL_CLOEXEC);
        w->wake_fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
        if (w->epfd < 0 || w->wake_fd < 0) {
            snprintf(err, errcap, "epoll/eventfd setup failed: %s",
                     strerror(errno));
            goto fail;
        }
        w->listen_fd = listen_fds[i];

        struct epoll_event ev;
        memset(&ev, 0, sizeof(ev));
        ev.events = EPOLLIN;
        ev.data.ptr = &w->tag_listener;
        if (epoll_ctl(w->epfd, EPOLL_CTL_ADD, w->listen_fd, &ev) != 0) {
            snprintf(err, errcap, "epoll_ctl(listener) failed: %s",
                     strerror(errno));
            goto fail;
        }
        memset(&ev, 0, sizeof(ev));
        ev.events = EPOLLIN;
        ev.data.ptr = &w->tag_wake;
        if (epoll_ctl(w->epfd, EPOLL_CTL_ADD, w->wake_fd, &ev) != 0) {
            snprintf(err, errcap, "epoll_ctl(wake) failed: %s",
                     strerror(errno));
            goto fail;
        }
    }

    for (int i = 0; i < srv->nworkers; i++) {
        worker *w = &srv->workers[i];
        int rc = pthread_create(&w->thread, NULL, worker_main, w);
        if (rc != 0) {
            snprintf(err, errcap, "pthread_create failed: %s", strerror(rc));
            goto fail;
        }
        w->thread_started = 1;
    }
    return srv;

fail:
    /* The server owns all listen_fds once server_start is entered, including
     * on failure. free_workers_partial closes unregistered listeners and joins
     * started workers, which close their own listener on shutdown. */
    if (srv->workers == NULL) {
        for (int i = 0; i < nlisteners; i++) {
            close(listen_fds[i]);
        }
    }
    free_workers_partial(srv);
    if (srv->docroot_fd >= 0) {
        close(srv->docroot_fd);
    }
    pthread_mutex_destroy(&srv->log_mutex);
    free(srv->bind_host);
    free(srv->root);
    free(srv->index_name);
    free(srv);
    return NULL;
}

void server_stop(server *srv)
{
    if (srv == NULL) {
        return;
    }
    atomic_store(&srv->stop, true);
    for (int i = 0; i < srv->nworkers; i++) {
        worker *w = &srv->workers[i];
        if (w->wake_fd >= 0) {
            uint64_t one = 1;
            ssize_t r = write(w->wake_fd, &one, sizeof(one));
            (void)r;
        }
    }
}

void server_free(server *srv)
{
    if (srv == NULL) {
        return;
    }
    atomic_store(&srv->stop, true);
    for (int i = 0; i < srv->nworkers; i++) {
        worker *w = &srv->workers[i];
        if (w->wake_fd >= 0) {
            uint64_t one = 1;
            ssize_t r = write(w->wake_fd, &one, sizeof(one));
            (void)r;
        }
    }
    for (int i = 0; i < srv->nworkers; i++) {
        worker *w = &srv->workers[i];
        if (w->thread_started) {
            pthread_join(w->thread, NULL);
        }
        if (w->epfd >= 0) {
            close(w->epfd);
        }
        if (w->wake_fd >= 0) {
            close(w->wake_fd);
        }
        if (w->listen_fd >= 0) {
            close(w->listen_fd);
        }
    }
    if (srv->docroot_fd >= 0) {
        close(srv->docroot_fd);
    }
    pthread_mutex_destroy(&srv->log_mutex);
    free(srv->workers);
    free(srv->bind_host);
    free(srv->root);
    free(srv->index_name);
    free(srv);
}
