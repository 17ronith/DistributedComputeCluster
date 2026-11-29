#include "diag.h"
#include <string.h>
#include <stdio.h>
#include <signal.h>

const char *build_diagnosis(int id, int ok, int exit_code, int signal_number,
                            unsigned long peak_kb, int time_s, int ram_mb,
                            int has_kill_reason, enum kill_reason kill_reason,
                            uint64_t cpu_ms)
{
    (void)id;
    (void)peak_kb;

    static char reason[OSN_MAX_REASON];
    reason[0] = '\0';

    if (ok) {
        return "";
    }

    /* Worker-initiated kills take priority */
    if (has_kill_reason) {
        switch (kill_reason) {
            case KILL_CANCEL:
                snprintf(reason, sizeof(reason), "Cancelled by user");
                break;
            case KILL_PREEMPT:
                snprintf(reason, sizeof(reason), "Preempted by higher priority job");
                break;
            case KILL_MIGRATE:
                snprintf(reason, sizeof(reason), "Stopped for migration");
                break;
            case KILL_TIMEOUT:
                snprintf(reason, sizeof(reason), "Wall-clock timeout exceeded (%ds limit)", time_s);
                break;
            case KILL_OOM:
                snprintf(reason, sizeof(reason), "Memory limit exceeded (%d MB limit)", ram_mb);
                break;
            case KILL_DISCONNECT:
                snprintf(reason, sizeof(reason), "Worker disconnected");
                break;
            default:
                snprintf(reason, sizeof(reason), "Killed by worker (reason %d)", (int)kill_reason);
                break;
        }
        return reason;
    }

    /* Check if hard CPU limit was hit (SIGXCPU or SIGKILL with cpu_ms >= time_s * 1000) */
    if (signal_number == SIGXCPU ||
        (signal_number == SIGKILL && time_s > 0 && cpu_ms >= (uint64_t)time_s * 1000)) {
        snprintf(reason, sizeof(reason), "Wall-clock timeout exceeded (%ds limit)", time_s);
        return reason;
    }

    if (signal_number != 0) {
        if (signal_number == SIGSEGV) {
            snprintf(reason, sizeof(reason),
                     "Terminated by signal %d (SIGSEGV - Segmentation Fault)", SIGSEGV);
        } else if (signal_number == SIGFPE) {
            snprintf(reason, sizeof(reason),
                     "Terminated by signal %d (SIGFPE - Floating Point Exception)", SIGFPE);
        } else if (signal_number == SIGABRT) {
            snprintf(reason, sizeof(reason), "Terminated by signal %d (SIGABRT)", SIGABRT);
        } else if (signal_number == SIGBUS) {
            snprintf(reason, sizeof(reason), "Terminated by signal %d (SIGBUS)", SIGBUS);
        } else if (signal_number == SIGILL) {
            snprintf(reason, sizeof(reason), "Terminated by signal %d (SIGILL)", SIGILL);
        } else if (signal_number == SIGKILL) {
            snprintf(reason, sizeof(reason), "Terminated by signal %d (SIGKILL)", SIGKILL);
        } else if (signal_number == SIGTERM) {
            snprintf(reason, sizeof(reason), "Terminated by signal %d (SIGTERM)", SIGTERM);
        } else if (signal_number == SIGINT) {
            snprintf(reason, sizeof(reason), "Terminated by signal %d (SIGINT)", SIGINT);
        } else if (signal_number == SIGPIPE) {
            snprintf(reason, sizeof(reason), "Terminated by signal %d (SIGPIPE)", SIGPIPE);
        } else if (signal_number == SIGHUP) {
            snprintf(reason, sizeof(reason), "Terminated by signal %d (SIGHUP)", SIGHUP);
        } else if (signal_number == SIGQUIT) {
            snprintf(reason, sizeof(reason), "Terminated by signal %d (SIGQUIT)", SIGQUIT);
        }
#ifdef SIGXFSZ
        else if (signal_number == SIGXFSZ) {
            snprintf(reason, sizeof(reason), "Terminated by signal %d (SIGXFSZ)", SIGXFSZ);
        }
#endif
        else {
            snprintf(reason, sizeof(reason), "Terminated by signal %d (%s)",
                     signal_number, strsignal(signal_number));
        }
        return reason;
    }

    if (exit_code == 127) {
        snprintf(reason, sizeof(reason), "Exited with code 127 (command not found)");
    } else if (exit_code == 126) {
        snprintf(reason, sizeof(reason), "Exited with code 126 (command found but not executable)");
    } else if (exit_code >= 0) {
        snprintf(reason, sizeof(reason), "Exited with code %d", exit_code);
    } else {
        snprintf(reason, sizeof(reason), "Process terminated abnormally");
    }

    return reason;
}
