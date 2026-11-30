#ifndef SHA1_H
#define SHA1_H

#include <stddef.h>
#include <stdint.h>

struct sha1_ctx {
    uint32_t h[5];
    uint64_t bytes;
    unsigned char block[64];
    size_t used;
};

void sha1_init(struct sha1_ctx *c);
void sha1_update(struct sha1_ctx *c, const void *data, size_t n);
void sha1_final(struct sha1_ctx *c, char hex[41]);   // 40 hex chars + '\0'

// Hash a whole file wher 0 = ok, -1 = couldn't read it
int sha1_file(const char *path, char hex[41]);

#endif // SHA1_H