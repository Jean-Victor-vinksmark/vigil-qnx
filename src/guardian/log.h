/*
 * log.h — guardian's log: slog2 and the console (W3 #16).
 *
 * slog2 is the system log of QNX. Writing to it is a copy into shared
 * memory: it never blocks, so say() does it at once, from the thread that
 * saw the event. The buffer belongs to slogger2, not to guardian: the lines
 * can still be read after guardian has crashed.
 *
 *   slog2info -b guardian          everything guardian did
 *   slog2info -b guardian -w       ... and wait for more
 *
 * printf() can block (serial console, stopped terminal), and the console
 * driver works at the priority of whoever prints. So the console lines go
 * through an outbox to a thread just below the critical loop.
 *
 * On Linux there is only the console.
 *
 * Include it from main.c only (the state is static).
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef VIGIL_GUARDIAN_LOG_H
#define VIGIL_GUARDIAN_LOG_H

#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "outbox.h"

#ifdef __QNX__
#include <sys/slog2.h>
static slog2_buffer_t log_slog2;           /* NULL: not registered */
#else
enum { SLOG2_CRITICAL = 1, SLOG2_ERROR, SLOG2_WARNING, SLOG2_NOTICE, SLOG2_INFO };
#endif

#define LOG_CONSOLE_PRIORITY 49            /* the critical loop is at 50 */

static outbox_t log_console = OUTBOX_INITIALIZER;

/* Logs one line (no newline) with a SLOG2_* severity. Never blocks. */
__attribute__((format(printf, 2, 3)))
static void say(int severity, const char *fmt, ...)
{
    note_t n;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(n.line, sizeof n.line, fmt, ap);
    va_end(ap);
#ifdef __QNX__
    if (log_slog2)
        slog2c(log_slog2, 0, (uint8_t)severity, n.line);
#else
    (void)severity;
#endif
    outbox_put(&log_console, &n);
}

static void *log_console_thread(void *arg)
{
    (void)arg;
    /* Refused without privileges: then guardian is not real-time either. */
    struct sched_param sp = { .sched_priority = LOG_CONSOLE_PRIORITY };
    pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp);
    for (;;) {
        note_t n;
        outbox_take(&log_console, &n);
        printf("guardian: %s\n", n.line);
        fflush(stdout);
    }
    return NULL;
}

/* Returns 0 or an errno value. Without slog2 the console still works. */
static int log_start(void)
{
#ifdef __QNX__
    slog2_buffer_set_config_t cfg;
    memset(&cfg, 0, sizeof cfg);
    cfg.num_buffers     = 1;
    cfg.buffer_set_name = "guardian";
    cfg.verbosity_level = SLOG2_INFO;
    cfg.buffer_config[0].buffer_name = "events";
    cfg.buffer_config[0].num_pages   = 8;  /* 32 KB, several hundred lines */
    if (slog2_register(&cfg, &log_slog2, 0) == -1) {
        fprintf(stderr, "guardian: no slog2 (%s), console only\n", strerror(errno));
        log_slog2 = NULL;
    }
#endif
    pthread_t tid;
    return pthread_create(&tid, NULL, log_console_thread, NULL);
}

#endif /* VIGIL_GUARDIAN_LOG_H */
