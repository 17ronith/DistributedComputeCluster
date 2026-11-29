#ifndef CMDS_H
#define CMDS_H

#include <stddef.h>

/* Return values for cmd_process:
 *  1: valid command generated in out_cmd, send to scheduler
 *  0: handled locally (help, empty line), no send
 * -1: local validation error, err_msg populated
 * -2: quit / exit requested
 */
int cmd_process(const char *input_line, char *out_cmd, size_t out_cap,
                char *err_msg, size_t err_cap);

#endif /* CMDS_H */
