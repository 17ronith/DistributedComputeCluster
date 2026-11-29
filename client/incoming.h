#ifndef INCOMING_H
#define INCOMING_H

#include "session.h"

int incoming_handle_line(struct session *s, const char *line);

#endif /* INCOMING_H */
