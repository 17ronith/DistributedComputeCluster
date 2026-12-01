#include "diag.h"

#include <signal.h>
#include <stdio.h>
#include <string.h>

static const char *signal_name_and_description(int signal_number)
{
    switch (signal_number) {
    case SIGHUP:  return "SIGHUP - Hangup";
    case SIGINT:  return "SIGINT - Interrupt";
    case SIGQUIT: return "SIGQUIT - Quit";
    case SIGILL:  return "SIGILL - Illegal Instruction";
    case SIGABRT: return "SIGABRT - Aborted";
    case SIGFPE:  return "SIGFPE - Floating Point Exception";
    case SIGKILL: return "SIGKILL - Killed";
    case SIGSEGV: return "SIGSEGV - Segmentation Fault";
    case SIGPIPE: return "SIGPIPE - Broken Pipe";
    case SIGALRM: return "SIGALRM - Alarm Clock";
    case SIGTERM: return "SIGTERM - Terminated";
#ifdef SIGBUS
    case SIGBUS:  return "SIGBUS - Bus Error";
#endif
#ifdef SIGTRAP
    case SIGTRAP: return "SIGTRAP - Trace/Breakpoint Trap";
#endif
#ifdef SIGXCPU
    case SIGXCPU: return "SIGXCPU - CPU Time Limit Exceeded";
#endif
#ifdef SIGXFSZ
    case SIGXFSZ: return "SIGXFSZ - File Size Limit Exceeded";
#endif
#ifdef SIGSYS
    case SIGSYS:  return "SIGSYS - Bad System Call";
#endif
    default:      return NULL;
    }
}

/* Build a human-readable diagnosis from wait status and worker kill metadata. */
const char *build_diagnosis(int id, int ok, int exit_code, int signal_number,
                            unsigned long peak_kb, int time_s, int ram_mb,
                            int has_kill_reason, enum kill_reason kill_reason,
                            uint64_t cpu_ms)
{
    static char reason[OSN_MAX_REASON];
    const char *signal_description;

    reason[0] = '\0';
    (void)peak_kb;
    (void)cpu_ms;

    if (ok)
        return reason;

    /* A worker-requested reason always takes precedence over wait status. */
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
            snprintf(reason, sizeof(reason),
                     "Wall-clock timeout exceeded (%ds limit)", time_s);
            break;
        case KILL_OOM:
            snprintf(reason, sizeof(reason),
                     "Memory limit exceeded (%d MB limit)", ram_mb);
            break;
        case KILL_DISCONNECT:
            snprintf(reason, sizeof(reason),
                     "Worker disconnected while job %d was running", id);
            break;
        default:
            snprintf(reason, sizeof(reason),
                     "Worker terminated the job (unknown kill reason %d)",
                     (int)kill_reason);
            break;
        }
        return reason;
    }

    /* RLIMIT_CPU delivers SIGXCPU; the assignment specifies timeout wording. */
#ifdef SIGXCPU
    if (signal_number == SIGXCPU) {
        snprintf(reason, sizeof(reason),
                 "Wall-clock timeout exceeded (%ds limit)", time_s);
        return reason;
    }
#endif

    if (exit_code == 127) {
        snprintf(reason, sizeof(reason),
                 "Exited with code 127 (command not found)");
        return reason;
    }
    if (exit_code == 126) {
        snprintf(reason, sizeof(reason),
                 "Exited with code 126 (command found but not executable)");
        return reason;
    }

    if (signal_number != 0) {
        signal_description = signal_name_and_description(signal_number);
        if (signal_description != NULL) {
            snprintf(reason, sizeof(reason), "Terminated by signal %d (%s)",
                     signal_number, signal_description);
        } else {
            snprintf(reason, sizeof(reason), "Terminated by signal %d",
                     signal_number);
        }
        return reason;
    }

    if (exit_code != 0) {
        snprintf(reason, sizeof(reason), "Exited with code %d", exit_code);
        return reason;
    }

    snprintf(reason, sizeof(reason),
             "Process failed without an exit status or signal");
    return reason;
}
