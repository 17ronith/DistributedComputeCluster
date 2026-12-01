#ifndef INCOMING_H
#define INCOMING_H

#include "session.h"

int incoming_handle_line(struct session *s, const char *line);

/* Handle everything buffered on the socket: text lines, plus the raw bytes
   that follow a LOGDATA header. Returns -1 on a protocol error. */
int incoming_process(struct session *s);

#endif /* INCOMING_H */
