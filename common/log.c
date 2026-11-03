#include "log.h"
#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <time.h>
#include <pthread.h>
#include <string.h>

static int g_worker_id = -1;
static pthread_mutex_t g_log_mutex = PTHREAD_MUTEX_INITIALIZER;

void log_set_worker_id(int id) {
    pthread_mutex_lock(&g_log_mutex);
    g_worker_id = id;
    pthread_mutex_unlock(&g_log_mutex);
}

int log_get_worker_id(void) {
    int id;
    pthread_mutex_lock(&g_log_mutex);
    id = g_worker_id;
    pthread_mutex_unlock(&g_log_mutex);
    return id;
}

void log_line(const char *tag, const char *fmt, ...) {
    time_t now = time(NULL);
    struct tm tm_buf;
    localtime_r(&now, &tm_buf);

    char time_str[16];
    snprintf(time_str, sizeof(time_str), "%02d:%02d:%02d",
             tm_buf.tm_hour, tm_buf.tm_min, tm_buf.tm_sec);

    char tag_str[64];
    if (tag && strcmp(tag, "WORKER") == 0) {
        int wid = log_get_worker_id();
        if (wid > 0) {
            snprintf(tag_str, sizeof(tag_str), "[WORKER %d]", wid);
        } else {
            snprintf(tag_str, sizeof(tag_str), "[WORKER]");
        }
    } else if (tag && tag[0] == '[') {
        snprintf(tag_str, sizeof(tag_str), "%s", tag);
    } else if (tag) {
        snprintf(tag_str, sizeof(tag_str), "[%s]", tag);
    } else {
        tag_str[0] = '\0';
    }

    pthread_mutex_lock(&g_log_mutex);
    if (tag_str[0]) {
        printf("[%s] %s ", time_str, tag_str);
    } else {
        printf("[%s] ", time_str);
    }

    va_list ap;
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);

    printf("\n");
    fflush(stdout);
    pthread_mutex_unlock(&g_log_mutex);
}
