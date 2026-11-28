#include "diag.h"
#include "../common/proto.h"
#include <string.h>
#include <stdio.h>
#include <signal.h>
#include <stdlib.h>

/* Build a human-readable diagnosis from wait status and job params. */
const char *build_diagnosis(int id, int ok, int exit_code, int signal,
                            unsigned long peak_kb, int time_s, int ram_mb,
                            enum kill_reason kill_reason)
{
    static char reason[OSN_MAX_REASON]; /* static; caller copies if needed */
    reason[0] = '\0';

    if (!ok) {
        /* Worker-initiated kills take priority over natural exit/signal reasons */
        if (kill_reason != KILL_DISCONNECT) {
            switch (kill_reason) {
                case KILL_CANCEL:
                    snprintf(reason, OSN_MAX_REASON, "Cancelled by user");
                    break;
                case KILL_PREEMPT:
                    snprintf(reason, OSN_MAX_REASON,
                             "Preempted by higher priority job");
                    break;
                case KILL_MIGRATE:
                    snprintf(reason, OSN_MAX_REASON,
                             "Stopped for migration");
                    break;
                case KILL_TIMEOUT:
                    snprintf(reason, OSN_MAX_REASON,
                             "Wall-clock timeout exceeded (%d s limit)", time_s);
                    break;
                case KILL_OOM:
                    snprintf(reason, OSN_MAX_REASON,
                             "Memory limit exceeded (%d MB limit)", ram_mb);
                    break;
                default:
                    snprintf(reason, OSN_MAX_REASON,
                             "Killed (reason %d)", kill_reason);
                    break;
            }
            return reason;
        }

        /* Natural exit or signal-based exit (no worker kill reason or KILL_DISCONNECT) */
        if (exit_code == 127) {
            snprintf(reason, OSN_MAX_REASON,
                     "Exited with code 127 (command not found)");
        } else if (exit_code == 126) {
            snprintf(reason, OSN_MAX_REASON,
                     "Exited with code 126 (command found but not executable)");
        } else if (signal != 0) {
            /* signal-based exit */
            if (signal == SIGSEGV) {
                snprintf(reason, OSN_MAX_REASON,
                         "Terminated by signal 11 (SIGSEGV - Segmentation Fault)");
            } else if (signal == SIGFPE) {
                snprintf(reason, OSN_MAX_REASON,
                         "Terminated by signal 8 (SIGFPE - Floating Point Exception)");
            } else if (signal == SIGABRT) {
                snprintf(reason, OSN_MAX_REASON, "Terminated by signal 6 (SIGABRT)");
            } else if (signal == SIGBUS) {
                snprintf(reason, OSN_MAX_REASON, "Terminated by signal 7 (SIGBUS)");
            } else if (signal == SIGILL) {
                snprintf(reason, OSN_MAX_REASON, "Terminated by signal 4 (SIGILL)");
            } else if (signal == SIGKILL) {
                snprintf(reason, OSN_MAX_REASON,
                         "Terminated by signal 9 (SIGKILL)");
            } else if (signal == SIGTERM) {
                snprintf(reason, OSN_MAX_REASON,
                         "Terminated by signal 15 (SIGTERM)");
            } else if (signal == SIGINT) {
                snprintf(reason, OSN_MAX_REASON,
                         "Terminated by signal 2 (SIGINT)");
            } else if (signal == SIGPIPE) {
                snprintf(reason, OSN_MAX_REASON, "Terminated by signal 13 (SIGPIPE)");
            } else if (signal == SIGHUP) {
                snprintf(reason, OSN_MAX_REASON, "Terminated by signal 1 (SIGHUP)");
            } else if (signal == SIGQUIT) {
                snprintf(reason, OSN_MAX_REASON, "Terminated by signal 3 (SIGQUIT)");
            } else if (signal == SIGXCPU) {
                snprintf(reason, OSN_MAX_REASON,
                         "Wall-clock timeout exceeded (%d s limit)", time_s);
            } else {
                snprintf(reason, OSN_MAX_REASON,
                         "Terminated by signal %d (%s)", signal, strsignal(signal));
            }
        } else if (exit_code != 0) {
            snprintf(reason, OSN_MAX_REASON, "Exited with code %d", exit_code);
        } else if (kill_reason == KILL_DISCONNECT) {
            snprintf(reason, OSN_MAX_REASON, "Worker disconnected");
        } else {
            snprintf(reason, OSN_MAX_REASON, "process terminated");
        }
    }

    /* Truncate to < 192 bytes - static buffer already limited by OSN_MAX_REASON */
    return reason;
}