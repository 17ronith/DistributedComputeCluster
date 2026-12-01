#include "incoming.h"
#include "ui.h"
#include "../common/proto.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>

int incoming_handle_line(struct session *s, const char *line)
{
    if (line == NULL || *line == '\0') return 0;

    /* 1. Asynchronous EVENT */
    if (strncmp(line, TXT_EVENT, strlen(TXT_EVENT)) == 0 &&
        (line[strlen(TXT_EVENT)] == ' ' || line[strlen(TXT_EVENT)] == '\0')) {
        const char *text = line + strlen(TXT_EVENT);
        while (*text && isspace((unsigned char)*text)) text++;
        ui_event(text);
        return 0;
    }

    /* 2. Multi-line LINE */
    if (strncmp(line, TXT_LINE, strlen(TXT_LINE)) == 0 &&
        (line[strlen(TXT_LINE)] == ' ' || line[strlen(TXT_LINE)] == '\0')) {
        const char *text = line + strlen(TXT_LINE);
        while (*text && isspace((unsigned char)*text)) text++;
        ui_verbatim(text);
        return 0;
    }

    /* 3. Multi-line END */
    if (strcmp(line, TXT_END) == 0) {
        s->pending_request = 0;
        ui_show_prompt();
        return 0;
    }

    /* 4. OK replies */
    if (strncmp(line, TXT_OK, strlen(TXT_OK)) == 0 &&
        (line[strlen(TXT_OK)] == ' ' || line[strlen(TXT_OK)] == '\0')) {
        const char *rest = line + strlen(TXT_OK);
        while (*rest && isspace((unsigned char)*rest)) rest++;

        if (strncmp(rest, TXT_SUBMITTED, strlen(TXT_SUBMITTED)) == 0 &&
            (rest[strlen(TXT_SUBMITTED)] == ' ' || rest[strlen(TXT_SUBMITTED)] == '\0')) {
            const char *sub = rest + strlen(TXT_SUBMITTED);
            while (*sub && isspace((unsigned char)*sub)) sub++;

            char id_str[32] = "";
            char state_str[32] = "";
            char deps_str[256] = "";

            int parsed = sscanf(sub, "%31s %31s %255s", id_str, state_str, deps_str);
            if (parsed >= 2 && strcmp(state_str, "WAITING") == 0 && parsed >= 3) {
                char msg[512];
                snprintf(msg, sizeof(msg), "Job submitted. (WAITING on Job %s)", deps_str);
                ui_info(msg);
            } else {
                ui_info("Job submitted.");
            }
            if (id_str[0] != '\0') {
                char id_msg[64];
                snprintf(id_msg, sizeof(id_msg), "Job ID assigned: %s", id_str);
                ui_info(id_msg);
            }
        } else if (strncmp(rest, TXT_CRON " ", strlen(TXT_CRON) + 1) == 0) {
            /* "OK CRON <template_id> <every_s>" from a submit with -every */
            int cron_id = 0, every = 0;
            char msg[128];
            if (sscanf(rest + strlen(TXT_CRON) + 1, "%d %d", &cron_id, &every) == 2)
                snprintf(msg, sizeof(msg),
                         "Recurring job registered. Cron ID assigned: %d (every %d s)",
                         cron_id, every);
            else
                snprintf(msg, sizeof(msg), "Recurring job registered.");
            ui_info(msg);
        } else {
            ui_reply_ok(rest);
        }

        s->pending_request = 0;
        ui_show_prompt();
        return 0;
    }

    /* 5. ERR replies */
    if (strncmp(line, TXT_ERR, strlen(TXT_ERR)) == 0 &&
        (line[strlen(TXT_ERR)] == ' ' || line[strlen(TXT_ERR)] == '\0')) {
        const char *msg = line + strlen(TXT_ERR);
        while (*msg && isspace((unsigned char)*msg)) msg++;

        if (strcmp(msg, TXT_QUEUE_FULL) == 0) {
            ui_info("The job queue is full. Try again later.");
        } else {
            ui_error(msg);
        }

        s->pending_request = 0;
        ui_show_prompt();
        return 0;
    }

    /* Fallback / other lines */
    ui_verbatim(line);
    return 0;
}

/* "LOGEND <id>" or "LOGEND <id> <footer>": the logs request is over. */
static void handle_logend(struct session *s, const char *rest)
{
    while (*rest && !isspace((unsigned char)*rest)) rest++;   /* skip the id */
    while (*rest && isspace((unsigned char)*rest)) rest++;
    if (*rest) ui_verbatim(rest);

    s->following_job = 0;
    s->unfollow_sent = 0;
    s->pending_request = 0;
    ui_show_prompt();
}

int incoming_process(struct session *s)
{
    struct buf *in = &s->conn.in;

    for (;;) {
        /* Raw log bytes come first: they may contain anything, even newlines. */
        if (s->log_raw_remaining > 0) {
            if (in->len == 0) return 0;
            size_t n = in->len < s->log_raw_remaining ? in->len : s->log_raw_remaining;
            fwrite(in->data, 1, n, stdout);
            fflush(stdout);
            buf_consume(in, n);
            s->log_raw_remaining -= n;
            continue;
        }

        char line[OSN_MAX_LINE];
        int r = line_next(&s->conn, line, sizeof(line));
        if (r < 0) return -1;
        if (r == 0) return 0;

        size_t dl = strlen(TXT_LOGDATA), el = strlen(TXT_LOGEND);
        if (strncmp(line, TXT_LOGDATA, dl) == 0 && line[dl] == ' ') {
            int id = 0;
            unsigned long long n = 0;
            if (sscanf(line + dl + 1, "%d %llu", &id, &n) != 2) return -1;
            s->log_raw_job = id;
            s->log_raw_remaining = (size_t)n;
        } else if (strncmp(line, TXT_LOGEND, el) == 0 &&
                   (line[el] == ' ' || line[el] == '\0')) {
            handle_logend(s, line + el);
        } else {
            incoming_handle_line(s, line);
        }
    }
}
