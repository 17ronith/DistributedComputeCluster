#ifndef NET_H
#define NET_H

#include <stddef.h>
#include <stdint.h>

// A growable byte array.
struct buf {
    char  *data;
    size_t len;
    size_t cap;
};

void buf_append(struct buf *b, const void *p, size_t n);
void buf_consume(struct buf *b, size_t n);   // remove n bytes from the front
void buf_reset(struct buf *b);               // empty it, keep the memory
void buf_free(struct buf *b);

struct conn {
    int        fd;
    struct buf in;
    struct buf out;
};

void net_init(void); // Call once at startup. Stops the program dying if the other side hangs up.

void conn_init(struct conn *c, int fd);
void conn_close(struct conn *c);
int  conn_fill(struct conn *c);              // read what's available. -1 = other side closed
int  conn_flush(struct conn *c);             // send what we can. -1 = error
int  conn_pending(const struct conn *c);     // 1 if there's still stuff to send

//   Binary frames (worker  & scheduler)  
void frame_send(struct conn *c, uint32_t type, const void *payload, uint32_t len);
void frame_send2(struct conn *c, uint32_t type,
                 const void *head, uint32_t head_len,
                 const void *body, uint32_t body_len);
int  frame_next(struct conn *c, uint32_t *type, struct buf *payload);

//  Text lines (client  & scheduler)  
// Works like printf; adds the newline for you.
void line_sendf(struct conn *c, const char *fmt, ...)
    __attribute__((format(printf, 2, 3)));
int  line_next(struct conn *c, char *out, size_t cap);
int  raw_next(struct conn *c, size_t n, struct buf *out);

//   Sockets  
int set_nonblock(int fd);
int tcp_listen(uint16_t port);                    // -1 on error
int tcp_accept(int lfd, char *ip, size_t iplen);  // -1 if nobody's waiting
int tcp_connect(const char *ip, uint16_t port);   // -1 on error


int  discovery_open(uint16_t disc_port);
void discovery_handle(int ufd, uint16_t tcp_port);

int  discover(uint16_t disc_port, char *ip_out, size_t iplen, uint16_t *port_out);

#endif 