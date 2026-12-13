/*
 * Host tests for src/telemetry/stream.h and evqueue.h, with real TCP
 * connections on the loopback: every client gets every line, a client that
 * closes abruptly or stops reading is dropped and the others see nothing.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <signal.h>
#include <stdio.h>
#include <string.h>

#include "../../src/telemetry/evqueue.h"
#include "../../src/telemetry/recent.h"
#include "../../src/telemetry/stream.h"
#include "../vitals-core/check.h"

static stream_t s;

static uint16_t port_of(int fd)
{
    struct sockaddr_in a;
    socklen_t len = sizeof a;
    getsockname(fd, (struct sockaddr *)&a, &len);
    return ntohs(a.sin_port);
}

/* Connects to the server and has it accept the connection. */
static int dial(stream_client_t **c)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(port_of(s.listen_fd)),
                             .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
    CHECK(connect(fd, (struct sockaddr *)&a, sizeof a) == 0, "connect: %s", strerror(errno));
    CHECK(stream_wait(&s, 1000) == 1, "connection seen");
    *c = stream_accept(&s);
    return fd;
}

static void expect(int fd, const char *text)
{
    char got[512];
    size_t len = strlen(text), n = 0;
    while (n < len) {
        ssize_t r = recv(fd, got + n, len - n, 0);
        if (r <= 0)
            break;
        n += (size_t)r;
    }
    CHECK(n == len && memcmp(got, text, len) == 0, "expected %s", text);
}

static void test_stream(void)
{
    stream_client_t *ca, *cb, *cc;
    stream_init(&s);
    stream_broadcast(&s, "x\n", 2);                     /* nobody: no effect */
    CHECK(stream_wait(&s, 1) == 0, "no socket at all: just waits");
    CHECK(stream_listen(&s, 0) == 0, "listen: %s", strerror(errno));

    int a = dial(&ca), b = dial(&cb);
    CHECK(ca && cb && s.nclients == 2, "two clients");
    stream_send(&s, ca, "hello\n", 6);
    stream_broadcast(&s, "line1\n", 6);
    expect(a, "hello\nline1\n");
    expect(b, "line1\n");

    /* abrupt close (RST), like killing nc: dropped, a still served */
    struct linger rst = { 1, 0 };
    setsockopt(b, SOL_SOCKET, SO_LINGER, &rst, sizeof rst);
    close(b);
    for (int i = 0; i < 5; i++) {
        stream_wait(&s, 10);
        stream_broadcast(&s, "l\n", 2);
    }
    CHECK(s.nclients == 1, "closed client dropped (%u left)", s.nclients);
    expect(a, "l\nl\nl\nl\nl\n");

    /* a client that never reads: dropped once its buffers are full, while
     * the other one receives every line */
    int c = dial(&cc);
    static char line[4096];
    memset(line, 'z', sizeof line);
    line[sizeof line - 1] = '\n';
    int sent = 0;
    while (s.nclients == 2 && sent < 100000) {
        stream_broadcast(&s, line, sizeof line);
        sent++;
        static char in[sizeof line];
        size_t n = 0;
        while (n < sizeof in) {
            ssize_t r = recv(a, in + n, sizeof in - n, 0);
            if (r <= 0)
                break;
            n += (size_t)r;
        }
        CHECK(n == sizeof in && memcmp(in, line, n) == 0, "line %d whole", sent);
    }
    CHECK(s.nclients == 1 && ca->fd != -1, "slow client dropped after %d lines", sent);
    close(c);

    /* a client that is only late gets everything, in order, whole */
    stream_client_t *cd;
    int d = dial(&cd);
    for (int i = 0; i < 200; i++) {
        int n = snprintf(line, sizeof line, "%05d\n", i);
        stream_send(&s, cd, line, (size_t)n);
    }
    for (int i = 0; i < 200; i++) {
        char want[8];
        snprintf(want, sizeof want, "%05d\n", i);
        expect(d, want);
    }

    /* more connections than slots: the extra one is closed, not kept */
    int fds[STREAM_CLIENTS_MAX];
    int extra = 0;
    stream_client_t *cx;
    while (s.nclients < STREAM_CLIENTS_MAX)
        fds[extra++] = dial(&cx);
    int over = dial(&cx);
    char byte;
    CHECK(cx == NULL && recv(over, &byte, 1, 0) <= 0, "no free slot: closed");
    while (extra > 0)
        close(fds[--extra]);
    close(over); close(a); close(d);
    for (int i = 0; i < 20 && s.nclients; i++)
        stream_wait(&s, 10);
    CHECK(s.nclients == 0, "all left (%u)", s.nclients);

    /* restart on the same port while a connection of the dead process
     * lingers: the server side closes first, as when telemetry is killed */
    uint16_t port = port_of(s.listen_fd);
    stream_client_t *ce;
    int e = dial(&ce);
    CHECK(ce != NULL, "client connected when the server dies");
    close(ce->fd);
    close(s.listen_fd);
    stream_init(&s);
    CHECK(stream_listen(&s, port) == 0, "listen again: %s", strerror(errno));
    close(e);
    close(s.listen_fd);
}

static void test_queue(void)
{
    static evqueue_t q = EVQUEUE_INITIALIZER;
    event_t e = { 0 };
    CHECK(!evq_pop(&q, &e), "empty");
    for (unsigned round = 0; round < 3; round++) {      /* wraps around */
        for (unsigned i = 0; i < EVQ_LEN; i++) {
            e.restart.count = i;
            CHECK(evq_push(&q, &e), "push %u", i);
        }
        CHECK(!evq_push(&q, &e), "full: refused");
        for (unsigned i = 0; i < EVQ_LEN; i++)
            CHECK(evq_pop(&q, &e) && e.restart.count == i, "in order %u", i);
        e.restart.count = 7;
        CHECK(evq_push(&q, &e) && evq_pop(&q, &e) && e.restart.count == 7, "shifted");
    }
    CHECK(q.refused == 3, "refused events counted (%u)", q.refused);
}

static void test_recent(void)
{
    static recent_t r;
    vigil_event_restart_t e = { 0 };
    for (unsigned n = 1; n <= 3 * RECENT_MAX; n++) {
        e.count = n;
        recent_add(&r, &e);
        unsigned kept = n < RECENT_MAX ? n : RECENT_MAX;
        CHECK(r.count == kept, "after %u: %u kept", n, r.count);
        CHECK(recent_get(&r, 0)->count == n - kept + 1, "after %u: oldest first", n);
        CHECK(recent_get(&r, kept - 1)->count == n, "after %u: newest last", n);
    }
}

int main(void)
{
    signal(SIGPIPE, SIG_IGN);
    test_stream();
    test_queue();
    test_recent();
    return check_report("test_stream");
}
