/* lru_a.c - ~0.7 MB, pattern A */
#include <stdio.h>
#include <stdlib.h>

int main(void) {
    printf("lru_a\n");
    fflush(stdout);

    /* ~0.7 MB of initialized data with pattern A */
    size_t size = 700 * 1024;
    unsigned char *p = (unsigned char *)malloc(size);
    if (!p) {
        fprintf(stderr, "lru_a: malloc failed\n");
        return 1;
    }
    /* Fill with pattern A */
    for (size_t i = 0; i < size; i++) {
        p[i] = (unsigned char)(i % 256);
    }

    /* Touch the memory to make sure it's kept */
    volatile unsigned char v = p[0];
    (void)v;

    /* Print address to verify content */
    printf("lru_a allocated %zu bytes at %p\n", size, (void *)p);
    fflush(stdout);

    free(p);
    return 0;
}