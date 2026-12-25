#include "server.h"

#include <errno.h>
#include <getopt.h>
#include <math.h>
#include <netdb.h>
#include <netinet/in.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>

#define MAX_THREADS 64
#define LISTEN_BACKLOG 1024

static void print_usage(FILE *out)
{
    fprintf(out,
            "Usage: mini-httpd [OPTIONS]\n"
            "\n"
            "A small static HTTP/1.1 server (epoll + worker threads).\n"
            "\n"
            "Options:\n"
            "  --port PORT              TCP port to listen on (0 = ephemeral, default 8080)\n"
            "  --bind ADDRESS           IPv4/IPv6 address to bind (default 127.0.0.1)\n"
            "  --root DIR               document root directory (default .)\n"
            "  --threads N              worker threads / listeners (1-%d, default 4)\n"
            "  --index NAME             directory index file (default index.html)\n"
            "  --keepalive-timeout S    idle keep-alive timeout in seconds (default 5)\n"
            "  --header-timeout S       time allowed to send a request head (default 5)\n"
            "  --max-conns N            maximum simultaneous connections (default 1024)\n"
            "  --verbose                log requests to stderr\n"
            "  --help                   show this help and exit\n"
            "\n"
            "Timeouts accept fractional seconds. Sending SIGINT or SIGTERM shuts the\n"
            "server down gracefully.\n",
            MAX_THREADS);
}

static int parse_long(const char *s, long min, long max, long *out)
{
    if (s == NULL || *s == '\0') {
        return -1;
    }
    errno = 0;
    char *end = NULL;
    long v = strtol(s, &end, 10);
    if (errno != 0 || end == s || *end != '\0' || v < min || v > max) {
        return -1;
    }
    *out = v;
    return 0;
}

static int parse_seconds(const char *s, double *out)
{
    if (s == NULL || *s == '\0') {
        return -1;
    }
    errno = 0;
    char *end = NULL;
    double v = strtod(s, &end);
    if (errno != 0 || end == s || *end != '\0' || !isfinite(v) || v <= 0.0 ||
        v > 86400.0) {
        return -1;
    }
    *out = v;
    return 0;
}

static int create_listeners(const server_config *cfg, int *fds, int n,
                            int *actual_port, char *err, size_t errcap)
{
    struct addrinfo hints;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags = AI_PASSIVE | AI_NUMERICSERV;

    char portstr[16];
    snprintf(portstr, sizeof(portstr), "%d", cfg->port);
    const char *host = (cfg->bind_host[0] != '\0') ? cfg->bind_host : NULL;

    struct addrinfo *res = NULL;
    int gai = getaddrinfo(host, portstr, &hints, &res);
    if (gai != 0) {
        snprintf(err, errcap, "cannot resolve bind address '%s': %s",
                 cfg->bind_host, gai_strerror(gai));
        return -1;
    }

    int first = -1;
    struct sockaddr_storage bound;
    socklen_t bound_len = 0;
    memset(&bound, 0, sizeof(bound));

    for (struct addrinfo *ai = res; ai != NULL; ai = ai->ai_next) {
        int fd = socket(ai->ai_family,
                        SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC,
                        ai->ai_protocol);
        if (fd < 0) {
            continue;
        }
        int one = 1;
        (void)setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        if (setsockopt(fd, SOL_SOCKET, SO_REUSEPORT, &one, sizeof(one)) != 0) {
            close(fd);
            continue;
        }
        if (bind(fd, ai->ai_addr, ai->ai_addrlen) != 0) {
            close(fd);
            continue;
        }
        if (listen(fd, LISTEN_BACKLOG) != 0) {
            close(fd);
            continue;
        }
        first = fd;
        memcpy(&bound, ai->ai_addr, ai->ai_addrlen);
        bound_len = ai->ai_addrlen;
        break;
    }
    freeaddrinfo(res);

    if (first < 0) {
        snprintf(err, errcap, "cannot bind %s:%d: %s", cfg->bind_host,
                 cfg->port, strerror(errno));
        return -1;
    }

    /* Discover the actual port (relevant when --port 0 was requested). */
    socklen_t sl = sizeof(bound);
    if (getsockname(first, (struct sockaddr *)&bound, &sl) != 0) {
        snprintf(err, errcap, "getsockname failed: %s", strerror(errno));
        close(first);
        return -1;
    }
    bound_len = sl;
    int port = 0;
    if (bound.ss_family == AF_INET) {
        port = ntohs(((struct sockaddr_in *)&bound)->sin_port);
    } else if (bound.ss_family == AF_INET6) {
        port = ntohs(((struct sockaddr_in6 *)&bound)->sin6_port);
    } else {
        snprintf(err, errcap, "unsupported address family");
        close(first);
        return -1;
    }

    fds[0] = first;
    for (int i = 1; i < n; i++) {
        if (bound.ss_family == AF_INET) {
            ((struct sockaddr_in *)&bound)->sin_port = htons((uint16_t)port);
        } else {
            ((struct sockaddr_in6 *)&bound)->sin6_port = htons((uint16_t)port);
        }
        int fd = socket(bound.ss_family,
                        SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
        if (fd < 0) {
            snprintf(err, errcap, "socket failed: %s", strerror(errno));
            goto fail;
        }
        int one = 1;
        (void)setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        if (setsockopt(fd, SOL_SOCKET, SO_REUSEPORT, &one, sizeof(one)) != 0) {
            snprintf(err, errcap, "SO_REUSEPORT failed: %s", strerror(errno));
            close(fd);
            goto fail;
        }
        if (bind(fd, (struct sockaddr *)&bound, bound_len) != 0) {
            snprintf(err, errcap, "bind failed: %s", strerror(errno));
            close(fd);
            goto fail;
        }
        if (listen(fd, LISTEN_BACKLOG) != 0) {
            snprintf(err, errcap, "listen failed: %s", strerror(errno));
            close(fd);
            goto fail;
        }
        fds[i] = fd;
    }
    *actual_port = port;
    return 0;

fail:
    for (int i = 0; i < n; i++) {
        if (fds[i] >= 0) {
            close(fds[i]);
        }
    }
    return -1;
}

int main(int argc, char **argv)
{
    server_config cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.bind_host = "127.0.0.1";
    cfg.port = 8080;
    cfg.root = ".";
    cfg.threads = 4;
    cfg.index_name = "index.html";
    cfg.keepalive_timeout = 5.0;
    cfg.header_timeout = 5.0;
    cfg.max_conns = 1024;
    cfg.verbose = 0;

    static const struct option long_opts[] = {
        { "port", required_argument, NULL, 'p' },
        { "bind", required_argument, NULL, 'b' },
        { "root", required_argument, NULL, 'r' },
        { "threads", required_argument, NULL, 't' },
        { "index", required_argument, NULL, 'i' },
        { "keepalive-timeout", required_argument, NULL, 'k' },
        { "header-timeout", required_argument, NULL, 'h' },
        { "max-conns", required_argument, NULL, 'm' },
        { "verbose", no_argument, NULL, 'v' },
        { "help", no_argument, NULL, 'H' },
        { NULL, 0, NULL, 0 },
    };

    int opt;
    while ((opt = getopt_long(argc, argv, "", long_opts, NULL)) != -1) {
        long lv = 0;
        double dv = 0.0;
        switch (opt) {
        case 'p':
            if (parse_long(optarg, 0, 65535, &lv) != 0) {
                fprintf(stderr, "mini-httpd: invalid --port '%s'\n", optarg);
                return 2;
            }
            cfg.port = (int)lv;
            break;
        case 'b':
            if (optarg[0] == '\0') {
                fprintf(stderr, "mini-httpd: --bind must not be empty\n");
                return 2;
            }
            cfg.bind_host = optarg;
            break;
        case 'r':
            if (optarg[0] == '\0') {
                fprintf(stderr, "mini-httpd: --root must not be empty\n");
                return 2;
            }
            cfg.root = optarg;
            break;
        case 't':
            if (parse_long(optarg, 1, MAX_THREADS, &lv) != 0) {
                fprintf(stderr, "mini-httpd: invalid --threads '%s' (1-%d)\n",
                        optarg, MAX_THREADS);
                return 2;
            }
            cfg.threads = (int)lv;
            break;
        case 'i': {
            size_t ilen = strlen(optarg);
            if (ilen == 0 || ilen > 255 || strchr(optarg, '/') != NULL ||
                strchr(optarg, '\\') != NULL || strcmp(optarg, ".") == 0 ||
                strcmp(optarg, "..") == 0) {
                fprintf(stderr, "mini-httpd: invalid --index '%s'\n", optarg);
                return 2;
            }
            cfg.index_name = optarg;
            break;
        }
        case 'k':
            if (parse_seconds(optarg, &dv) != 0) {
                fprintf(stderr,
                        "mini-httpd: invalid --keepalive-timeout '%s'\n",
                        optarg);
                return 2;
            }
            cfg.keepalive_timeout = dv;
            break;
        case 'h':
            if (parse_seconds(optarg, &dv) != 0) {
                fprintf(stderr, "mini-httpd: invalid --header-timeout '%s'\n",
                        optarg);
                return 2;
            }
            cfg.header_timeout = dv;
            break;
        case 'm':
            if (parse_long(optarg, 1, 1000000, &lv) != 0) {
                fprintf(stderr, "mini-httpd: invalid --max-conns '%s'\n",
                        optarg);
                return 2;
            }
            cfg.max_conns = (int)lv;
            break;
        case 'v':
            cfg.verbose = 1;
            break;
        case 'H':
            print_usage(stdout);
            return 0;
        default:
            print_usage(stderr);
            return 2;
        }
    }
    if (optind < argc) {
        fprintf(stderr, "mini-httpd: unexpected argument '%s'\n", argv[optind]);
        print_usage(stderr);
        return 2;
    }

    /*
     * Signal setup: ignore SIGPIPE (all sockets also use MSG_NOSIGNAL), and
     * block SIGINT/SIGTERM in every thread so the main thread can wait for
     * them synchronously with sigwait(). Worker threads inherit the mask.
     */
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = SIG_IGN;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGPIPE, &sa, NULL);

    sigset_t blockset;
    sigemptyset(&blockset);
    sigaddset(&blockset, SIGINT);
    sigaddset(&blockset, SIGTERM);
    sigaddset(&blockset, SIGPIPE);
    if (pthread_sigmask(SIG_BLOCK, &blockset, NULL) != 0) {
        fprintf(stderr, "mini-httpd: pthread_sigmask failed\n");
        return 1;
    }

    int listen_fds[MAX_THREADS];
    for (int i = 0; i < MAX_THREADS; i++) {
        listen_fds[i] = -1;
    }
    int actual_port = 0;
    char err[512];
    if (create_listeners(&cfg, listen_fds, cfg.threads, &actual_port, err,
                         sizeof(err)) != 0) {
        fprintf(stderr, "mini-httpd: %s\n", err);
        return 1;
    }

    server *srv = server_start(&cfg, listen_fds, cfg.threads, err, sizeof(err));
    if (srv == NULL) {
        fprintf(stderr, "mini-httpd: %s\n", err);
        return 1;
    }

    if (strchr(cfg.bind_host, ':') != NULL) {
        fprintf(stderr,
                "mini-httpd: listening on [%s]:%d (threads=%d, root=%s)\n",
                cfg.bind_host, actual_port, cfg.threads, cfg.root);
    } else {
        fprintf(stderr,
                "mini-httpd: listening on %s:%d (threads=%d, root=%s)\n",
                cfg.bind_host, actual_port, cfg.threads, cfg.root);
    }
    fflush(stderr);

    sigset_t waitset;
    sigemptyset(&waitset);
    sigaddset(&waitset, SIGINT);
    sigaddset(&waitset, SIGTERM);
    int sig = 0;
    while (sigwait(&waitset, &sig) != 0) {
        /* retry on EINTR */
    }
    if (cfg.verbose) {
        fprintf(stderr, "mini-httpd: received signal %d, shutting down\n", sig);
        fflush(stderr);
    }

    server_stop(srv);
    server_free(srv);
    return 0;
}
