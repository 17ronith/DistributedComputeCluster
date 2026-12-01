#include "drain.h"
#include "exec.h"
#include "../common/log.h"
#include <string.h>
#include <strings.h>
#include <signal.h>
#include <errno.h>
#include <unistd.h>

volatile sig_atomic_t drain_flag = 0;
static int drain_fired = 0;
static void (*drain_cb)(void) = NULL;

static void on_sigint(int sig) {
    (void)sig;
    drain_flag = 1;
}

void drain_init(void (*on_drain)(void)) {
    drain_cb = on_drain;
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_sigint;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;  /* no SA_RESTART */
    if (sigaction(SIGINT, &sa, NULL) < 0) {
        log_line("WORKER", "Could not install SIGINT handler: %s", strerror(errno));
    }
}

void drain_stdin_line(const char *line) {
    if (line == NULL)
        return;

    /* Trim leading whitespace, then accept only the standalone command. */
    while (*line == ' ' || *line == '\t') line++;
    if (strncasecmp(line, "drain", 5) == 0) {
        const char *tail = line + 5;
        while (*tail == ' ' || *tail == '\t' || *tail == '\r' || *tail == '\n')
            tail++;
        if (*tail == '\0')
            drain_flag = 1;
    }

    drain_check();
}

void drain_check(void) {
    if (drain_flag && !drain_fired) {
        drain_fired = 1;
        if (drain_cb) {
            drain_cb();
        }
    }
}