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
