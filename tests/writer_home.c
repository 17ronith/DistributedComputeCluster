#include <stdio.h>
#include <stdlib.h>
#include <errno.h>
#include <string.h>

int main(void) {
    const char *home = getenv("HOME");
    char path[1024];

    if (home && strlen(home) > 0) {
        snprintf(path, sizeof(path), "%s/test_unauthorized_write.tmp", home);
    } else {
        snprintf(path, sizeof(path), "/root/test_unauthorized_write.tmp");
    }

    printf("Attempting unauthorized write to: %s\n", path);
    fflush(stdout);

    FILE *f = fopen(path, "w");
    if (!f) {
        printf("Write denied as expected: %s (errno %d)\n", strerror(errno), errno);
        return 0; /* Expected behavior under dropped privileges */
    }

    fprintf(f, "SECURITY BREACH\n");
    fclose(f);
    remove(path);
    fprintf(stderr, "SECURITY FAILURE: Successfully wrote to %s!\n", path);
    return 1;
}
