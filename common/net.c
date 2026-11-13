#include "net.h"
#include "proto.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>


// Buffers


// Make room for "extra" more bytes, doubling the size as needed.
static void buf_reserve(struct buf *b, size_t extra) {
    if (b->len + extra <= b->cap) return;
    size_t cap = b->cap ? b->cap : 4096;
    while (cap < b->len + extra) cap *= 2;
    char *p = realloc(b->data, cap);
    if (!p) { perror("realloc"); abort(); }
    b->data = p;
    b->cap = cap;
}

void buf_append(struct buf *b, const void *p, size_t n) {
    if (n == 0) return;
    buf_reserve(b, n);
    memcpy(b->data + b->len, p, n);
    b->len += n;
}

void buf_consume(struct buf *b, size_t n) {
    if (n >= b->len) { b->len = 0; return; }
    memmove(b->data, b->data + n, b->len - n);
    b->len -= n;
}

void buf_reset(struct buf *b) { b->len = 0; }

void buf_free(struct buf *b) {
    free(b->data);
    b->data = NULL;
    b->len = b->cap = 0;
}


// Connections


void net_init(void) { signal(SIGPIPE, SIG_IGN); }

void conn_init(struct conn *c, int fd) {
    memset(c, 0, sizeof *c);
    c->fd = fd;
}

void conn_close(struct conn *c) {
    if (c->fd >= 0) close(c->fd);
    c->fd = -1;
    buf_free(&c->in);
    buf_free(&c->out);
}

int conn_fill(struct conn *c) {
    char tmp[16384];
    for (;;) {
        ssize_t n = read(c->fd, tmp, sizeof tmp);
        if (n > 0) {
            buf_append(&c->in, tmp, (size_t)n);
            if ((size_t)n < sizeof tmp) return 0;   // read everything for now
            continue;
        }
        if (n == 0) return -1;                        // other side closed
        if (errno == EINTR) continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK) return 0;
        return -1;
    }
}

int conn_flush(struct conn *c) {
    size_t sent = 0;
    while (sent < c->out.len) {
        ssize_t n = write(c->fd, c->out.data + sent, c->out.len - sent);
        if (n > 0) { sent += (size_t)n; continue; }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;   // socket full, try later
        buf_consume(&c->out, sent);
        return -1;
    }
    buf_consume(&c->out, sent);
    return 0;
}

int conn_pending(const struct conn *c) { return c->out.len > 0; }


// Binary frames


void frame_send2(struct conn *c, uint32_t type,
                 const void *head, uint32_t head_len,
                 const void *body, uint32_t body_len) {
    // Header is type + length, in network byte order.
    uint32_t hdr[2] = { htonl(type), htonl(head_len + body_len) };
    buf_append(&c->out, hdr, sizeof hdr);
    buf_append(&c->out, head, head_len);
    buf_append(&c->out, body, body_len);
}

void frame_send(struct conn *c, uint32_t type, const void *payload, uint32_t len) {
    frame_send2(c, type, payload, len, NULL, 0);
}

int frame_next(struct conn *c, uint32_t *type, struct buf *payload) {
    if (c->in.len < 8) return 0;
    uint32_t hdr[2];
    memcpy(hdr, c->in.data, sizeof hdr);
    uint32_t t = ntohl(hdr[0]), len = ntohl(hdr[1]);
    if (len > OSN_MAX_FRAME) return -1;
    if (c->in.len < 8 + (size_t)len) return 0;
    *type = t;
    buf_reset(payload);
    buf_append(payload, c->in.data + 8, len);
    buf_consume(&c->in, 8 + (size_t)len);
    return 1;
}


// Text lines


void line_sendf(struct conn *c, const char *fmt, ...) {
    char line[OSN_MAX_LINE];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(line, sizeof line - 1, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    if ((size_t)n > sizeof line - 2) n = (int)(sizeof line - 2);  // cut off if too long
    line[n++] = '\n';
    buf_append(&c->out, line, (size_t)n);
}

int line_next(struct conn *c, char *out, size_t cap) {
    char *nl = memchr(c->in.data, '\n', c->in.len);
    if (!nl) return c->in.len > OSN_MAX_LINE ? -1 : 0;
    size_t n = (size_t)(nl - c->in.data);
    size_t keep = n;
    if (keep > 0 && c->in.data[keep - 1] == '\r') keep--;   // ignore Windows-styl
    if (keep >= cap) return -1;
    memcpy(out, c->in.data, keep);
    out[keep] = '\0';
    buf_consume(&c->in, n + 1);
    return 1;
}

int raw_next(struct conn *c, size_t n, struct buf *out) {
    if (c->in.len < n) return 0;
    buf_reset(out);
    buf_append(out, c->in.data, n);
    buf_consume(&c->in, n);
    return 1;
}


// Sockets


int set_nonblock(int fd) {
    int fl = fcntl(fd, F_GETFL, 0);
    if (fl < 0) return -1;
    return fcntl(fd, F_SETFL, fl | O_NONBLOCK);
}

static int cloexec(int fd) {
    if (fd >= 0) fcntl(fd, F_SETFD, FD_CLOEXEC);
    return fd;
}

// Let several programs share the discovery port.
static void reuse(int fd) {
    int on = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof on);
#ifdef SO_REUSEPORT
    setsockopt(fd, SOL_SOCKET, SO_REUSEPORT, &on, sizeof on);
#endif
}

int tcp_listen(uint16_t port) {
     int fd = cloexec(socket(AF_INET, SOCK_STREAM, 0));
    if (fd < 0) return -1;
    int on = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof on);   // restart without "address in use"
    struct sockaddr_in a = { .sin_family = AF_INET,
                             .sin_port = htons(port),
                             .sin_addr.s_addr = htonl(INADDR_ANY) };
    if (bind(fd, (struct sockaddr *)&a, sizeof a) < 0 ||
        listen(fd, 64) < 0 || set_nonblock(fd) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

int tcp_accept(int lfd, char *ip, size_t iplen) {
    struct sockaddr_in a;
    socklen_t al = sizeof a;
        int fd = cloexec(accept(lfd, (struct sockaddr *)&a, &al));
    if (fd < 0) return -1;
    if (set_nonblock(fd) < 0) { close(fd); return -1; }
    if (ip && iplen) inet_ntop(AF_INET, &a.sin_addr, ip, (socklen_t)iplen);
    return fd;
}

int tcp_connect(const char *ip, uint16_t port) {
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(port) };
    if (inet_pton(AF_INET, ip, &a.sin_addr) != 1) return -1;
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    if (connect(fd, (struct sockaddr *)&a, sizeof a) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}


// Finding the scheduler (UDP)


int discovery_open(uint16_t disc_port) {
     int fd = cloexec(socket(AF_INET, SOCK_DGRAM, 0));
    if (fd < 0) return -1;
    reuse(fd);
    struct sockaddr_in a = { .sin_family = AF_INET,
                             .sin_port = htons(disc_port),
                             .sin_addr.s_addr = htonl(INADDR_ANY) };
    if (bind(fd, (struct sockaddr *)&a, sizeof a) < 0 || set_nonblock(fd) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

// Answer one "where are you?" with "OSN_SCHEDULER <port>".
void discovery_handle(int ufd, uint16_t tcp_port) {
    char msg[128];
    struct sockaddr_in from;
    socklen_t fl = sizeof from;
    ssize_t n = recvfrom(ufd, msg, sizeof msg - 1, 0, (struct sockaddr *)&from, &fl);
    if (n <= 0) return;
    msg[n] = '\0';
    if (strcmp(msg, OSN_DISCOVERY_REQUEST) != 0) return;   // not one of ours
    char reply[64];
    int len = snprintf(reply, sizeof reply, "%s %u", OSN_DISCOVERY_REPLY, tcp_port);
    sendto(ufd, reply, (size_t)len, 0, (struct sockaddr *)&from, fl);
}

static void send_request(int fd, in_addr_t addr, uint16_t port) {
    struct sockaddr_in to = { .sin_family = AF_INET,
                              .sin_port = htons(port),
                              .sin_addr.s_addr = addr };
    // Failing here is fine (e.g. no network); we just try the next address.
    sendto(fd, OSN_DISCOVERY_REQUEST, strlen(OSN_DISCOVERY_REQUEST), 0,
           (struct sockaddr *)&to, sizeof to);
}

int discover(uint16_t disc_port, char *ip_out, size_t iplen, uint16_t *port_out) {
    int fd = cloexec(socket(AF_INET, SOCK_DGRAM, 0));
    if (fd < 0) return -1;
    int on = 1;
    setsockopt(fd, SOL_SOCKET, SO_BROADCAST, &on, sizeof on);

    int found = -1;
    for (int attempt = 0; attempt < OSN_DISCOVERY_RETRIES && found < 0; attempt++) {
        send_request(fd, htonl(INADDR_BROADCAST), disc_port);
        // Also ask this machine directly, so testing on one laptop always works.
        send_request(fd, htonl(INADDR_LOOPBACK), disc_port);

        // Wait up to 2 s for a valid reply.
        int left = OSN_DISCOVERY_TIMEOUT_MS;
        while (left > 0 && found < 0) {
            struct pollfd p = { .fd = fd, .events = POLLIN };
            struct timespec t0, t1;
            clock_gettime(CLOCK_MONOTONIC, &t0);
            int r = poll(&p, 1, left);
            clock_gettime(CLOCK_MONOTONIC, &t1);
            left -= (int)((t1.tv_sec - t0.tv_sec) * 1000 +
                          (t1.tv_nsec - t0.tv_nsec) / 1000000);
            if (r < 0 && errno == EINTR) continue;
            if (r <= 0) break;

            char msg[128];
            struct sockaddr_in from;
            socklen_t fl = sizeof from;
            ssize_t n = recvfrom(fd, msg, sizeof msg - 1, 0, (struct sockaddr *)&from, &fl);
            if (n <= 0) continue;
            msg[n] = '\0';
            unsigned port = 0;
            char word[32];
            if (sscanf(msg, "%31s %u", word, &port) == 2 &&
                strcmp(word, OSN_DISCOVERY_REPLY) == 0 && port > 0 && port <= 65535) {
                // The scheduler's IP is wherever the reply came from.
                inet_ntop(AF_INET, &from.sin_addr, ip_out, (socklen_t)iplen);
                *port_out = (uint16_t)port;
                found = 0;
            }
        }
    }
    close(fd);
    return found;
}
