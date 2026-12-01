#ifndef SESSION_H
#define SESSION_H

#include "../common/net.h"
#include <stdint.h>
#include <time.h>

struct session {
    struct conn conn;
    char user[32];
    char host[64];
    uint16_t port;
    int disc_port;
    int connected;
    int logged_in;
    int pending_request;
    int following_job;
    int unfollow_sent;
    int log_raw_job;
    size_t log_raw_remaining;
    struct timespec req_time;
};

int session_init(struct session *s, const char *cli_ip, int cli_port,
                 const char *cli_user, int disc_port);
int session_login(struct session *s, const char *user);
int session_send(struct session *s, const char *cmd);
int session_reconnect(struct session *s);
void session_close(struct session *s);

#endif /* SESSION_H */
