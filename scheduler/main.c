#include "scheduler.h"
#include "log.h"
 
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
 
enum algo   g_algo;
struct peer g_peers[MAX_PEERS];
 
static void usage(void) {
    fprintf(stderr, "Usage: ./scheduler <port> <FIFO|PRIORITY> [-discovery-port <port>]\n");
    exit(1);
}
 
static int parse_port(const char *s) {  // opening up tcp and udp discovery ports 
    char *end;
    long v = strtol(s, &end, 10);
    if (*end || v < 1 || v > 65535) return -1;
    return (int)v;
}
 
int main(int argc, char **argv) {
    if (argc != 3 && argc != 5) usage();
    int port = parse_port(argv[1]);
    if (port < 0) usage();
    if (strcmp(argv[2], "FIFO") == 0) g_algo = ALGO_FIFO;
    else if (strcmp(argv[2], "PRIORITY") == 0) g_algo = ALGO_PRIORITY;
    else usage();
 
    int disc_port = OSN_DISCOVERY_DEFAULT_PORT;
    if (argc == 5) {
        if (strcmp(argv[3], "-discovery-port") != 0) usage();
        disc_port = parse_port(argv[4]);
        if (disc_port < 0) usage();
    }
 
    net_init();
    setvbuf(stdout, NULL, _IOLBF, 0);   // print log lines straight away
 
    int lfd = tcp_listen((uint16_t)port);
    if (lfd < 0) { perror("listen"); return 1; }
    log_line("SCHEDULER", "Started on port %d. Algorithm: %s", port, argv[2]);
 
    int ufd = discovery_open((uint16_t)disc_port);
    if (ufd < 0) log_line("SCHEDULER", "WARNING: could not open discovery on UDP port %d", disc_port);
    else log_line("SCHEDULER", "Discovery responder listening on UDP port %d.", disc_port);
    log_line("SCHEDULER", "Listening for incoming connections...");
 
    // fds[0] = TCP listener, fds[1] = discovery, then one per connected peer.
    struct pollfd fds[2 + MAX_PEERS];
    int which[2 + MAX_PEERS];   // which peer each pollfd belongs to
 
    for (;;) {
        int n = 0;
        fds[n++] = (struct pollfd){ .fd = lfd, .events = POLLIN };
        fds[n++] = (struct pollfd){ .fd = ufd, .events = POLLIN };   // -1 is ignored by poll
        for (int i = 0; i < MAX_PEERS; i++) {
            if (!g_peers[i].used) continue;
            short ev = POLLIN;
            if (conn_pending(&g_peers[i].c)) ev |= POLLOUT;
            which[n] = i;
            fds[n++] = (struct pollfd){ .fd = g_peers[i].c.fd, .events = ev };
        }
 
        // Wake at least every 200 ms so the once-a-second scheduling pass runs on time.
        poll(fds, (nfds_t)n, 200);
 
        if (fds[0].revents & POLLIN) peer_accept(lfd);
        if (fds[1].revents & POLLIN) discovery_handle(ufd, (uint16_t)port);
        for (int k = 2; k < n; k++) {
            int i = which[k];
            if (!g_peers[i].used) continue;   // closed earlier in this round
            if (fds[k].revents & (POLLIN | POLLHUP | POLLERR)) peer_readable(i);
            if (g_peers[i].used && (fds[k].revents & POLLOUT) &&
                conn_flush(&g_peers[i].c) < 0)
                peer_close(i);
        }
        workers_check();
        cron_tick();
        sched_maybe_run();
 
        // Send anything the handlers or the pass queued up.
        for (int i = 0; i < MAX_PEERS; i++)
            if (g_peers[i].used && conn_pending(&g_peers[i].c) &&
                conn_flush(&g_peers[i].c) < 0)
                peer_close(i);
    }
}
 