#include "cmds.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <errno.h>
#include <unistd.h>
#include <sys/stat.h>
#include <limits.h>

static int parse_pos_int(const char *s, int *out)
{
    if (s == NULL || *s == '\0') return 0;
    char *end;
    errno = 0;
    long v = strtol(s, &end, 10);
    if (errno == ERANGE || *end != '\0' || v <= 0 || v > INT_MAX) {
        return 0;
    }
    *out = (int)v;
    return 1;
}

static int parse_nonneg_int(const char *s, int *out)
{
    if (s == NULL || *s == '\0') return 0;
    char *end;
    errno = 0;
    long v = strtol(s, &end, 10);
    if (errno == ERANGE || *end != '\0' || v < 0 || v > INT_MAX) {
        return 0;
    }
    *out = (int)v;
    return 1;
}

static int validate_depends_on(const char *list)
{
    if (list == NULL || *list == '\0')
        return 0;

    /* Accept comma-separated positive job IDs or group IDs prefixed by g. */
    const char *p = list;
    while (*p != '\0') {
        if (*p == 'g')
            p++;
        if (!isdigit((unsigned char)*p))
            return 0;

        unsigned long value = 0;
        while (isdigit((unsigned char)*p)) {
            unsigned int digit = (unsigned int)(*p - '0');
            if (value > (unsigned long)(INT_MAX - digit) / 10UL)
                return 0;
            value = value * 10UL + digit;
            p++;
        }
        if (value == 0)
            return 0;

        if (*p == ',') {
            p++;
            if (*p == '\0')
                return 0; /* trailing comma */
        } else if (*p != '\0') {
            return 0;
        }
    }
    return 1;
}

static void print_help(void)
{
    printf("Available commands:\n");
    printf("  nodes\n");
    printf("  submit <binary> -cores N -ram MB -time S -prio P [options]\n");
    printf("         Required flags:\n");
    printf("           -cores N     (>= 1)\n");
    printf("           -ram MB      (>= 1)\n");
    printf("           -time S      (>= 1)\n");
    printf("           -prio P      (1..3)\n");
    printf("         Optional flags:\n");
    printf("           -gpu N       (>= 0)\n");
    printf("           -group ID    (>= 1)\n");
    printf("           -depends-on  (comma-separated list, e.g. 1,2,g3)\n");
    printf("           -preemptible (flag without value)\n");
    printf("           -every S     (recurring interval in seconds)\n");
    printf("  status <job_id>\n");
    printf("  cancel <job_id>\n");
    printf("  logs <job_id> [-f]\n");
    printf("  migrate <job_id>\n");
    printf("  crons\n");
    printf("  cancel-cron <cron_id>\n");
    printf("  help\n");
    printf("  exit / quit\n");
    fflush(stdout);
}

int cmd_process(const char *input_line, char *out_cmd, size_t out_cap,
                char *err_msg, size_t err_cap)
{
    if (out_cmd == NULL || out_cap == 0 || err_msg == NULL || err_cap == 0)
        return -1;
    out_cmd[0] = '\0';
    if (input_line == NULL) return 0;

    size_t in_len = strlen(input_line);
    if (in_len > 4000) {
        snprintf(err_msg, err_cap, "Command line exceeds 4000 bytes limit");
        return -1;
    }

    /* Trim leading whitespace */
    const char *p = input_line;
    while (*p && isspace((unsigned char)*p)) p++;
    if (*p == '\0') {
        /* Empty line */
        return 0;
    }

    char copy[4096];
    strncpy(copy, p, sizeof(copy) - 1);
    copy[sizeof(copy) - 1] = '\0';

    /* Trim trailing whitespace */
    char *end = copy + strlen(copy) - 1;
    while (end >= copy && isspace((unsigned char)*end)) {
        *end = '\0';
        end--;
    }

    /* Extract command verb */
    char *saveptr;
    char *verb = strtok_r(copy, " \t", &saveptr);
    if (verb == NULL) return 0;

    if (strcmp(verb, "help") == 0) {
        print_help();
        return 0;
    }

    if (strcmp(verb, "exit") == 0 || strcmp(verb, "quit") == 0) {
        return -2;
    }

    if (strcmp(verb, "nodes") == 0) {
        if (strtok_r(NULL, " \t", &saveptr) != NULL) {
            snprintf(err_msg, err_cap, "Usage: nodes");
            return -1;
        }
        snprintf(out_cmd, out_cap, "NODES");
        return 1;
    }

    if (strcmp(verb, "status") == 0) {
        char *id_str = strtok_r(NULL, " \t", &saveptr);
        int id;
        if (!parse_pos_int(id_str, &id)) {
            snprintf(err_msg, err_cap, "Invalid job ID");
            return -1;
        }
        if (strtok_r(NULL, " \t", &saveptr) != NULL) {
            snprintf(err_msg, err_cap, "Usage: status <job_id>");
            return -1;
        }
        snprintf(out_cmd, out_cap, "STATUS %d", id);
        return 1;
    }

    if (strcmp(verb, "cancel") == 0) {
        char *id_str = strtok_r(NULL, " \t", &saveptr);
        int id;
        if (!parse_pos_int(id_str, &id)) {
            snprintf(err_msg, err_cap, "Invalid job ID");
            return -1;
        }
        if (strtok_r(NULL, " \t", &saveptr) != NULL) {
            snprintf(err_msg, err_cap, "Usage: cancel <job_id>");
            return -1;
        }
        snprintf(out_cmd, out_cap, "CANCEL %d", id);
        return 1;
    }

    if (strcmp(verb, "logs") == 0) {
        char *id_str = strtok_r(NULL, " \t", &saveptr);
        char *mode = strtok_r(NULL, " \t", &saveptr);
        int id;
        if (!parse_pos_int(id_str, &id)) {
            snprintf(err_msg, err_cap, "Invalid job ID");
            return -1;
        }
        if (mode != NULL && strcmp(mode, "-f") != 0) {
            snprintf(err_msg, err_cap, "The only logs option is -f");
            return -1;
        }
        if (strtok_r(NULL, " \t", &saveptr) != NULL) {
            snprintf(err_msg, err_cap, "Usage: logs <job_id> [-f]");
            return -1;
        }
        snprintf(out_cmd, out_cap, mode ? "LOGS %d -f" : "LOGS %d", id);
        return 1;
    }

    if (strcmp(verb, "migrate") == 0) {
        char *id_str = strtok_r(NULL, " \t", &saveptr);
        int id;
        if (!parse_pos_int(id_str, &id)) {
            snprintf(err_msg, err_cap, "Invalid job ID");
            return -1;
        }
        if (strtok_r(NULL, " \t", &saveptr) != NULL) {
            snprintf(err_msg, err_cap, "Usage: migrate <job_id>");
            return -1;
        }
        snprintf(out_cmd, out_cap, "MIGRATE %d", id);
        return 1;
    }

    if (strcmp(verb, "crons") == 0) {
        if (strtok_r(NULL, " \t", &saveptr) != NULL) {
            snprintf(err_msg, err_cap, "Usage: crons");
            return -1;
        }
        snprintf(out_cmd, out_cap, "CRONS");
        return 1;
    }

    if (strcmp(verb, "cancel-cron") == 0) {
        char *id_str = strtok_r(NULL, " \t", &saveptr);
        int id;
        if (!parse_pos_int(id_str, &id)) {
            snprintf(err_msg, err_cap, "Invalid cron ID");
            return -1;
        }
        if (strtok_r(NULL, " \t", &saveptr) != NULL) {
            snprintf(err_msg, err_cap, "Usage: cancel-cron <cron_id>");
            return -1;
        }
        snprintf(out_cmd, out_cap, "CANCEL_CRON %d", id);
        return 1;
    }

    if (strcmp(verb, "submit") == 0) {
        char *binary = strtok_r(NULL, " \t", &saveptr);
        if (binary == NULL) {
            snprintf(err_msg, err_cap, "submit requires a binary path and flags");
            return -1;
        }

        /* Binary containing '/' must exist and be readable regular file */
        char resolved_bin[PATH_MAX];
        if (strchr(binary, '/') != NULL) {
            struct stat st;
            if (stat(binary, &st) < 0 || !S_ISREG(st.st_mode) || access(binary, R_OK) != 0) {
                snprintf(err_msg, err_cap, "Binary file '%s' not found or not readable", binary);
                return -1;
            }
            if (realpath(binary, resolved_bin) == NULL) {
                snprintf(err_msg, err_cap, "Could not resolve binary path '%s'", binary);
                return -1;
            }
        } else {
            snprintf(resolved_bin, sizeof(resolved_bin), "%s", binary);
        }

        int cores = -1, ram = -1, tm = -1, prio = -1, gpu = 0, group = 0, every = -1;
        int has_cores = 0, has_ram = 0, has_time = 0, has_prio = 0;
        int has_gpu = 0, has_group = 0, has_preemptible = 0, has_depends = 0, has_every = 0;
        char depends_list[1024] = "";

        char *token;
        while ((token = strtok_r(NULL, " \t", &saveptr)) != NULL) {
            if (strcmp(token, "-preemptible") == 0) {
                if (has_preemptible) {
                    snprintf(err_msg, err_cap, "Duplicate flag -preemptible");
                    return -1;
                }
                has_preemptible = 1;
                continue;
            }

            char *val = strtok_r(NULL, " \t", &saveptr);
            if (val == NULL) {
                snprintf(err_msg, err_cap, "Missing value for flag '%s'", token);
                return -1;
            }

            if (strcmp(token, "-cores") == 0) {
                if (has_cores) {
                    snprintf(err_msg, err_cap, "Duplicate flag -cores");
                    return -1;
                }
                if (!parse_pos_int(val, &cores)) {
                    snprintf(err_msg, err_cap, "-cores requires a positive integer");
                    return -1;
                }
                has_cores = 1;
            } else if (strcmp(token, "-ram") == 0) {
                if (has_ram) {
                    snprintf(err_msg, err_cap, "Duplicate flag -ram");
                    return -1;
                }
                if (!parse_pos_int(val, &ram)) {
                    snprintf(err_msg, err_cap, "-ram requires a positive integer (MB)");
                    return -1;
                }
                has_ram = 1;
            } else if (strcmp(token, "-time") == 0) {
                if (has_time) {
                    snprintf(err_msg, err_cap, "Duplicate flag -time");
                    return -1;
                }
                if (!parse_pos_int(val, &tm)) {
                    snprintf(err_msg, err_cap, "-time requires a positive integer (seconds)");
                    return -1;
                }
                has_time = 1;
            } else if (strcmp(token, "-prio") == 0) {
                if (has_prio) {
                    snprintf(err_msg, err_cap, "Duplicate flag -prio");
                    return -1;
                }
                if (!parse_pos_int(val, &prio) || prio < 1 || prio > 3) {
                    snprintf(err_msg, err_cap, "-prio must be 1, 2, or 3");
                    return -1;
                }
                has_prio = 1;
            } else if (strcmp(token, "-gpu") == 0) {
                if (has_gpu) {
                    snprintf(err_msg, err_cap, "Duplicate flag -gpu");
                    return -1;
                }
                if (!parse_nonneg_int(val, &gpu)) {
                    snprintf(err_msg, err_cap, "-gpu requires a non-negative integer");
                    return -1;
                }
                has_gpu = 1;
            } else if (strcmp(token, "-group") == 0) {
                if (has_group) {
                    snprintf(err_msg, err_cap, "Duplicate flag -group");
                    return -1;
                }
                if (!parse_pos_int(val, &group)) {
                    snprintf(err_msg, err_cap, "-group requires a positive integer ID");
                    return -1;
                }
                has_group = 1;
            } else if (strcmp(token, "-depends-on") == 0) {
                if (has_depends) {
                    snprintf(err_msg, err_cap, "Duplicate flag -depends-on");
                    return -1;
                }
                if (!validate_depends_on(val)) {
                    snprintf(err_msg, err_cap, "-depends-on requires a comma-separated list like 1,2,g3");
                    return -1;
                }
                strncpy(depends_list, val, sizeof(depends_list) - 1);
                has_depends = 1;
            } else if (strcmp(token, "-every") == 0) {
                if (has_every) {
                    snprintf(err_msg, err_cap, "Duplicate flag -every");
                    return -1;
                }
                if (!parse_pos_int(val, &every)) {
                    snprintf(err_msg, err_cap, "-every requires a positive integer (seconds)");
                    return -1;
                }
                has_every = 1;
            } else {
                snprintf(err_msg, err_cap, "Unknown flag '%s'", token);
                return -1;
            }
        }

        /* Check required flags */
        if (!has_cores || !has_ram || !has_time || !has_prio) {
            snprintf(err_msg, err_cap, "Missing required flags (-cores, -ram, -time, -prio)");
            return -1;
        }

        /* Mutual exclusion: -every and -depends-on */
        if (has_every && has_depends) {
            snprintf(err_msg, err_cap, "-every cannot be used with -depends-on");
            return -1;
        }

        /* Build normalized SUBMIT command line */
        int offset = snprintf(out_cmd, out_cap, "SUBMIT %s -cores %d -ram %d -time %d -prio %d",
                              resolved_bin, cores, ram, tm, prio);

        if (has_gpu && offset < (int)out_cap) {
            offset += snprintf(out_cmd + offset, out_cap - offset, " -gpu %d", gpu);
        }
        if (has_group && offset < (int)out_cap) {
            offset += snprintf(out_cmd + offset, out_cap - offset, " -group %d", group);
        }
        if (has_depends && offset < (int)out_cap) {
            offset += snprintf(out_cmd + offset, out_cap - offset, " -depends-on %s", depends_list);
        }
        if (has_preemptible && offset < (int)out_cap) {
            offset += snprintf(out_cmd + offset, out_cap - offset, " -preemptible");
        }
        if (has_every && offset < (int)out_cap) {
            offset += snprintf(out_cmd + offset, out_cap - offset, " -every %d", every);
        }
        if (offset < 0 || (size_t)offset >= out_cap) {
            if (out_cap > 0)
                out_cmd[0] = '\0';
            snprintf(err_msg, err_cap, "Submit command is too long");
            return -1;
        }

        return 1;
    }

    snprintf(err_msg, err_cap, "Unknown command '%s'. Type 'help' for available commands.", verb);
    return -1;
}
