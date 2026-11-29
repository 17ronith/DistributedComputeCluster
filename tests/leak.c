#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

volatile void *sink;

int main(void) {
    printf("Starting memory leak simulation...\n");
    fflush(stdout);

    size_t chunk_mb = 10;
    size_t total_mb = 0;

    while (1) {
        char *p = malloc(chunk_mb * 1024 * 1024);
        if (!p) {
            fprintf(stderr, "Malloc failed at %zu MB\n", total_mb);
            return 1;
        }
        memset(p, 0xAA, chunk_mb * 1024 * 1024);
        sink = p;
        total_mb += chunk_mb;
        printf("Allocated and touched %zu MB RAM\n", total_mb);
        fflush(stdout);
        usleep(50000); /* 50 ms */
    }

    return 0;
}
