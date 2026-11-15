#ifndef TRANSFER_H
#define TRANSFER_H

#include <stddef.h>
#include "../common/proto.h"

int  transfer_begin(const struct msg_file_begin *fb);   // 0 means  ok, -1 means bad name or can't create
int  transfer_chunk(const char *data, size_t n);        // 0 means ok, -1 is write failed
// Finishes the file. Returns its path (copy it before the next transfer), or NULL if it went wrong
const char *transfer_end(void);
void transfer_cleanup(void);                           

#endif 