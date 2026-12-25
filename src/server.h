#ifndef MINI_HTTPD_SERVER_H
#define MINI_HTTPD_SERVER_H

#include <stddef.h>

#define MINI_HTTPD_VERSION "1.0.0"

typedef struct {
    const char *bind_host;
    int port;
    const char *root;
    int threads;
    const char *index_name;
    double keepalive_timeout; /* seconds */
    double header_timeout;    /* seconds */
    int max_conns;
    int verbose;
} server_config;

typedef struct server server;

/*
 * Start the server: open the document root, create the per-worker epoll
 * instances and eventfds, and spawn cfg->threads worker threads. Each worker
 * owns one of the listen_fds (SO_REUSEPORT sockets created by the caller).
 * server_start always takes ownership of listen_fds, even on failure.
 * On failure NULL is returned and err holds a message.
 */
server *server_start(const server_config *cfg, const int *listen_fds,
                     int nlisteners, char *err, size_t errcap);

/* Ask all workers to shut down gracefully (safe from a signal-handling path). */
void server_stop(server *srv);

/* Join all worker threads and release every resource. */
void server_free(server *srv);

#endif /* MINI_HTTPD_SERVER_H */
