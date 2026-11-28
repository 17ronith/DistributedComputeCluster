/* lru_b.c - ~0.72 MB, pattern B */
#include <stdio.h>
#include <stdlib.h>

int main(void) {
    printf("lru_b\n");
    fflush(stdout);

    /* ~0.72 MB of initialized data with pattern B */
    size_t size = 720 * 1024;
    unsigned char *p = (unsigned char *)malloc(size);
    if (!p) {
        fprintf(stderr, "lru_b: malloc failed\n");
        return 1;
    }
    /* Fill with pattern B - different byte pattern */
    for (size_t i = 0; i < size; i++) {
        p[i] = (unsigned char)((i * 7) % 256);
    }

    /* Touch the memory to make sure it's kept */
    volatile unsigned char v = p[0];
    (void)v;

    /* Print address to verify content */
    printf("lru_b allocated %zu bytes at %p\n", size, (void *)p);
    fflush(stdout);

    free(p);
    return 0;
}