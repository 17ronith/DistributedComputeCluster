/* lru_c.c - ~0.68 MB, pattern C */
#include <stdio.h>
#include <stdlib.h>

int main(void) {
    printf("lru_c\n");
    fflush(stdout);

    /* ~0.68 MB of initialized data with pattern C */
    size_t size = 680 * 1024;
    unsigned char *p = (unsigned char *)malloc(size);
    if (!p) {
        fprintf(stderr, "lru_c: malloc failed\n");
        return 1;
    }
    /* Fill with pattern C - different byte pattern */
    for (size_t i = 0; i < size; i++) {
        p[i] = (unsigned char)((i * 13) % 256);
    }

    /* Touch the memory to make sure it's kept */
    volatile unsigned char v = p[0];
    (void)v;

    /* Print address to verify content */
    printf("lru_c allocated %zu bytes at %p\n", size, (void *)p);
    fflush(stdout);

    free(p);
    return 0;
}