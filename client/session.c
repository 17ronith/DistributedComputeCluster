#include "session.h"
#include "../common/proto.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <unistd.h>
#include <errno.h>

static int validate_username(const char *s, char *err, size_t err_len)
{
    if (s == NULL || *s == '\0') {
        snprintf(err, err_len, "Username cannot be empty");
        return 0;
    }
    size_t len = strlen(s);
    if (len > OSN_MAX_USERNAME) {
        snprintf(err, err_len, "Username must be %d characters or less", OSN_MAX_USERNAME);
        return 0;
    }
    for (size_t i = 0; i < len; i++) {
        if (!isalnum((unsigned char)s[i]) && s[i] != '_' && s[i] != '-' && s[i] != '.') {
            snprintf(err, err_len, "Username contains invalid character '%c' (allowed: letters, digits, _, -, .)", s[i]);
            return 0;
        }
    }
    return 1;
}

int session_init(struct session *s, const char *cli_ip, int cli_port,
                 const char *cli_user, int disc_port)
{
    memset(s, 0, sizeof(*s));
    s->disc_port = disc_port;

    char discovered_ip[64] = "";
    uint16_t discovered_port = 0;

    int discovered = (discover((uint16_t)disc_port, discovered_ip, sizeof(discovered_ip), &discovered_port) == 0);

    if (discovered) {
        strncpy(s->host, discovered_ip, sizeof(s->host) - 1);
        s->port = discovered_port;
        printf("[Client] Discovered scheduler at %s:%d\n", s->host, s->port);
    } else if (cli_ip != NULL && cli_port > 0) {
        strncpy(s->host, cli_ip, sizeof(s->host) - 1);
        s->port = (uint16_t)cli_port;
        printf("[Client] Using fallback scheduler at %s:%d\n", s->host, s->port);
    } else {
        fprintf(stderr, "[Client] Error: Discovery failed and no fallback scheduler specified\n");
        return -1;
    }

    int fd = tcp_connect(s->host, s->port);
    if (fd < 0) {
        fprintf(stderr, "[Client] Error: Could not connect to %s:%d: %s\n",
                s->host, s->port, strerror(errno));
        return -1;
    }

    if (set_nonblock(fd) < 0) {
        fprintf(stderr, "[Client] Error: Could not make scheduler socket nonblocking: %s\n",
                strerror(errno));
        close(fd);
        return -1;
    }
    conn_init(&s->conn, fd);
    s->connected = 1;
    printf("[Client] Connected to Scheduler.\n");
    fflush(stdout);

    /* Login sequence */
    char user_buf[64] = "";
    int have_valid_user = 0;

    if (cli_user != NULL) {
        char err[128];
        if (validate_username(cli_user, err, sizeof(err))) {
            strncpy(user_buf, cli_user, sizeof(user_buf) - 1);
            have_valid_user = 1;
        } else {
            printf("[Client] Invalid -user '%s': %s\n", cli_user, err);
            fflush(stdout);
        }
    }

    while (!have_valid_user) {
        printf("Username: ");
        fflush(stdout);

        char line[128];
        if (fgets(line, sizeof(line), stdin) == NULL) {
            /* EOF on stdin during login -> clean exit */
            session_close(s);
            exit(0);
        }

        /* Strip trailing \r and \n */
        size_t l = strlen(line);
        while (l > 0 && (line[l - 1] == '\n' || line[l - 1] == '\r')) {
            line[--l] = '\0';
        }

        char err[128];
        if (validate_username(line, err, sizeof(err))) {
            strncpy(user_buf, line, sizeof(user_buf) - 1);
            have_valid_user = 1;
        } else {
            printf("[Client] %s\n", err);
            fflush(stdout);
        }
    }

    if (session_login(s, user_buf) < 0) {
        session_close(s);
        return -1;
    }

    return 0;
}

int session_login(struct session *s, const char *user)
{
    if (s == NULL || !s->connected) return -1;

    line_sendf(&s->conn, "%s %s", TXT_USER, user);
    if (conn_flush(&s->conn) < 0) {
        fprintf(stderr, "[Client] Could not send login to scheduler\n");
        return -1;
    }

    /* Wait synchronously for WELCOME or ERR. */
    while (s->connected) {
        if (conn_pending(&s->conn) && conn_flush(&s->conn) < 0) {
            fprintf(stderr, "[Client] Could not finish sending login to scheduler\n");
            return -1;
        }
        int n = conn_fill(&s->conn);

        char line[OSN_MAX_LINE];
        int r = line_next(&s->conn, line, sizeof(line));
        if (r < 0) {
            fprintf(stderr, "[Client] Protocol error during login\n");
            return -1;
        }
        if (r == 1) {
            if (strncmp(line, TXT_WELCOME, strlen(TXT_WELCOME)) == 0 &&
                (line[strlen(TXT_WELCOME)] == ' ' || line[strlen(TXT_WELCOME)] == '\0')) {
                strncpy(s->user, user, sizeof(s->user) - 1);
                s->logged_in = 1;
                printf("Logged in as %s.\n", s->user);
                fflush(stdout);
                return 0;
            } else if (strncmp(line, TXT_ERR, strlen(TXT_ERR)) == 0 &&
                       (line[strlen(TXT_ERR)] == ' ' || line[strlen(TXT_ERR)] == '\0')) {
                const char *msg = line + strlen(TXT_ERR);
                while (*msg && isspace((unsigned char)*msg)) msg++;
                printf("[Client] Login failed: %s\n", msg);
                fflush(stdout);
                return -1;
            }
        }
        if (n < 0) {
            fprintf(stderr, "[Client] Connection closed by scheduler during login\n");
            return -1;
        }
        usleep(10000); /* 10ms */
    }

    return -1;
}

int session_send(struct session *s, const char *cmd)
{
    if (s == NULL || !s->connected) return -1;

    line_sendf(&s->conn, "%s", cmd);
    /* A nonblocking flush may leave bytes queued; the main poll loop drains them. */
    if (conn_flush(&s->conn) < 0)
        return -1;
    s->pending_request = 1;
    s->log_raw_remaining = 0;
    if (strncmp(cmd, "LOGS ", 5) == 0) {
        int id = 0;
        char mode[16] = "";
        if (sscanf(cmd + 5, "%d %15s", &id, mode) >= 1 &&
            id > 0 && strcmp(mode, "-f") == 0) {
            s->following_job = id;
            s->unfollow_sent = 0;
        } else {
            s->following_job = 0;
            s->unfollow_sent = 0;
        }
    } else {
        s->following_job = 0;
        s->unfollow_sent = 0;
    }
    clock_gettime(CLOCK_MONOTONIC, &s->req_time);
    return 0;
}


int session_reconnect(struct session *s)
{
    if (s == NULL || s->user[0] == '\0')
        return -1;

    char username[sizeof s->user];
    snprintf(username, sizeof username, "%s", s->user);

    if (s->conn.fd >= 0)
        conn_close(&s->conn);
    s->connected = 0;
    s->logged_in = 0;
    s->pending_request = 0;
    s->following_job = 0;
    s->unfollow_sent = 0;
    s->log_raw_job = 0;
    s->log_raw_remaining = 0;

    char discovered_ip[sizeof s->host] = "";
    uint16_t discovered_port = 0;
    if (discover((uint16_t)s->disc_port, discovered_ip,
                 sizeof discovered_ip, &discovered_port) == 0) {
        snprintf(s->host, sizeof s->host, "%s", discovered_ip);
        s->port = discovered_port;
    }

    int fd = tcp_connect(s->host, s->port);
    if (fd < 0 || set_nonblock(fd) < 0) {
        if (fd >= 0) close(fd);
        return -1;
    }

    conn_init(&s->conn, fd);
    s->connected = 1;
    if (session_login(s, username) < 0) {
        session_close(s);
        return -1;
    }
    return 0;
}

void session_close(struct session *s)
{
    if (s != NULL && s->connected) {
        conn_close(&s->conn);
        s->connected = 0;
        s->logged_in = 0;
    }
}
