/*
 * stream.h — the TCP side of telemetry: one listening socket, a few
 * clients, every line sent to all of them (W4 #22).
 *
 * Nothing here blocks except stream_wait(), up to the time the caller
 * gives it. Each client has its own output buffer. A client that stops
 * reading fills its buffer and is dropped: it never slows the others or
 * makes telemetry use more memory. Lines are queued whole, so a client
 * never sees half a line followed by another one.
 *
 * Plain POSIX sockets: the same code is tested on Linux by `make test`.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef VIGIL_TELEMETRY_STREAM_H
#define VIGIL_TELEMETRY_STREAM_H

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <stdint.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define STREAM_CLIENTS_MAX 8
#define STREAM_OUT_MAX     (64u * 1024u)   /* about 10 s of stream */

typedef struct stream_client {
    int    fd;                             /* -1 = free slot */
    size_t len;                            /* bytes waiting in out[] */
    char   out[STREAM_OUT_MAX];
} stream_client_t;

typedef struct stream {
    int             listen_fd;
    unsigned        nclients;
    stream_client_t c[STREAM_CLIENTS_MAX];
} stream_t;

static inline int stream_nonblock(int fd)
{
    int fl = fcntl(fd, F_GETFL);
    return fl == -1 ? -1 : fcntl(fd, F_SETFL, fl | O_NONBLOCK);
}

static inline void stream_init(stream_t *s)
{
    s->listen_fd = -1;
    s->nclients  = 0;
    for (int i = 0; i < STREAM_CLIENTS_MAX; i++)
        s->c[i].fd = -1;
}

/* Listens on port (0 = any, for the tests). 0, or -1 with errno. */
static inline int stream_listen(stream_t *s, uint16_t port)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd == -1)
        return -1;
    /* guardian restarts telemetry in about 1 ms: without SO_REUSEADDR the
     * port would still be busy with the connections of the dead one. */
    int on = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof on);
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(port),
                             .sin_addr.s_addr = htonl(INADDR_ANY) };
    if (bind(fd, (struct sockaddr *)&a, sizeof a) == -1 || listen(fd, 4) == -1
        || stream_nonblock(fd) == -1) {
        int e = errno;
        close(fd);
        errno = e;
        return -1;
    }
    s->listen_fd = fd;
    return 0;
}

static inline void stream_drop(stream_t *s, stream_client_t *c)
{
    close(c->fd);
    c->fd  = -1;
    c->len = 0;
    s->nclients--;
}

/* Writes what the socket takes now. Drops the client if it is gone. */
static inline void stream_flush(stream_t *s, stream_client_t *c)
{
    size_t off = 0;
    while (off < c->len) {
        ssize_t n = send(c->fd, c->out + off, c->len - off, MSG_NOSIGNAL);
        if (n > 0) {
            off += (size_t)n;
        } else if (n == -1 && errno == EINTR) {
            continue;
        } else if (n == -1 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            break;
        } else {
            stream_drop(s, c);
            return;
        }
    }
    c->len -= off;
    memmove(c->out, c->out + off, c->len);
}

/* Queues one whole line for one client. */
static inline void stream_send(stream_t *s, stream_client_t *c, const char *line, size_t len)
{
    if (c->fd == -1 || len == 0)
        return;
    if (len > STREAM_OUT_MAX - c->len) {
        stream_drop(s, c);                 /* it stopped reading */
        return;
    }
    memcpy(c->out + c->len, line, len);
    c->len += len;
    stream_flush(s, c);
}

static inline void stream_broadcast(stream_t *s, const char *line, size_t len)
{
    for (int i = 0; i < STREAM_CLIENTS_MAX; i++)
        stream_send(s, &s->c[i], line, len);
}

/* Takes one waiting connection. The client, or NULL if there is none (or
 * no free slot: the connection is then closed). */
static inline stream_client_t *stream_accept(stream_t *s)
{
    int fd = accept(s->listen_fd, NULL, NULL);
    if (fd == -1)
        return NULL;
    for (int i = 0; i < STREAM_CLIENTS_MAX; i++) {
        stream_client_t *c = &s->c[i];
        if (c->fd != -1)
            continue;
        if (stream_nonblock(fd) == -1)
            break;
        int on = 1;                        /* 20 small lines/s: no batching */
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &on, sizeof on);
        c->fd  = fd;
        c->len = 0;
        s->nclients++;
        return c;
    }
    close(fd);
    return NULL;
}

/* A client has nothing to say to us: read only to notice that it left. */
static inline void stream_read(stream_t *s, stream_client_t *c)
{
    char junk[256];
    ssize_t n = recv(c->fd, junk, sizeof junk, 0);
    if (n == 0 || (n == -1 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR))
        stream_drop(s, c);
}

/*
 * Serves the sockets for at most timeout_ms. Returns 1 as soon as a
 * connection is waiting for stream_accept(), else 0.
 */
static inline int stream_wait(stream_t *s, int timeout_ms)
{
    struct pollfd p[1 + STREAM_CLIENTS_MAX];
    p[0] = (struct pollfd){ .fd = s->listen_fd, .events = POLLIN };
    for (int i = 0; i < STREAM_CLIENTS_MAX; i++)
        p[1 + i] = (struct pollfd){ .fd = s->c[i].fd,       /* -1 is ignored */
                                    .events = (short)(POLLIN | (s->c[i].len ? POLLOUT : 0)) };
    if (poll(p, 1 + STREAM_CLIENTS_MAX, timeout_ms) <= 0)
        return 0;
    for (int i = 0; i < STREAM_CLIENTS_MAX; i++) {
        if (p[1 + i].revents & (POLLIN | POLLHUP | POLLERR))
            stream_read(s, &s->c[i]);
        if (s->c[i].fd != -1 && (p[1 + i].revents & POLLOUT))
            stream_flush(s, &s->c[i]);
    }
    return (p[0].revents & POLLIN) != 0;
}

#endif /* VIGIL_TELEMETRY_STREAM_H */
