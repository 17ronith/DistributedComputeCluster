#ifndef DRAIN_H
#define DRAIN_H

#include <stddef.h>

/* Install SIGINT handler; callback fires on Ctrl+C */
void drain_init(void (*on_drain)(void));

/* Called from stdin line parser; accepts "drain" case-insensitively */
void drain_stdin_line(const char *line);

/* Call once per drain request; fires callback exactly once */
void drain_check(void);

#endif /* DRAIN_H */