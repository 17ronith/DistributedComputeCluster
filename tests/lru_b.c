/* lru_b.c - a ~0.7 MB program for the cache LRU test (section 13).
 * The data is initialised, so it is stored in the file itself: the binary on
 * disk really is ~0.7 MB. Each lru_* file uses its own fill byte, so all
 * three have different hashes. */
#include <stdio.h>

#define BLOB_SIZE (700 * 1024)

const unsigned char lru_b_blob[BLOB_SIZE] = { [0 ... BLOB_SIZE - 1] = 'B' };

int main(int argc, char **argv) {
    (void)argv;
    /* Read the data so the compiler can't drop it. */
    unsigned sum = 0;
    for (int i = argc - 1; i < BLOB_SIZE; i += 4096) sum += lru_b_blob[i];
    printf("lru_b (%d KB, checksum %u)\n", BLOB_SIZE / 1024, sum);
    return 0;
}
